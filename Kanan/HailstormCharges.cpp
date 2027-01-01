#include <cstdint>
#include <cstring>

#include <Windows.h>
#include <imgui.h>

#include <Scan.hpp>

#include "Log.hpp"
#include "HailstormCharges.hpp"

namespace kanan {
    namespace {
        // Hailstorm (CSkillBlizzardStrike::GetId = 0x7663 / 30307).
        constexpr uint16_t hailstormSkillId = 0x7663;
        // core::ESkillProgress::Waiting (2): stance active and accumulating charges.
        constexpr int progressWaiting = 2;

        // Verified offsets in pleione::CSkillBalloon (Pleione.dll, 700.2 x64):
        //   +0x128: CCharacter* owner      (old x86: +0xE0)
        //   +0x134: uint16_t skillId       (old x86: +0xE8)
        //   +0x138: uint8_t ready          (old x86: +0xEC)
        constexpr uintptr_t balloonOwnerOffset = 0x128;
        constexpr uintptr_t balloonSkillIdOffset = 0x134;

        // CCharacter vtable slot -> core::ISkillMgr*: 0x90 byte offset in 700.2 (index 18, 8-byte
        // slots; old 605/606 x86: 0x60 byte offset / index 24). Read back from the matched game
        // code, which calls that same slot on the balloon's owner, so a slot that moves is followed.
        uintptr_t g_characterSkillMgrSlot{ 0x90 / 8 };

        // core::SSkillContext layout (verified in Standard.dll & SkillRange.cpp).
        struct SkillContext {
            void* me;
            bool hasState;
            void* state;
        };

        using GetSkillMgrFn = void* (__fastcall*)(void* character);
        using GetProgressFn = int(__fastcall*)(void* skillMgr, uint16_t skill);
        using FindHandlerFn = void* (__fastcall*)(void* skillMgr, uint16_t skill);
        using FindSkillFn = void* (__fastcall*)(void* skillMgr, uint16_t skill);
        using GetPrepareTimeFn = uint64_t(__fastcall*)(void* handler, SkillContext* context);
        using GetCurrentPhaseFn = uint8_t(__fastcall*)(void* handler, SkillContext* context);

        GetProgressFn g_getProgress{ nullptr };
        FindHandlerFn g_findHandler{ nullptr };
        FindSkillFn g_findSkill{ nullptr };
        GetPrepareTimeFn g_getPrepareTime{ nullptr };
        GetCurrentPhaseFn g_getCurrentPhase{ nullptr };

        // The relay stub (allocated within +-2 GB of Pleione) and what it needs.
        uint8_t* g_relay{ nullptr };
        uintptr_t g_continueAddr{ 0 };
        uintptr_t g_skipAddr{ 0 };
    }

    // External linkage + noinline keeps the C++ resolver as a plain callable target for the relay
    // stub (x64: balloon in RCX, nativeStackCount in DL, result in AL).
    extern "C" __declspec(noinline) uint8_t __fastcall hailstormResolveBalloonChargeCount(
        void* skillBalloon, uint8_t nativeStackCount)
    {
        if (skillBalloon == nullptr) {
            return nativeStackCount > 1 ? nativeStackCount : 0;
        }

        __try {
            auto skillId = *(const uint16_t*)((uintptr_t)skillBalloon + balloonSkillIdOffset);

            // Non-Hailstorm skills keep exact vanilla behavior (show when stackCount > 1).
            if (skillId != hailstormSkillId) {
                return nativeStackCount > 1 ? nativeStackCount : 0;
            }

            if (g_getProgress == nullptr || g_findHandler == nullptr || g_findSkill == nullptr ||
                g_getPrepareTime == nullptr || g_getCurrentPhase == nullptr) {
                return 0;
            }

            auto owner = *(void* const*)((uintptr_t)skillBalloon + balloonOwnerOffset);
            if (owner == nullptr) {
                return 0;
            }

            auto vtable = *(uintptr_t**)owner;
            if (vtable == nullptr) {
                return 0;
            }

            auto skillMgr = ((GetSkillMgrFn)vtable[g_characterSkillMgrSlot])(owner);
            if (skillMgr == nullptr) {
                return 0;
            }

            // Only show accumulated charges while in Waiting state (clears immediately when
            // firing a shot in Processing state instead of lingering at the previous phase).
            if (g_getProgress(skillMgr, hailstormSkillId) != progressWaiting) {
                return 0;
            }

            auto handler = g_findHandler(skillMgr, hailstormSkillId);
            auto state = g_findSkill(skillMgr, hailstormSkillId);
            if (handler == nullptr || state == nullptr) {
                return 0;
            }

            SkillContext ctx{ owner, true, state };

            // Guard against unset PREPARE timestamp (which would otherwise clamp _GetCurrentPhase
            // to maxPhase since 0 < GetGlobalTime()).
            if (g_getPrepareTime(handler, &ctx) == 0) {
                return 0;
            }

            // Returns 0 while forming the 1st charge (not yet fireable), then 1..maxPhase (3/4/5).
            return g_getCurrentPhase(handler, &ctx);
        }
        __except (EXCEPTION_EXECUTE_HANDLER) {
            return 0;
        }
    }

    namespace {
        // Allocates SIZE bytes of RWX memory within +-2 GB of TARGET (so a `E9 rel32` from the
        // patched Pleione code can reach it).
        uint8_t* allocateNear(uintptr_t target, size_t size) {
            SYSTEM_INFO si{};
            GetSystemInfo(&si);

            const uintptr_t granularity = si.dwAllocationGranularity;
            const uintptr_t reach = 0x7FFF0000;
            const uintptr_t lowLimit = target > reach ? target - reach : 0x10000;
            const uintptr_t highLimit = target + reach;
            const uintptr_t base = target & ~(granularity - 1);

            // Down from the target first, then up from it.
            for (uintptr_t addr = base; addr >= lowLimit; addr -= granularity) {
                if (auto mem = VirtualAlloc((LPVOID)addr, size, MEM_RESERVE | MEM_COMMIT, PAGE_EXECUTE_READWRITE)) {
                    return (uint8_t*)mem;
                }

                if (addr < granularity) {
                    break;
                }
            }

            for (uintptr_t addr = base + granularity; addr < highLimit; addr += granularity) {
                if (auto mem = VirtualAlloc((LPVOID)addr, size, MEM_RESERVE | MEM_COMMIT, PAGE_EXECUTE_READWRITE)) {
                    return (uint8_t*)mem;
                }
            }

            return nullptr;
        }

        void emitU64(uint8_t*& p, uint64_t v) {
            memcpy(p, &v, sizeof(v));
            p += sizeof(v);
        }

        // Builds the x64 relay stub (no inline asm). R10 is a volatile register and dead at the
        // patch site; RAX must keep the count byte in AL until the jump back to `movzx ebx, al`:
        //     movzx edx, al                 ; nativeStackCount
        //     mov   rcx, rdi                ; CSkillBalloon* this (RDI survives the call)
        //     mov   r10, hailstormResolveBalloonChargeCount
        //     call  r10                     ; AL = resolved count
        //     test  al, al
        //     jz    skip
        //     mov   r10, continueAddr       ; site+0x39 (movzx ebx, al) -> normal Format("%d")
        //     jmp   r10
        // skip:
        //     mov   r10, skipAddr           ; site+0x13A (past the draw)
        //     jmp   r10
        bool emitRelayStub() {
            auto relay = allocateNear(g_continueAddr, 64);

            if (relay == nullptr) {
                log("[HailstormCharges] Couldn't allocate a relay stub near Pleione.dll.");
                return false;
            }

            auto resolver = (uint64_t)(uintptr_t)&hailstormResolveBalloonChargeCount;
            auto p = relay;

            const uint8_t head[] = {
                0x0F, 0xB6, 0xD0,               // movzx edx, al
                0x48, 0x89, 0xF9,               // mov rcx, rdi
                0x49, 0xBA,                     // mov r10, imm64
            };
            memcpy(p, head, sizeof(head));
            p += sizeof(head);
            emitU64(p, resolver);

            const uint8_t callTail[] = {
                0x41, 0xFF, 0xD2,               // call r10
                0x84, 0xC0,                     // test al, al
                0x74, 0x0D,                     // jz +0x0D (to skip block, offset 36)
                0x49, 0xBA,                     // mov r10, imm64
            };
            memcpy(p, callTail, sizeof(callTail));
            p += sizeof(callTail);
            emitU64(p, (uint64_t)g_continueAddr);

            const uint8_t jmpTail[] = {
                0x41, 0xFF, 0xE2,               // jmp r10
                0x49, 0xBA,                     // mov r10, imm64
            };
            memcpy(p, jmpTail, sizeof(jmpTail));
            p += sizeof(jmpTail);
            emitU64(p, (uint64_t)g_skipAddr);

            const uint8_t end[] = { 0x41, 0xFF, 0xE2 }; // jmp r10
            memcpy(p, end, sizeof(end));
            p += sizeof(end);

            FlushInstructionCache(GetCurrentProcess(), relay, (SIZE_T)(p - relay));
            g_relay = relay;

            return true;
        }
    }

    HailstormCharges::HailstormCharges()
        : PatchMod{ "Hailstorm Charge Counter",
            "Shows live accumulated charges (1-5) on Hailstorm's overhead skill icon, matching Icebolt and other multi-charge skills." },
        m_enabled{ false },
        m_isAvailable{ false },
        m_isSettled{ false },
        m_waitLogged{ false },
        m_patch{}
    {
        log("[HailstormCharges] Entering constructor...");

        // Standard.dll and Skill.dll are loaded by the game some time after Kanan starts, so the
        // exports may not be there yet: onFrame looks again until they are.
        resolve();

        log("[HailstormCharges] Leaving constructor.");
    }

    bool HailstormCharges::resolve() {
        if (m_isSettled) {
            return m_isAvailable;
        }

        auto standard = GetModuleHandleA("Standard.dll");
        auto skill = GetModuleHandleA("Skill.dll");

        if (standard == nullptr || skill == nullptr) {
            if (!m_waitLogged) {
                m_waitLogged = true;
                log("[HailstormCharges] Standard.dll / Skill.dll aren't loaded yet; waiting for them to set up");
            }

            return false;
        }

        // Both are loaded: from here on a miss is the game's code having moved.
        m_isSettled = true;

        // 700.2 x64 export mangling: old x86 QBE/QBEPBV/ABE -> QEBA/QEBAPEBV/AEBA.
        g_getProgress = (GetProgressFn)GetProcAddress(standard, "?GetProgress@ISkillMgr@core@@QEBA?AW4ESkillProgress@2@G@Z");
        g_findHandler = (FindHandlerFn)GetProcAddress(standard, "?FindHandler@ISkillMgr@core@@QEBAPEBVISkillHandler@2@G@Z");
        g_findSkill = (FindSkillFn)GetProcAddress(standard, "?FindSkill@ISkillMgr@core@@QEBAPEBUSSkillState@2@G@Z");
        g_getPrepareTime = (GetPrepareTimeFn)GetProcAddress(skill, "?_GetPrepareTime@CSkillBlizzardStrike@core@@AEBA_KAEAUSSkillContext@2@@Z");
        g_getCurrentPhase = (GetCurrentPhaseFn)GetProcAddress(skill, "?_GetCurrentPhase@CSkillBlizzardStrike@core@@AEBAEAEAUSSkillContext@2@@Z");

        if (g_getProgress == nullptr || g_findHandler == nullptr || g_findSkill == nullptr ||
            g_getPrepareTime == nullptr || g_getCurrentPhase == nullptr) {
            log("[HailstormCharges] Missing required Skill/Standard exports (prog=%p handler=%p skill=%p prep=%p phase=%p).",
                (void*)g_getProgress, (void*)g_findHandler, (void*)g_findSkill, (void*)g_getPrepareTime, (void*)g_getCurrentPhase);
            return false;
        }

        // 700.2 x64 signature inside pleione::CSkillBalloon::Render (Pleione.dll, FUN_1805B320A,
        // size 1746; verified 1 hit at 0x1805B3661):
        //   +0x00: 80 BF 38 01 00 00 01  cmp byte [rdi+0x138], 1      (ready; RDI = this)
        //   +0x07: 0F 85 2D 01 00 00     jne skip (site+0x13A)
        //   +0x0D: 48 8B 8F 28 01 00 00  mov rcx, [rdi+0x128]         (owner)
        //   +0x14: 48 85 C9 / +0x17: 0F 84 ..  test rcx, rcx ; je skip
        //   +0x1D: 48 8B 01              mov rax, [rcx]
        //   +0x20: FF 90 90 00 00 00     call [rax+0x90]              (ISkillMgr*; slot index 18)
        //   +0x26: 48 89 C1              mov rcx, rax
        //   +0x29: 31 D2                 xor edx, edx
        //   +0x2B: FF 15 ..              call ISkillMgr::GetCurrentStackCount (6 bytes)
        //   +0x31: 3C 02                 cmp al, 2                     <-- patchSite (8 bytes)
        //   +0x33: 0F 82 01 01 00 00     jb skip (site+0x13A)
        //   +0x39: 0F B6 D8              movzx ebx, al                 <-- continue
        // We replace the 8 bytes at +0x31 with `E9 rel32` to the relay stub (+ 3 NOPs); the stub
        // computes the displayed count and jumps back to +0x39 (nonzero) or to skip (+0x13A).
        auto match = scan("Pleione.dll",
            "80 BF ? ? ? ? 01 0F 85 ? ? ? ? 48 8B 8F ? ? ? ? 48 85 C9 0F 84 ? ? ? ? 48 8B 01 "
            "FF 90 ? ? ? ? 48 89 C1 31 D2 FF 15 ? ? ? ? 3C 02 0F 82 ? ? ? ?");

        if (!match) {
            log("[HailstormCharges] Failed to find CSkillBalloon::Render stack counter pattern in Pleione.dll.");
            return false;
        }

        auto site = *match;
        auto patchSite = site + 0x31;
        auto continueAddr = site + 0x39;
        // jb at +0x33 (6 bytes, rel32 at +0x35), next instruction at +0x39 -> the skip target.
        auto skipAddr = site + 0x39 + (uintptr_t)(intptr_t)*(const int32_t*)(site + 0x35);

        // Sanity checks on the matched code before patching anything.
        if (*(const uint8_t*)patchSite != 0x3C || *(const uint8_t*)(patchSite + 1) != 0x02) {
            log("[HailstormCharges] The matched code at %p doesn't look like the stack count test; not patching.", (void*)site);
            return false;
        }

        auto skillMgrSlotByte = *(const uint32_t*)(site + 0x22);

        if (skillMgrSlotByte == 0 || (skillMgrSlotByte & 7) != 0 || skillMgrSlotByte >= 0x400) {
            log("[HailstormCharges] The SkillMgr vtable slot in the matched code (+0x22: 0x%X) doesn't look right; not patching.",
                skillMgrSlotByte);
            return false;
        }

        if (skipAddr <= patchSite || skipAddr > site + 0x2000) {
            log("[HailstormCharges] The skip jump at %p goes to %p, outside CSkillBalloon::Render; not patching.",
                (void*)site, (void*)skipAddr);
            return false;
        }

        g_characterSkillMgrSlot = skillMgrSlotByte / 8;
        g_continueAddr = continueAddr;
        g_skipAddr = skipAddr;

        if (!emitRelayStub()) {
            return false;
        }

        auto rel = (intptr_t)g_relay - (intptr_t)(patchSite + 5);

        if (rel < INT32_MIN || rel > INT32_MAX) {
            log("[HailstormCharges] Relay stub %p is out of reach of %p; not patching.", (void*)g_relay, (void*)patchSite);
            return false;
        }

        m_patch.address = patchSite;
        m_patch.bytes = {
            0xE9,
            (int16_t)(rel & 0xFF),
            (int16_t)((rel >> 8) & 0xFF),
            (int16_t)((rel >> 16) & 0xFF),
            (int16_t)((rel >> 24) & 0xFF),
            0x90, 0x90, 0x90
        };
        m_isAvailable = true;

        log("[HailstormCharges] Ready (site=%p patch=%p continue=%p skip=%p relay=%p).",
            (void*)site, (void*)patchSite, (void*)g_continueAddr, (void*)g_skipAddr, (void*)g_relay);

        // Enabled in the config before it was available (Skill.dll loaded late): put the patch in now.
        if (m_enabled) {
            apply();
        }

        return true;
    }

    void HailstormCharges::onFrame() {
        if (!m_isSettled) {
            resolve();
        }
    }

    HailstormCharges::~HailstormCharges() {
        if (m_isAvailable && m_enabled) {
            undoPatch(m_patch);
        }
    }

    void HailstormCharges::apply() {
        if (!m_isAvailable) {
            return;
        }

        log("[HailstormCharges] Toggling %s", m_enabled ? "on" : "off");

        if (m_enabled) {
            patch(m_patch);
        }
        else {
            undoPatch(m_patch);
        }
    }

    void HailstormCharges::onPatchUI() {
        if (!m_isAvailable) {
            return;
        }

        if (ImGui::Checkbox("Hailstorm Charge Counter", &m_enabled)) {
            apply();
        }

        if (ImGui::IsItemHovered()) {
            ImGui::SetTooltip("Shows live accumulated charges (1-5) on Hailstorm's overhead skill icon, matching Icebolt and other multi-charge skills.");
        }
    }

    void HailstormCharges::onConfigLoad(const Config& cfg) {
        m_enabled = cfg.get<bool>("HailstormCharges.Enabled").value_or(false);

        if (m_enabled) {
            apply();
        }
    }

    void HailstormCharges::onConfigSave(Config& cfg) {
        cfg.set<bool>("HailstormCharges.Enabled", m_enabled);
    }
}

#include <cstdint>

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

        // Verified offsets in pleione::CSkillBalloon (Pleione.dll):
        //   +0xE0: CCharacter* owner
        //   +0xE8: uint16_t skillId
        //   +0xEC: uint8_t ready
        constexpr uintptr_t balloonOwnerOffset = 0xE0;
        constexpr uintptr_t balloonSkillIdOffset = 0xE8;
        // CCharacter vtable slot -> core::ISkillMgr* (605.0: +0x60). Read from the matched game code,
        // which calls that same slot on the balloon's owner, so a slot that moves is followed.
        uintptr_t g_characterSkillMgrSlot{ 0x60 };

        // core::SSkillContext layout (verified in Standard.dll & SkillRange.cpp).
        struct SkillContext {
            void* me;
            bool hasState;
            void* state;
        };

        using GetSkillMgrFn = void* (__thiscall*)(void* character);
        using GetProgressFn = int(__thiscall*)(void* skillMgr, uint16_t skill);
        using FindHandlerFn = void* (__thiscall*)(void* skillMgr, uint16_t skill);
        using FindSkillFn = void* (__thiscall*)(void* skillMgr, uint16_t skill);
        using GetPrepareTimeFn = uint64_t(__thiscall*)(void* handler, SkillContext* context);
        using GetCurrentPhaseFn = uint8_t(__thiscall*)(void* handler, SkillContext* context);

        GetProgressFn g_getProgress{ nullptr };
        FindHandlerFn g_findHandler{ nullptr };
        FindSkillFn g_findSkill{ nullptr };
        GetPrepareTimeFn g_getPrepareTime{ nullptr };
        GetCurrentPhaseFn g_getCurrentPhase{ nullptr };

        uintptr_t g_drawAddr{ 0 };
        uintptr_t g_skipAddr{ 0 };
    }

    // External linkage + noinline prevents MSVC /GL (LTCG) from altering the __stdcall ABI
    // when invoked from the naked asm stub below.
    extern "C" __declspec(noinline) uint8_t __stdcall hailstormResolveBalloonChargeCount(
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

            auto skillMgr = ((GetSkillMgrFn)vtable[g_characterSkillMgrSlot / 4])(owner);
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

    // Mid-function trampoline at Pleione.dll CSkillBalloon::Render (+0x42D from function start),
    // replacing the 11-byte sequence:
    //   88 45 DF             mov byte ptr [ebp - 0x21], al
    //   3C 01                cmp al, 1
    //   0F 86 C4 00 00 00    jbe skip_draw
    //
    // Live registers on entry:
    //   al  = ISkillMgr::GetCurrentStackCount(skillMgr, 0)
    //   esi = pleione::CSkillBalloon* this
    //   ebx = icon size (must be preserved for movsx edi, bx)
    //   edi = 0 (must be preserved for skip_draw path)
    //   ebp = frame pointer ([ebp - 0x21] receives the byte count to render)
    static __declspec(naked) void hailstormBalloonStub() {
        __asm {
            push ebx
            push ecx
            push edx
            push esi
            push edi

            movzx eax, al
            push eax
            push esi
            call hailstormResolveBalloonChargeCount

            pop edi
            pop esi
            pop edx
            pop ecx
            pop ebx

            mov byte ptr [ebp - 0x21], al
            test al, al
            jz skip_draw
            jmp dword ptr [g_drawAddr]
        skip_draw:
            jmp dword ptr [g_skipAddr]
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

        g_getProgress = (GetProgressFn)GetProcAddress(standard, "?GetProgress@ISkillMgr@core@@QBE?AW4ESkillProgress@2@G@Z");
        g_findHandler = (FindHandlerFn)GetProcAddress(standard, "?FindHandler@ISkillMgr@core@@QBEPBVISkillHandler@2@G@Z");
        g_findSkill = (FindSkillFn)GetProcAddress(standard, "?FindSkill@ISkillMgr@core@@QBEPBUSSkillState@2@G@Z");
        g_getPrepareTime = (GetPrepareTimeFn)GetProcAddress(skill, "?_GetPrepareTime@CSkillBlizzardStrike@core@@ABE_KAAUSSkillContext@2@@Z");
        g_getCurrentPhase = (GetCurrentPhaseFn)GetProcAddress(skill, "?_GetCurrentPhase@CSkillBlizzardStrike@core@@ABEEAAUSSkillContext@2@@Z");

        if (g_getProgress == nullptr || g_findHandler == nullptr || g_findSkill == nullptr ||
            g_getPrepareTime == nullptr || g_getCurrentPhase == nullptr) {
            log("[HailstormCharges] Missing required Skill/Standard exports (prog=%p handler=%p skill=%p prep=%p phase=%p).",
                g_getProgress, g_findHandler, g_findSkill, g_getPrepareTime, g_getCurrentPhase);
            return false;
        }

        // Unique 52-byte signature inside pleione::CSkillBalloon::Render (Pleione.dll):
        //   +0x00: 80 BE EC 00 00 00 00  cmp byte ptr [esi+0xEC], 0     (ready)
        //   +0x07: 0F 84 EB 00 00 00     je skip
        //   +0x0D: 8B 8E E0 00 00 00     mov ecx, [esi+0xE0]            (owner)
        //   +0x13: 3B CF                 cmp ecx, edi
        //   +0x15: 0F 84 DD 00 00 00     je skip
        //   +0x1B: 8B 01                 mov eax, [ecx]
        //   +0x1D: 57                    push edi
        //   +0x1E: FF 50 60              call [eax+0x60]                (SkillMgr)
        //   +0x21: 8B C8                 mov ecx, eax
        //   +0x23: ? ? ? ? ? ?           call ISkillMgr::GetCurrentStackCount (6 bytes)
        //   +0x29: 88 45 DF              mov [ebp-0x21], al             <-- patchSite
        //   +0x2C: 3C 01                 cmp al, 1
        //   +0x2E: 0F 86 C4 00 00 00     jbe skip                       (skip = +0x34 + rel32)
        // 605.0: only the three jcc displacements moved (100->FF, F2->F1, D9->D8), and the SkillMgr
        // vtable slot (FF 50 60) is wildcarded and read back from the match for our own call; the
        // struct offsets (+0xEC ready, +0xE0 owner) stay fixed because the code below reads them.
        auto match = scan("Pleione.dll",
            "80 BE EC 00 00 00 00 "
            "0F 84 ? ? ? ? "
            "8B 8E E0 00 00 00 "
            "3B CF "
            "0F 84 ? ? ? ? "
            "8B 01 57 FF 50 ? 8B C8 "
            "? ? ? ? ? ? "
            "88 45 DF 3C 01 0F 86 ? ? ? ?");

        if (!match) {
            log("[HailstormCharges] Failed to find CSkillBalloon::Render stack counter pattern in Pleione.dll.");
            return false;
        }

        auto site = *match;
        auto patchSite = site + 0x29;
        g_drawAddr = site + 0x34;
        g_skipAddr = g_drawAddr + *(const int32_t*)(site + 0x30);

        // The slot the game's own call uses (at +0x20 in the match), and the skip target has to be
        // in this function, not somewhere random.
        auto skillMgrSlot = *(const uint8_t*)(site + 0x20);

        if (skillMgrSlot == 0 || (skillMgrSlot & 3) != 0 || skillMgrSlot >= 0x400) {
            log("[HailstormCharges] The SkillMgr vtable slot in the matched code (+0x%X) doesn't look right; not patching.",
                (uint32_t)skillMgrSlot);
            return false;
        }

        if (g_skipAddr <= patchSite || g_skipAddr > site + 0x2000) {
            log("[HailstormCharges] The skip jump at %p goes to %p, outside CSkillBalloon::Render; not patching.",
                (void*)site, (void*)g_skipAddr);
            return false;
        }

        g_characterSkillMgrSlot = skillMgrSlot;

        auto rel = (intptr_t)&hailstormBalloonStub - (intptr_t)(patchSite + 5);

        m_patch.address = patchSite;
        m_patch.bytes = {
            0xE9,
            (int16_t)(rel & 0xFF),
            (int16_t)((rel >> 8) & 0xFF),
            (int16_t)((rel >> 16) & 0xFF),
            (int16_t)((rel >> 24) & 0xFF),
            0x90, 0x90, 0x90, 0x90, 0x90, 0x90
        };
        m_isAvailable = true;

        log("[HailstormCharges] Ready (site=%p patch=%p draw=%p skip=%p).",
            (void*)site, (void*)patchSite, (void*)g_drawAddr, (void*)g_skipAddr);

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

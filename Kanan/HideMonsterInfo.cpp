#include <cstdint>
#include <cstring>

#include <Windows.h>

#include <imgui.h>

#include <Scan.hpp>

#include "HideMonsterInfo.hpp"
#include "MenuLocalization.hpp"
#include "Log.hpp"

using namespace std;

namespace kanan {
    static HideMonsterInfo* g_mod{ nullptr };

    // CCatchBox::SetName / FUN_180419476 (Pleione, 700.2 x64) - the ALT name tag builder.
    // NameColoring already MinHooks this function's entry at load time (FUN_180419476 is its
    // "name color code" function), which overwrites the entry bytes, so the entry can't be
    // scanned or hooked again (MinHook rejects a second hook on the same target). Anchor on the
    // untouched NPC branch instead:
    //
    //   1804194DC  mov rcx, rdi                    ; character
    //   1804194DF  call [IsNPC]                    ; ICharacter::IsNPC
    //   1804194E5  test al, al
    //   1804194E7  je   skip                       ; gate (ShowCombatPower may NOP it)
    //   1804194E9  lea rbx, [rbp-8]                ; CStringT prefix
    //   1804194ED  mov rcx, rdi                    ; character
    //   1804194F0  mov rdx, rbx                    ; &prefix
    //   1804194F3  call buildRankPrefix (FUN_1801bf30a)
    //   1804194F8  mov rax, [rsi]                  ; tag->vtable
    //   1804194FB  mov rcx, rsi                    ; tag
    //   1804194FE  mov rdx, rbx                    ; prefix
    //   180419501  call qword [rax+0x68]           ; tag->SetText(prefix)
    //   180419504  jmp 0x180419572                 ; cleanup
    //
    // The pattern starts past the entry hook; the gate's 2 bytes are wildcarded because
    // ShowCombatPower patches them to NOPs when it is on. The call's rel32 is wildcarded.
    constexpr auto nameTagBranchPattern =
        "48 89 F9 FF 15 ? ? ? ? 84 C0 ? ? 48 8D 5D F8 48 89 F9 48 89 DA E8 ? ? ? ?";

    // Offset of the SetText call sequence (0x1804194F8) inside the matched branch
    // (0x1804194DC + 0x1C = 0x1804194F8).
    constexpr uintptr_t kSetTextOffset = 0x1C;
    // 0x180419504, the `jmp` to the tag builder's cleanup after SetText.
    constexpr uintptr_t kCleanupOffset = 0x28;

    // Original bytes at the patch site (6 bytes: mov rax,[rsi]; mov rcx,rsi). We replace them
    // with jmp relay + nop and let the relay replay them for non-monsters.
    constexpr uint8_t kPatchSiteBytes[6] = { 0x48, 0x8B, 0x06, 0x48, 0x89, 0xF1 };

    using ShouldHideTagFn = bool(__fastcall*)(void* character);

    static uintptr_t g_patchSite{ 0 };
    static uint8_t* g_relay{ nullptr };
    static uint8_t g_savedCall[6]{};
    static bool g_patchApplied{ false };

    // Allocates SIZE bytes within +-2 GB of TARGET, so a rel32 from TARGET can reach it.
    static uint8_t* allocateNear(uintptr_t target, size_t size) {
        SYSTEM_INFO si{};
        GetSystemInfo(&si);

        const uintptr_t granularity = si.dwAllocationGranularity ? si.dwAllocationGranularity : 0x10000;
        const uintptr_t reach = 0x7FFF0000;
        const uintptr_t lowLimit = target > reach ? target - reach : 0x10000;
        const uintptr_t highLimit = target + reach;
        const uintptr_t base = target & ~(granularity - 1);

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

    // core::ICharacter::IsNPC / IsNamedNPC (Standard.dll, x64 exports; __fastcall, character in RCX).
    using IsCharacterType = bool(__fastcall*)(void* character);
    static IsCharacterType g_isNPC{ nullptr };
    static IsCharacterType g_isNamedNPC{ nullptr };

    bool HideMonsterInfo::isMonster(void* character) {
        if (character == nullptr || g_isNPC == nullptr) {
            return false;
        }

        bool isNPC = false;
        bool isNamed = false;

        __try {
            isNPC = g_isNPC(character);

            if (isNPC && g_isNamedNPC != nullptr) {
                isNamed = g_isNamedNPC(character);
            }
        }
        __except (EXCEPTION_EXECUTE_HANDLER) {
            return false;
        }

        return isNPC && !isNamed;
    }

    bool HideMonsterInfo::shouldHideTag(void* character) {
        auto mod = g_mod;

        return mod != nullptr && mod->m_isEnabled && isMonster(character);
    }

    // Builds the relay at RELAY, called in place of the tag's SetText sequence. On entry
    // rsi = tag (CCatchBox), rbx = prefix CStringT, rdi = character; rsp is 16-byte aligned.
    //   mov rcx, rdi; mov rax, &shouldHideTag; call rax; test al, al
    //   jnz skip
    //   mov rax, [rsi]; mov rcx, rsi; mov rdx, rbx; call qword [rax+0x68]   ; original SetText
    //   jmp cleanup
    // skip:
    //   jmp cleanup                                                         ; tag gets no text
    static size_t buildRelay(uint8_t* relay, uintptr_t cleanup, uintptr_t shouldHideFn) {
        auto p = relay;

        auto emit = [&p](const uint8_t* bytes, size_t count) {
            memcpy(p, bytes, count);
            p += count;
        };
        auto emit64 = [&p](uint64_t value) {
            memcpy(p, &value, sizeof(value));
            p += sizeof(value);
        };

        const uint8_t movRcxRdi[] = { 0x48, 0x89, 0xF9 };
        emit(movRcxRdi, sizeof(movRcxRdi));
        const uint8_t movRaxImm[] = { 0x48, 0xB8 };
        emit(movRaxImm, sizeof(movRaxImm));
        emit64((uint64_t)shouldHideFn);
        const uint8_t callRax[] = { 0xFF, 0xD0 };
        emit(callRax, sizeof(callRax));
        const uint8_t testAlAl[] = { 0x84, 0xC0 };
        emit(testAlAl, sizeof(testAlAl));

        // jnz skip (patched once the skip address is known)
        auto jnz = p;
        const uint8_t jnzPlaceholder[] = { 0x75, 0x00 };
        emit(jnzPlaceholder, sizeof(jnzPlaceholder));

        const uint8_t originalHead[] = { 0x48, 0x8B, 0x06, 0x48, 0x89, 0xF1, 0x48, 0x89, 0xDA, 0xFF, 0x50, 0x68 };
        emit(originalHead, sizeof(originalHead));

        const uint8_t movRaxImm2[] = { 0x48, 0xB8 };
        emit(movRaxImm2, sizeof(movRaxImm2));
        emit64((uint64_t)cleanup);
        const uint8_t jmpRax[] = { 0xFF, 0xE0 };
        emit(jmpRax, sizeof(jmpRax));

        auto skip = p;
        *jnz = 0x75;
        // rel8 is relative to the end of the 2-byte jnz instruction.
        auto rel8 = (intptr_t)skip - (intptr_t)(jnz + 2);
        *(jnz + 1) = (uint8_t)(int8_t)rel8;

        emit(movRaxImm2, sizeof(movRaxImm2));
        emit64((uint64_t)cleanup);
        emit(jmpRax, sizeof(jmpRax));

        return (size_t)(p - relay);
    }

    HideMonsterInfo::HideMonsterInfo()
        : m_isEnabled{ false },
        m_isHooked{ false }
    {
        log("[HideMonsterInfo] Entering constructor...");

        g_mod = this;

        if (auto standard = GetModuleHandleA("Standard.dll")) {
            // 700.2 x64 export mangling (old x86: ...@@QBE_NXZ).
            g_isNPC = (IsCharacterType)GetProcAddress(standard, "?IsNPC@ICharacter@core@@QEBA_NXZ");
            g_isNamedNPC = (IsCharacterType)GetProcAddress(standard, "?IsNamedNPC@ICharacter@core@@QEBA_NXZ");
        }

        if (g_isNPC == nullptr || g_isNamedNPC == nullptr) {
            log("[HideMonsterInfo] Failed to find ICharacter::IsNPC / IsNamedNPC");
            log("[HideMonsterInfo] Leaving constructor...");
            return;
        }

        auto branch = scan("Pleione.dll", nameTagBranchPattern);

        if (!branch) {
            log("[HideMonsterInfo] Failed to find the name tag code");
            log("[HideMonsterInfo] Leaving constructor...");
            return;
        }

        auto site = *branch + kSetTextOffset;
        auto cleanup = *branch + kCleanupOffset;

        if (memcmp((const void*)site, kPatchSiteBytes, sizeof(kPatchSiteBytes)) != 0) {
            log("[HideMonsterInfo] Name tag code is not laid out as expected at %p", (void*)site);
            log("[HideMonsterInfo] Leaving constructor...");
            return;
        }

        auto relay = allocateNear(site, 128);

        if (relay == nullptr) {
            log("[HideMonsterInfo] Failed to allocate a relay near Pleione.dll");
            log("[HideMonsterInfo] Leaving constructor...");
            return;
        }

        auto relaySize = buildRelay(relay, cleanup, (uintptr_t)&HideMonsterInfo::shouldHideTag);
        FlushInstructionCache(GetCurrentProcess(), relay, relaySize);

        intptr_t rel = (intptr_t)relay - (intptr_t)(site + 5);
        if (rel < -0x7FFF0000 || rel > 0x7FFF0000) {
            log("[HideMonsterInfo] Relay %p is out of reach of %p", (void*)relay, (void*)site);
            VirtualFree(relay, 0, MEM_RELEASE);
            log("[HideMonsterInfo] Leaving constructor...");
            return;
        }

        memcpy(g_savedCall, (const void*)site, sizeof(g_savedCall));

        uint8_t patchBytes[6] = { 0xE9, 0, 0, 0, 0, 0x90 };
        auto rel32 = (int32_t)rel;
        memcpy(patchBytes + 1, &rel32, sizeof(rel32));

        DWORD oldProtect{ 0 };
        if (!VirtualProtect((void*)site, sizeof(patchBytes), PAGE_EXECUTE_READWRITE, &oldProtect)) {
            log("[HideMonsterInfo] Failed to make the name tag code writable");
            VirtualFree(relay, 0, MEM_RELEASE);
            log("[HideMonsterInfo] Leaving constructor...");
            return;
        }

        memcpy((void*)site, patchBytes, sizeof(patchBytes));
        FlushInstructionCache(GetCurrentProcess(), (void*)site, sizeof(patchBytes));
        VirtualProtect((void*)site, sizeof(patchBytes), oldProtect, &oldProtect);

        g_relay = relay;
        g_patchSite = site;
        g_patchApplied = true;
        m_isHooked = true;

        log("[HideMonsterInfo] Hooked the monster name tag at %p", (void*)site);
        log("[HideMonsterInfo] Leaving constructor...");
    }

    HideMonsterInfo::~HideMonsterInfo() {
        if (g_patchApplied && g_patchSite != 0) {
            DWORD oldProtect{ 0 };
            if (VirtualProtect((void*)g_patchSite, sizeof(g_savedCall), PAGE_EXECUTE_READWRITE, &oldProtect)) {
                memcpy((void*)g_patchSite, g_savedCall, sizeof(g_savedCall));
                FlushInstructionCache(GetCurrentProcess(), (void*)g_patchSite, sizeof(g_savedCall));
                VirtualProtect((void*)g_patchSite, sizeof(g_savedCall), oldProtect, &oldProtect);
            }
            g_patchApplied = false;
        }

        if (g_relay != nullptr) {
            VirtualFree(g_relay, 0, MEM_RELEASE);
            g_relay = nullptr;
        }

        g_mod = nullptr;
    }

    void HideMonsterInfo::onPatchUI() {
        if (!m_isHooked) {
            return;
        }

        drawModToggleCheckbox("Hide Monster Info", m_isEnabled);
    }

    void HideMonsterInfo::onConfigLoad(const Config& cfg) {
        m_isEnabled = cfg.get<bool>("HideMonsterInfo.Enabled").value_or(false);
    }

    void HideMonsterInfo::onConfigSave(Config& cfg) {
        cfg.set<bool>("HideMonsterInfo.Enabled", m_isEnabled);
    }
}

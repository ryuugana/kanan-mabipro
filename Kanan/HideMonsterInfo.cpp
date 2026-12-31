#include <cstdint>

#include <Windows.h>

#include <imgui.h>

#include <Scan.hpp>

#include "HideMonsterInfo.hpp"
#include "MenuLocalization.hpp"
#include "Log.hpp"

using namespace std;

namespace kanan {
    static HideMonsterInfo* g_mod{ nullptr };

    // CCatchBox::SetName(this, character) - the ALT name tag builder (Pleione), 700.2 x64:
    // FUN_180419476 (size 272) = `void __fastcall CCatchBox::SetName(CCatchBox* box, ICharacter* character)`.
    // Entry: test rdx, rdx / je (skip a null character); then mov dword [rcx+0x7C], 0xFF000000 (the tag's
    // background colour; 0x50 in the old x86 build); the id pair moved from +0xD8 to the uint64 at
    // +0x128 (compared with *(CInterfaceMgr block + 0x120)).
    //
    // Its NPC branch (IsNPC, IAT import) asks buildRankPrefix (FUN_1801bf30a, which contains the
    // "<mini>WEAKEST </mini>" .. "<mini>BOSS </mini>" strings) for the rank + name text and gives
    // that to the tag's SetText; the name tag is then drawn only while ALT is held. Leaving the tag
    // without text means the client draws nothing for it (CCatchBox::Render returns early when its
    // compiled text is null).
    constexpr auto setNamePattern =
        "55 56 57 53 48 83 EC 38 48 8D 6C 24 30 48 C7 45 00 FE FF FF FF 48 85 D2 0F 84 ? ? ? ? 48 89 D7 48 89 CE C7 41 7C 00 00 00 FF";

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

    void __fastcall HideMonsterInfo::setName(void* box, void* character) {
        if (g_mod == nullptr) {
            return;
        }

        if (g_mod->m_isEnabled && isMonster(character)) {
            // The tag is left without text: the client draws nothing for it.
            return;
        }

        auto original = (decltype(setName)*)g_mod->m_hook->getOriginal();

        original(box, character);
    }

    HideMonsterInfo::HideMonsterInfo()
        : m_isEnabled{ false },
        m_hook{}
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
        }

        if (auto address = scan("Pleione.dll", setNamePattern)) {
            m_hook = make_unique<FunctionHook>(*address, (uintptr_t)&HideMonsterInfo::setName);

            log("[HideMonsterInfo] %s the monster name tag at %p",
                m_hook->isValid() ? "Hooked" : "Failed to hook", (void*)*address);
        }
        else {
            log("[HideMonsterInfo] Failed to find the name tag code");
        }

        log("[HideMonsterInfo] Leaving constructor...");
    }

    HideMonsterInfo::~HideMonsterInfo() {
        if (m_hook != nullptr) {
            m_hook->remove();
        }

        g_mod = nullptr;
    }

    void HideMonsterInfo::onPatchUI() {
        if (m_hook == nullptr || !m_hook->isValid()) {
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

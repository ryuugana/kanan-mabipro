#include <cstdint>

#include <Windows.h>

#include <imgui.h>

#include <Scan.hpp>

#include "HideMonsterInfo.hpp"
#include "Log.hpp"

using namespace std;

namespace kanan {
    static HideMonsterInfo* g_mod{ nullptr };

    // CCatchBox::SetName(this, character) - the ALT name tag builder (Pleione). After its SEH
    // prolog: mov esi, ecx / mov edi, [ebp+8] / test edi, edi / je (skip a null character) /
    // mov edx, [esi+0xd8] / mov dword ptr [esi+0x50], 0xFF000000 (the tag's background colour).
    //
    // Its NPC branch (IsNPC) asks buildRankPrefix (0x6392039f) for the "<mini>WEAKEST </mini>" +
    // name text and gives that to the tag's SetText; the name tag is then drawn only while ALT
    // is held. Leaving the tag without text means the client draws nothing for it
    // (CCatchBox::Render returns early when its compiled text is null).
    constexpr auto setNamePattern =
        "6A 04 B8 ? ? ? ? E8 ? ? ? ? 8B F1 8B 7D 08 85 FF 0F 84 ? ? ? ? 8B 96 D8 00 00 00 C7 46 50 00 00 00 FF";

    // core::ICharacter::IsNPC / IsNamedNPC (Standard.dll).
    using IsCharacterType = bool(__thiscall*)(void* character);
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

    void __fastcall HideMonsterInfo::setName(void* box, uintptr_t edx, void* character) {
        if (g_mod == nullptr) {
            return;
        }

        if (g_mod->m_isEnabled && isMonster(character)) {
            // The tag is left without text: the client draws nothing for it.
            return;
        }

        auto original = (decltype(setName)*)g_mod->m_hook->getOriginal();

        original(box, edx, character);
    }

    HideMonsterInfo::HideMonsterInfo()
        : m_isEnabled{ false },
        m_hook{}
    {
        log("[HideMonsterInfo] Entering constructor...");

        g_mod = this;

        if (auto standard = GetModuleHandleA("Standard.dll")) {
            g_isNPC = (IsCharacterType)GetProcAddress(standard, "?IsNPC@ICharacter@core@@QBE_NXZ");
            g_isNamedNPC = (IsCharacterType)GetProcAddress(standard, "?IsNamedNPC@ICharacter@core@@QBE_NXZ");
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

    void HideMonsterInfo::onUI() {
        if (m_hook == nullptr || !m_hook->isValid()) {
            return;
        }

        if (ImGui::TreeNode("Hide Monster Info")) {
            ImGui::TextWrapped("Hides the monster information (name, rank, level and combat power) the game"
                " shows above monsters while holding ALT. Players, named NPCs and pets keep their names.");
            ImGui::Spacing();
            ImGui::Checkbox("Enabled##HideMonsterInfo", &m_isEnabled);

            ImGui::TreePop();
        }
    }

    void HideMonsterInfo::onConfigLoad(const Config& cfg) {
        m_isEnabled = cfg.get<bool>("HideMonsterInfo.Enabled").value_or(false);
    }

    void HideMonsterInfo::onConfigSave(Config& cfg) {
        cfg.set<bool>("HideMonsterInfo.Enabled", m_isEnabled);
    }
}

#include <Scan.hpp>
#include <Utility.hpp>
#include <imgui.h>

#include "Kanan.hpp"
#include "Log.hpp"
#include "GroundDrawing.hpp"

#include "AutoChangeChannels.hpp"

namespace kanan {
static AutoChangeChannels* g_auto_cc{};
using OnAddFn = void(__fastcall*)(void* condMgr, int conditionId, bool flag);
static OnAddFn g_orig_on_add{};

// 700.2 x64: the character's condition manager (core::IConditionMgr*) lives at CCharacter+0xE0
// (was +0xA4 in the x86 headers; verified via Standard/Pleione code that reads
// *(IConditionMgr**)(character+0xe0) and CCharacter vtable getter 0x1801274f8 mov rax,[rcx+0xe0]).
static constexpr uintptr_t characterConditionMgrOffset = 0xE0;

AutoChangeChannels::AutoChangeChannels() {
    log("[AutoChangeChannels] Entering constructor");

    // The old x86 code scanned client.exe for a call chain into
    // CCharacter::CConditionMgr::AddCondition(ConditionInfo*). Client.exe is only a launcher on
    // 606.1/700.2 (the pattern matched nothing there), and CConditionMgr no longer exists as an
    // exported/RTTI class in 700.2 Pleione.dll. The condition add now goes through the Standard.dll
    // core::IConditionMgr interface; hook OnAdd (void OnAdd(this, id, bool), Standard 0x1801e9596).
    auto standard = GetModuleHandleA("Standard.dll");
    auto onAdd = standard != nullptr
        ? GetProcAddress(standard, "?OnAdd@IConditionMgr@core@@EEAAXW4ECharacterCondition@@_N@Z")
        : nullptr;

    if (onAdd == nullptr) {
        log("[AutoChangeChannels] Failed to find core::IConditionMgr::OnAdd!");
        return;
    }

    log("[AutoChangeChannels] Found core::IConditionMgr::OnAdd @ %p", (void*)onAdd);

    m_add_condition_hook = std::make_unique<FunctionHook>((uintptr_t)onAdd, (uintptr_t)&AutoChangeChannels::hooked_on_add);

    if (m_add_condition_hook->isValid()) {
        g_orig_on_add = (OnAddFn)m_add_condition_hook->getOriginal();
        log("[AutoChangeChannels] Hooked OnAdd");
    }
    else {
        log("[AutoChangeChannels] Failed to hook OnAdd");
        m_add_condition_hook.reset();
    }

    g_auto_cc = this;

    log("[AutoChangeChannels] Leaving constructor");
}

void AutoChangeChannels::onFrame() {
    if (!m_is_enabled || !m_cc_when_targeted) {
        return;
    }

    // Get the local player.
    auto game = g_kanan->getGame();
    auto me = game->getLocalCharacter();

    if (me == nullptr) {
        return;
    }

    auto me_id = me->getID();

    if (!me_id) {
        return;
    }

    // Loop through all the characters and see if any NPC is targetting us.
    auto ents = game->getEntityList();

    if (ents == nullptr) {
        return;
    }

    auto& characters = ents->characters;
    auto node = characters.root;

    for (uint32_t i = 0; i <= characters.count && node != nullptr; ++i, node = node->next) {
        auto character = (KCharacter*)node->character;

        if (character == nullptr) {
            continue;
        }

        auto id = character->getID();

        if (!id || *id < 0x10'F000'0000'0000) {
            continue;
        }

        // If this NPC is targetting us, change channel.
        if (character->targetID == *me_id) {
            game->changeChannel(g_auto_cc->m_channel);
            return;
        }
    }
}

void AutoChangeChannels::onUI() {
    if (ImGui::CollapsingHeader("Auto-Change Channel")) {
        ImGui::TextWrapped("Enabling this makes you change channels whenever you get spiked, fairied, smash bled, or "
                    "(optionally) a monster targets you.");
        ImGui::Checkbox("Enable Auto-Change Channels", &m_is_enabled);
        ImGui::Checkbox("Change Channels When Targeted by Monsters", &m_cc_when_targeted);
        ImGui::SliderInt("Channel", &m_channel, 1, 10);

        if (ImGui::Button("Change Channel Immediately")) {
            auto game = g_kanan->getGame();
            auto localCharacter = game->getLocalCharacter();

            if (localCharacter != nullptr) {
                game->changeChannel(m_channel);
            }
        }
    }
}

void AutoChangeChannels::onConfigLoad(const Config& cfg) {
    m_is_enabled = cfg.get<bool>("AutoChangeChannels.Enabled").value_or(false);
    m_cc_when_targeted = cfg.get<bool>("AutoChangeChannels.WhenTargeted").value_or(false);
}

void AutoChangeChannels::onConfigSave(Config& cfg) {
    cfg.set<bool>("AutoChangeChannels.Enabled", m_is_enabled);
    cfg.set<bool>("AutoChangeChannels.WhenTargetted", m_cc_when_targeted);
}

// 700.2 x64: core::IConditionMgr::OnAdd (Standard.dll 0x1801e9596):
//   void OnAdd(IConditionMgr* this /*rcx*/, ECharacterCondition id /*edx*/, bool flag /*r8b*/)
// Hooks the condition manager the local character owns (CCharacter+0xE0).
// TODO(x64): if a Pleione subclass overrides this virtual and doesn't call the base, the hook
// may not fire - verify in client; fall back to IConditionMgr::Add if needed.
void __fastcall AutoChangeChannels::hooked_on_add(void* condMgr, int conditionId, bool flag) {
    if (g_auto_cc != nullptr && g_auto_cc->m_is_enabled && condMgr != nullptr) {
        // Note: you can find the IDs in data/db/characondition.xml if they ever change or more need
        // to be added.
        switch (conditionId) {
        case 360: // Fairy
        case 317: // Smash bleed
        case 296: // Celestial spike
        {
            auto me = ground::localCharacter();

            if (me != nullptr) {
                auto localCondMgr = *reinterpret_cast<void**>(reinterpret_cast<uintptr_t>(me) + characterConditionMgrOffset);

                if (localCondMgr != nullptr && condMgr == localCondMgr) {
                    auto game = g_kanan->getGame();

                    if (game != nullptr) {
                        game->changeChannel(g_auto_cc->m_channel);
                    }
                }
            }
        }
        }
    }

    if (g_orig_on_add != nullptr) {
        g_orig_on_add(condMgr, conditionId, flag);
    }
}
} // namespace kanan

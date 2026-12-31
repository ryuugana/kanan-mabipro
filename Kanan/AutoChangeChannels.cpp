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
// It is a pleione::CConditionMgr (700.2: 0x60-byte heap object built in FUN_1801c548a:
// `p=operator_new(0x60); FUN_180159e34(p, character); *(void**)(character+0xe0)=p;`;
// FUN_180159e34 stores pleione::CConditionMgr vftable 0x180894658).
static constexpr uintptr_t characterConditionMgrOffset = 0xE0;

// pleione::CConditionMgr (RTTI .?AVCConditionMgr@pleione@@, Pleione.dll):
//   vtable 0x180894658 (RVA 0x894658), same 20-slot layout as core::IConditionMgr.
//   slot 18 (byte +0x90) = OnAdd  -> Pleione 0x18015ad94 (4572 B)  <-- hook target
//   slot 12 (byte +0x60) = GetMeta(bool, CStringT&) -> Pleione 0x18015a238 (reads [this+0x40] map)
//   slot 13 (byte +0x68) = GetMeta(CStringT)        -> Pleione 0x18015a2b2
//   slot 19 (byte +0x98) = OnRemove -> Pleione 0x18015d100
// Standard.dll's `?OnAdd@IConditionMgr@core@@EEAAX...` (0x1801e9596) is only a 1-byte `ret` base
// stub: CConditionMgr overrides OnAdd and never calls the base, and the base Add/Update call the
// virtual through the object's vtable (Standard Update 0x1801e8996: `call [rax+0x90]`), which for
// CCharacter+0xE0 resolves to the Pleione override. So the old base-stub hook could never fire;
// hook the override instead.
static constexpr uintptr_t pleioneConditionMgrVtableRva = 0x894658;
static constexpr uintptr_t pleioneConditionMgrOnAddRva = 0x15AD94;

AutoChangeChannels::AutoChangeChannels() {
    log("[AutoChangeChannels] Entering constructor");

    // The old x86 code scanned client.exe for a call chain into
    // CCharacter::CConditionMgr::AddCondition(ConditionInfo*). Client.exe is only a launcher on
    // 606.1/700.2 (the pattern matched nothing there). In 700.2 the condition manager behind
    // CCharacter+0xE0 is pleione::CConditionMgr (see above); hook its OnAdd override.
    auto pleione = GetModuleHandleA("Pleione.dll");
    auto onAdd = pleione != nullptr
        ? (uintptr_t)pleione + pleioneConditionMgrOnAddRva
        : (uintptr_t)0;

    if (onAdd == 0) {
        log("[AutoChangeChannels] Failed to find pleione::CConditionMgr::OnAdd!");
        return;
    }

    // Sanity check: the object's vtable slot 18 must point at the function we are about to hook.
    auto vtable = reinterpret_cast<uintptr_t*>((uintptr_t)pleione + pleioneConditionMgrVtableRva);
    if (vtable[18] != onAdd) {
        log("[AutoChangeChannels] Unexpected CConditionMgr vtable[18] %p (expected %p) - not hooking",
            (void*)vtable[18], (void*)onAdd);
        return;
    }

    log("[AutoChangeChannels] Found pleione::CConditionMgr::OnAdd @ %p", (void*)onAdd);

    m_add_condition_hook = std::make_unique<FunctionHook>(onAdd, (uintptr_t)&AutoChangeChannels::hooked_on_add);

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

// 700.2 x64: pleione::CConditionMgr::OnAdd (Pleione.dll 0x18015ad94, vtable 0x180894658 slot 18):
//   void OnAdd(CConditionMgr* this /*rcx*/, ECharacterCondition id /*edx*/, bool flag /*r8b*/)
// Hooks the condition manager the local character owns (CCharacter+0xE0).
// Verified: the condition manager at CCharacter+0xE0 is pleione::CConditionMgr (ctor FUN_180159e34
// stores vtable 0x180894658; see FUN_1801c548a), and it OVERRIDES OnAdd (slot 18 -> 0x18015ad94,
// 4572 B) without calling Standard's base stub (0x1801e9596 is a 1-byte `ret`). The virtual is
// dispatched through the object's vtable (Standard IConditionMgr::Update 0x1801e8996 calls
// `[rax+0x90]`), so this hook fires for every condition add on the local character.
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

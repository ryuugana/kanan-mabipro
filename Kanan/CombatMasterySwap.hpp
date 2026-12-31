#pragma once

#include "Mod.hpp"

namespace kanan {
    // Attacking with no skill loaded loads a chosen skill (for example Smash) instead of doing a
    // normal attack. Once that skill is loaded, attacks go through normally so it gets used.
    // Ported from AstralWorld's Combat Mastery Swap (Pleione.dll + Standard.dll).
    //
    // 700.2 (x64): all hooks are FunctionHook (MinHook) detours at function entries (x64 has no
    // inline asm trampolines for the old mid-function jmp patches):
    //   - Pleione.dll FUN_180097B6E (combat attack message builder): the attack message (0x7D00) is
    //     replaced by a skill prepare message (0x6982) carrying the chosen skill id.
    //   - Pleione.dll FUN_1801E7750 (skill message dispatcher): tracks the skill state from the
    //     0x6982 / 0x6986 / 0x6989 messages received.
    //   - Standard.dll core::ISkillMgr::Complete (export): clears the skill state when a skill is
    //     completed.
    // The Mint.dll CMessage exports are resolved by their x64 mangled names.
    class CombatMasterySwap : public Mod {
    public:
        CombatMasterySwap();

        void onUI() override;

        void onConfigLoad(const Config& cfg) override;
        void onConfigSave(Config& cfg) override;

    private:
        bool m_isFound;
        bool m_isEnabled;
        int m_skillID;

        void apply();
    };
}

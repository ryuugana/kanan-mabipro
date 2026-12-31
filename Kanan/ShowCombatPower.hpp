#pragma once

#include <cstdint>
#include <memory>
#include <vector>

#include <FunctionHook.hpp>
#include <Patch.hpp>

#include "PatchMod.hpp"

namespace kanan {
    // Shows the combat power and max HP numbers above characters' names (ported from AstralWorld's
    // ShowCombatPower).
    //
    // 700.2 x64: hooks the name-rank builder buildRankPrefix (Pleione FUN_1801bf30a) with a C++
    // __fastcall hook: the original runs first, then its text is replaced with our numbers followed
    // by the character's display name. A 2-byte patch lets every character (not just NPCs) reach
    // the builder.
    class ShowCombatPower : public PatchMod {
    public:
        ShowCombatPower();
        virtual ~ShowCombatPower();

        void onPatchUI() override;

        void onConfigLoad(const Config& cfg) override;
        void onConfigSave(Config& cfg) override;

    private:
        // CStringT* __fastcall buildRankPrefix(ICharacter* ch /*rcx*/, CStringT* out /*rdx*/)
        static void* __fastcall hookBuildRankPrefix(void* character, void* outCString);

        bool m_showCombatPower;
        bool m_showMaxHP;
        bool m_isApplied;
        bool m_isReady;
        std::vector<Patch> m_patches;
        std::unique_ptr<FunctionHook> m_hook;

        void apply();
    };
}

#pragma once

#include <Patch.hpp>

#include "PatchMod.hpp"

namespace kanan {
    // Lets the Dice Tossing skill throw dice much farther away.
    class FarDiceThrow : public PatchMod {
    public:
        FarDiceThrow();

        void onFrame() override;
        void onPatchUI() override;

        void onConfigLoad(const Config& cfg) override;
        void onConfigSave(Config& cfg) override;

    private:
        bool m_isEnabled;
        bool m_isReady;
        // Whether Skill.dll has been looked at once it was loaded (then a miss is final).
        bool m_isSettled;
        Patch m_patch;

        bool resolve();
        void apply();
    };
}

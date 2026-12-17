#pragma once

#include <Patch.hpp>

#include "PatchMod.hpp"

namespace kanan {
    // Displays live accumulated charges (1-5) on Hailstorm's overhead skill icon
    // using the game's built-in CSkillBalloon stack count indicator (the same red
    // counter Icebolt and other multi-charge skills use).
    //
    // Unlike bolts (MaxStackNum=5), Hailstorm (CSkillBlizzardStrike, SkillID 30307 /
    // 0x7663) has MaxStackNum=1 in skillinfo.xml and accumulates charges by phase
    // (0..3/4/5 depending on rank) while in Waiting state. CSkillBalloon::Render
    // only reads ISkillMgr::GetCurrentStackCount and skips counts <= 1, so Hailstorm
    // never displays a counter natively.
    class HailstormCharges : public PatchMod {
    public:
        HailstormCharges();
        virtual ~HailstormCharges();

        void onPatchUI() override;

        void onConfigLoad(const Config& cfg) override;
        void onConfigSave(Config& cfg) override;

    private:
        bool m_enabled;
        bool m_isAvailable;
        Patch m_patch;

        void apply();
    };
}

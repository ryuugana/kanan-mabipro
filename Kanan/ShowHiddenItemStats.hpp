#pragma once

#include <string>

#include "Mod.hpp"

namespace kanan {
    // Adds the stats the game keeps for an item but doesn't show to its description: the bonuses of
    // shields like the Kite Shield (defense against melee, against critical hits...), the splash of
    // weapons, immunities and so on. They are the values in the <xml> data of the item's row in the
    // item database, which the game's combat code reads.
    class ShowHiddenItemStats : public Mod {
    public:
        ShowHiddenItemStats();
        virtual ~ShowHiddenItemStats();

        std::string getName() override { return "Show Hidden Item Stats"; }

        bool isToggle() const override { return true; }
        void onPatchUI() override;

        void onConfigLoad(const Config& cfg) override;
        void onConfigSave(Config& cfg) override;

    private:
        std::wstring describe(void* item) const;

        bool m_isEnabled;
    };
}

#pragma once

#include "GroundDrawing.hpp"
#include "Mod.hpp"
#include "SkillRange.hpp"

namespace kanan {
    // Draws a ring on the ground around you showing how far your weapon reaches: melee reach against
    // someone your size, or a bow's range with your ranged bonus. It stays while a skill is loaded (to
    // see it next to Final Shot's teleport range, say) unless asked not to, and steps aside when Skill
    // Range already shows the same reach for the loaded skill (Smash, Magnum Shot...).
    class WeaponRange : public Mod, public ground::Drawer {
    public:
        WeaponRange();
        virtual ~WeaponRange();

        std::string getName() override { return "Weapon Range"; }

        void onFrame() override;
        void onUI() override;

        void onConfigLoad(const Config& cfg) override;
        void onConfigSave(Config& cfg) override;

        bool wantsToDraw() override;
        void drawGround(ground::Painter& painter) override;

    private:
        bool m_isEnabled;
        // Whether it's hidden while a skill is loaded.
        bool m_hideWithSkill;
        HoldKey m_holdKey;
        RangeRing m_ring;
        uint32_t m_tick;
        bool m_isHooked;
        // Whether the ground drawing was hooked (once Standard.dll is loaded), and whether the wait
        // for it was logged.
        bool m_isSettled;
        bool m_waitLogged;

        // Hooks the ground drawing; onFrame retries until Standard.dll is there.
        bool resolve();
    };
}

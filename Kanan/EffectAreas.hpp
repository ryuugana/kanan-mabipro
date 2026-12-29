#pragma once

#include <cstdint>
#include <unordered_map>
#include <vector>

#include "GroundDrawing.hpp"
#include "Mod.hpp"
#include "SkillRange.hpp"

namespace kanan {
    // Draws the area around your target that your skill hits, as the game works it out for your
    // character, for skills that hit everything near the target: Fireball, Thunder, Hailstorm, Ice
    // Spear's explosion, Shock's static field (and their magic stones and crystals), Crash Shot's
    // splinters, Spear of Light's and Rage of Wings' line and blast, and Fury of Light's storm around you
    // once its channel ends.
    //
    // While the skill is loaded it's on the character under the mouse (else the one you're aiming at or
    // attacking). Once used, each cast keeps its own area until its
    // hits have come, whatever you load next: Fireball's where it flies to (where the target was when it
    // was thrown), Ice Spear's where the spear stuck until its freeze ends, Shock's static field on its
    // target until it ends.
    //
    // Only your own skills: other characters' casts aren't shown.
    class EffectAreas : public Mod, public ground::Drawer {
    public:
        EffectAreas();
        virtual ~EffectAreas();

        std::string getName() override { return "Effect Areas"; }

        void onFrame() override;
        void onUI() override;

        void onConfigLoad(const Config& cfg) override;
        void onConfigSave(Config& cfg) override;

        bool wantsToDraw() override;
        void drawGround(ground::Painter& painter) override;

    private:
        // An area on the ground: for the loaded skill, or for one used and waiting for its hits.
        struct Area {
            uint16_t skill{ 0 };
            float radius{ 0.0f };
            const char* kind{ "" };
            // What it's on: a character (it follows them, unless it stays put once used), else where
            // it was last seen, or a spot on the ground.
            uint64_t target{ 0 };
            float pos[3]{};
            bool hasPos{ false };
            bool staysPut{ false };
            // Around you (Fury of Light's storm), and whether it ends when its target dies (Shock's
            // field).
            bool aroundYou{ false };
            bool endsWithTarget{ false };
            // Whether it can be on you or anyone friendly (Shock: its field around you, or your pet...);
            // else only on those you can attack.
            bool allowsSelf{ false };
            // A line from you to a blast (Spear of Light, Rage of Wings, Ice Spear) instead of a circle:
            // how wide each side, whether it stops inside the blast (Spear of Light), whether the blast
            // is on the target (Ice Spear; else one radius in front of it), whether the line only hits
            // as it's cast (Ice Spear's freeze: once used, only the blast is left), and where it starts
            // once used (else from you).
            bool isLine{ false };
            bool lineStops{ false };
            bool blastOnTarget{ false };
            bool lineAtCast{ false };
            float lineHalf{ 0.0f };
            float from[3]{};
            bool hasFrom{ false };
            // Once used: when, how long it stays at least, and how long after the skill was last
            // going.
            uint32_t usedTick{ 0 };
            uint32_t goingTick{ 0 };
            uint32_t showFor{ 0 };
            uint32_t linger{ 0 };
            // Its use has stopped going: a later use of the same skill (Hailstorm's next shot) isn't
            // its own.
            bool wasGoing{ false };
            bool isOver{ false };
            // Its points on the ground.
            ground::Disc disc;
            ground::Quads line;
            float lineEnd[2]{};
        };

        // The loaded skill's area: sets it up, keeps its size and timing current, and aims it.
        void aim(void* me, uint16_t loaded, uint32_t now);
        // Turns the loaded skill's area into a used one (it was cast).
        void use(void* me, uint32_t now);
        // Whether the loaded skill's area goes on a character you aim at (not 0).
        bool canAimAt(void* me, uint64_t target) const;
        // Draws an area (moving it with its target first).
        void draw(ground::Painter& painter, void* me, Area& area, bool isUsed);
        // The splash around a target for the skill (0 if it has none), and what it is.
        float targetArea(void* me, uint16_t skill, const char*& kind);
        // How far along the skill is (core::ESkillProgress: 1 preparing, 2 loaded, 3 used, 4
        // completing; 0 none).
        int progressOf(void* me, uint16_t skill);
        // Works out the loaded skill's timing (see m_timing).
        void planTiming(void* me);
        // Gives back every area's points.
        void releaseAll();
        // Draws active Rain Casting clouds (and preview ring while casting Rain Casting).
        void drawRainClouds(ground::Painter& painter, void* me, uint16_t loaded);

        bool m_isEnabled;
        // Only drawn while its key is held, if asked (casts are still followed meanwhile).
        HoldKey m_holdKey;
        // Whether used areas stay until their hits come (else only the area while aiming).
        bool m_keepAfterCast;
        bool m_showRainClouds;
        bool m_showOtherRainClouds;
        RangeRing m_targetRing;
        RangeRing m_rainCloudRing;

        // Cached ground discs for active Rain Casting cloud props (keyed by prop entity ID)
        // and the local cast-preview ring while preparing/processing Rain Casting.
        std::unordered_map<uint64_t, ground::Disc> m_rainDiscs;
        ground::Disc m_rainPreviewDisc;

        // The loaded skill's area (skill 0: none), and the used ones waiting for their hits.
        Area m_aim;
        std::vector<Area> m_used;

        // About the loaded skill: when its size was last worked out, the last skill use seen
        // (ground::lastSkillUse, so each counts once), whether it's been clicked on its target (you may
        // walk there before it's used), and whether it's been used (it can still show as going).
        uint32_t m_radiusTick;
        uint32_t m_seenUse;
        bool m_isClicked;
        bool m_isUsed;
        // Its timing, worked out while it's loaded (a crystal forgets its spell once used): what kind,
        // whether it stays where it's used, its delay (ms) and speed.
        int m_timing;
        bool m_staysWhereUsed;
        uint32_t m_delay;
        float m_speed;

        bool m_isHooked;
        // Whether the game's exports were looked up (once Standard.dll and Skill.dll are loaded).
        bool m_isSettled;
        bool m_waitLogged;

        // Looks the game's exports up and hooks the ground drawing; onFrame retries until the
        // game's libraries are there.
        bool resolve();
    };
}

#pragma once

#include <cstdint>
#include <string>

#include "GroundDrawing.hpp"
#include "Hotkey.hpp"
#include "Mod.hpp"

namespace kanan {
    // An indicator's "Show only while holding a key" option: off, it always shows; on, only while the
    // key is held (Ctrl unless changed: the game's targeting key, which MabiPro doesn't let you rebind)
    // and the game, not another window, has the keyboard. Each indicator has its own.
    class HoldKey {
    public:
        HoldKey();

        // Whether the indicator shows now.
        bool allows() const;

        // Its checkbox and key picker. id keeps them apart in the menu.
        void onUI(const char* id);
        // In the config, under prefix ("SkillRange." ...).
        void load(const Config& cfg, const std::string& prefix);
        void save(Config& cfg, const std::string& prefix) const;

    private:
        bool m_onlyWithKey;
        Hotkey m_key;
    };

    // A ring around your character on the ground: how it looks (its colour, how opaque its edge and
    // inside are, how wide its edge is) and what it shows. Used by Skill Range and Weapon Range.
    class RangeRing {
    public:
        RangeRing(float red, float green, float blue, float edge, float fill, float width);

        // What it shows: the range (the game's number), the ring drawn for it (smaller for melee reach
        // and Windmill: to a hurtbox's edge), and what kind of range it is. A radius of 0 shows nothing.
        void show(float radius, float drawRadius, bool isToEdge, const char* kind);
        bool isShowing() const { return m_drawRadius > 0.0f; }

        // Lays it on the ground under the character (again only once they've moved a little) and draws it.
        void draw(ground::Painter& painter, void* character);
        // Gives its points back.
        void release();
        // Draws another disc in this ring's look: radius around x, y, z. disc holds its points (kept by
        // the caller, laid again only when it moved or changed).
        void drawAt(ground::Painter& painter, ground::Disc& disc, float x, float y, float z, float radius) const;
        // Draws flat pieces on the ground (a strip) in this ring's colour, as opaque as its inside (or
        // a little, with no inside).
        void drawPieces(ground::Painter& painter, const ground::Quads& pieces) const;

        // Its look settings, and what it's showing. id keeps the settings apart in the menu.
        void onUI(const char* id);
        // Its look in the config, under prefix ("SkillRange." ...).
        void load(const Config& cfg, const std::string& prefix);
        void save(Config& cfg, const std::string& prefix) const;

    private:
        float m_defaults[6];
        float m_color[4];
        float m_edge;
        float m_fill;
        float m_width;

        float m_radius;
        float m_drawRadius;
        bool m_isToEdge;
        const char* m_kind;

        // The ring on the ground, and how far you've moved since it was laid (it's drawn moved by this).
        ground::Disc m_disc;
        float m_offsetX;
        float m_offsetZ;
    };

    // Draws a ring on the ground around you showing how far the loaded skill reaches: its cast range
    // (bolts, Fireball, Healing...), its area around you (Windmill, Stomp), its teleport range (Final
    // Hit, Final Shot), or, for attack skills, your weapon's reach. Every size is the game's own number
    // for your character. (Your weapon's own ring is Weapon Range's.)
    //
    // Melee reach and Windmill's ring measure to the edge of a hurtbox (on or off), so the ring
    // touching a hurtbox (or a target's body) means in reach. Drawn by ground::Painter (see GroundDrawing.hpp).
    class SkillRange : public Mod, public ground::Drawer {
    public:
        SkillRange();
        virtual ~SkillRange();

        std::string getName() override { return "Skill Range"; }

        void onFrame() override;
        void onUI() override;

        void onConfigLoad(const Config& cfg) override;
        void onConfigSave(Config& cfg) override;

        bool wantsToDraw() override;
        void drawGround(ground::Painter& painter) override;

        // What the loaded skill (or, with none, your weapon) measures its reach to: a target's size
        // (melee reach, Windmill: its hurtbox), its middle (bolts, Healing, alchemy, bows), or neither
        // (no range). Worked out even with Skill Range off.
        enum class Target {
            None,
            Size,
            Middle,
        };

        static Target loadedSkillTarget();

        // For Weapon Range: your weapon's ring (its reach, the ring drawn for it, whether that's to a
        // hurtbox's edge, and what it is), whether a skill is loaded, and whether Skill Range is already
        // drawing your weapon's reach for it (Smash, Magnum Shot...).
        static bool weaponRing(void* character, float& radius, float& drawRadius, bool& isToEdge, const char*& kind);
        static bool isSkillLoaded(void* character);
        static bool isDrawingWeaponReach();

        // For Effect Areas: the character's loaded skill (0 if none), its skill class's name (CSkillFireball...),
        // the game's splash radius for it (ISkillMgr::GetSplashRadius), and a Skill.dll function of its
        // class called for the character (a float, or else a whole number; 0 if it can't be).
        static uint16_t loadedSkill(void* character);
        static bool skillClass(void* character, uint16_t skill, char* out, size_t size);
        static float splashRadius(void* character, uint16_t skill);
        static float callSkillFunction(void* character, uint16_t skill, uintptr_t address, bool isFloat);
        // The spell a loaded mana forming crystal casts (Thunder, Fireball, Ice Spear), or 0.
        static uint16_t crystalSpell(void* character, uint16_t skill);
        // A function of that spell's class called at the crystal's level (address 0: the spell's splash
        // radius), as the crystal's own functions call it; 0 if it can't be.
        static float crystalSpellValue(void* character, uint16_t skill, uintptr_t address, bool isFloat);
        // A number from the skill's data for your rank (core::SSkillLevelDesc), at the offset; 0 if
        // none. For a Skill.dll export that was dropped but only read such a field (Ice Spear's
        // attack width).
        static float levelValueAt(void* character, uint16_t skill, uintptr_t offset);

    private:
        // Works out the ring for the loaded skill.
        void update(void* character);

        bool m_isEnabled;
        HoldKey m_holdKey;
        RangeRing m_ring;

        // The skill the ring is for, and when it was worked out (again when the skill changes, and a
        // few times a second: equipment and rank can change it).
        uint16_t m_radiusSkill;
        uint32_t m_radiusTick;

        bool m_isHooked;
        // Whether the game's exports were looked up (once Standard.dll and Skill.dll are loaded).
        bool m_isSettled;
        bool m_waitLogged;

        // Looks the game's exports up and hooks the ground drawing; onFrame retries until the
        // game's libraries are there.
        bool resolve();
    };
}

#pragma once

#include <cstdint>
#include <unordered_map>

#include "GroundDrawing.hpp"
#include "Mod.hpp"
#include "SkillRange.hpp"

namespace kanan {
    // Draws every character's hurtbox on the ground (those you can attack; pets, friendly NPCs and the
    // rest you can't attack, players outside PvP too, unless turned off): how much
    // bigger than its middle a target counts as for melee reach (normal attacks, Smash, Windmill...).
    // The game measures those between the middles of you and the target, allowing for both your
    // sizes (race attack range times body scale): half each while both are under 300, otherwise the
    // larger whole. So big monsters (Ogres, Giant Spiders) are reached from much further away.
    //
    // A hurtbox here is the target's share of that reach, worked out against your size: with Skill
    // Range on (melee reach, Windmill), your ring touching a hurtbox means it's in reach. Healing and
    // other cast ranges are measured to the middle, so size doesn't matter for them.
    class Hurtboxes : public Mod, public ground::Drawer {
    public:
        Hurtboxes();
        virtual ~Hurtboxes();

        std::string getName() override { return "Hurtboxes"; }

        void onFrame() override;
        void onUI() override;

        void onConfigLoad(const Config& cfg) override;
        void onConfigSave(Config& cfg) override;

        bool wantsToDraw() override;
        void drawGround(ground::Painter& painter) override;

    private:
        // What a character is, for which ones are shown: a pet, a friendly NPC, one you can't attack
        // (chickens, sheep, players outside PvP...), or one you can.
        enum class Kind : uint8_t { Unknown, Pet, Npc, CantAttack, Attackable };

        // A character's hurtbox and centre cross on the ground, the frame it was last seen, and what it
        // is (looked at again every so often: who you can attack can change).
        struct Shown {
            ground::Disc disc;
            ground::Quads cross;
            uint32_t frame;
            Kind kind{ Kind::Unknown };
            uint32_t kindTick{ 0 };
        };

        // What a character is (checkHittable: whether to ask if you can attack them, else they count as
        // attackable).
        Kind kindOf(void* me, void* character, uint64_t id, bool checkHittable) const;
        bool isKindShown(Kind kind) const;

        bool m_isEnabled;
        HoldKey m_holdKey;
        // Whether pets, friendly NPCs and characters you can't attack (chickens, sheep...) get one.
        bool m_showPets;
        bool m_showNpcs;
        bool m_showCantAttack;
        // Whether "can attack" means a real enemy (your relation with them), not what the game lets you
        // attack (Basic Ghost Lock makes that everyone).
        bool m_onlyRealEnemies;
        // The colour (its alpha stays 1), and how opaque the edge and the inside are.
        float m_color[4];
        float m_edge;
        float m_fill;
        // How wide the edge is.
        float m_width;
        // Whether a cross is drawn at each character's middle (what cast ranges are measured to), its
        // colour (with its opacity), and its size (from the middle to a tip).
        bool m_showCross;
        // Whether only the one the loaded skill measures to is shown (circle or cross).
        bool m_matchSkill;
        float m_crossColor[4];
        float m_crossSize;
        // Whether the cross is drawn over characters (else their models and equipment cover it).
        bool m_crossOver;

        std::unordered_map<uint64_t, Shown> m_shown;
        uint32_t m_frame;
        bool m_isHooked;
        // Whether the game's exports were looked up (once Standard.dll is loaded), and whether the
        // wait for it was logged.
        bool m_isSettled;
        bool m_waitLogged;

        // Looks the game's exports up and hooks the ground drawing; onFrame retries until
        // Standard.dll is there.
        bool resolve();
    };
}

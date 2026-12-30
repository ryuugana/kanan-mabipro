#include <imgui.h>

#include "Log.hpp"
#include "WeaponRange.hpp"

using namespace std;

namespace kanan {
    WeaponRange::WeaponRange()
        : m_isEnabled{ false },
        m_hideWithSkill{ false },
        m_holdKey{},
        m_ring{ 1.0f, 0.95f, 0.8f, 0.8f, 0.1f, 10.0f },
        m_tick{ 0 },
        m_isHooked{ false },
        m_isSettled{ false },
        m_waitLogged{ false }
    {
        // The game's libraries are loaded around when Kanan starts, so the ground drawing may not be
        // there yet: onFrame looks again until it is.
        resolve();
    }

    bool WeaponRange::resolve() {
        if (m_isSettled) {
            return m_isHooked;
        }

        if (GetModuleHandleA("Standard.dll") == nullptr) {
            if (!m_waitLogged) {
                m_waitLogged = true;
                log("[WeaponRange] Standard.dll isn't loaded yet; waiting for it to set up");
            }

            return false;
        }

        // Loaded: from here on a miss is the game's code having moved.
        m_isSettled = true;

        m_isHooked = ground::addDrawer(this);

        log("[WeaponRange] %s", m_isHooked ? "Ready" : "Failed to hook the ground drawing");

        return m_isHooked;
    }

    WeaponRange::~WeaponRange() {
        if (m_isHooked) {
            ground::removeDrawer(this);
        }
    }

    void WeaponRange::onFrame() {
        ground::onFrame();

        if (!m_isSettled) {
            resolve();
        }

        // Turned off: the ring's points are given back (they're made again when it's turned on).
        if (!m_isEnabled) {
            m_ring.release();
            m_ring.show(0.0f, 0.0f, false, "");
        }
    }

    bool WeaponRange::wantsToDraw() {
        return m_isEnabled;
    }

    void WeaponRange::drawGround(ground::Painter& painter) {
        auto character = ground::localCharacter();

        if (character == nullptr) {
            return;
        }

        // Worked out a few times a second (your weapon, your ranged bonus and Hurtboxes can change it).
        auto now = GetTickCount();

        if (m_tick == 0 || now - m_tick > 250) {
            float radius{};
            float drawRadius{};
            auto isToEdge = false;
            const char* kind = "";
            auto isShown = SkillRange::weaponRing(character, radius, drawRadius, isToEdge, kind);

            // Hidden while a skill is loaded, if asked.
            if (m_hideWithSkill && SkillRange::isSkillLoaded(character)) {
                isShown = false;
            }

            m_ring.show(isShown ? radius : 0.0f, isShown ? drawRadius : 0.0f, isToEdge, kind);
            m_tick = now;
        }

        // Only while its key is held, if asked; and not while Skill Range is showing the same reach for
        // the loaded skill (Smash, Magnum Shot...: checked every frame, as its ring can come and go
        // with its own key).
        if (!m_holdKey.allows() || SkillRange::isDrawingWeaponReach()) {
            return;
        }

        m_ring.draw(painter, character);
    }

    void WeaponRange::onUI() {
        if (!m_isHooked) {
            return;
        }

        if (ImGui::TreeNode("Weapon Range")) {
            // All text here wraps at the window's edge (the grey notes too).
            ImGui::PushTextWrapPos(0.0f);
            ImGui::TextWrapped("A ring around you showing how far your weapon reaches.");
            ImGui::Spacing();
            ImGui::Checkbox("Enabled##WeaponRange", &m_isEnabled);
            ImGui::Checkbox("Hide while a skill is loaded##WeaponRange", &m_hideWithSkill);
            m_holdKey.onUI("WeaponRange");
            m_ring.onUI("WeaponRange");
            ImGui::PopTextWrapPos();
            ImGui::TreePop();
        }
    }

    void WeaponRange::onConfigLoad(const Config& cfg) {
        // It used to be Skill Range's "Show my weapon's reach with no skill loaded" (on unless turned off).
        auto wasShownBySkillRange = cfg.get<bool>("SkillRange.Enabled").value_or(false) &&
            cfg.get<bool>("SkillRange.ShowWeapon").value_or(true);

        m_isEnabled = cfg.get<bool>("WeaponRange.Enabled").value_or(wasShownBySkillRange);
        m_hideWithSkill = cfg.get<bool>("WeaponRange.HideWithSkill").value_or(false);
        m_holdKey.load(cfg, "WeaponRange.");
        m_ring.load(cfg, "WeaponRange.");
    }

    void WeaponRange::onConfigSave(Config& cfg) {
        cfg.set<bool>("WeaponRange.Enabled", m_isEnabled);
        cfg.set<bool>("WeaponRange.HideWithSkill", m_hideWithSkill);
        m_holdKey.save(cfg, "WeaponRange.");
        m_ring.save(cfg, "WeaponRange.");
    }
}

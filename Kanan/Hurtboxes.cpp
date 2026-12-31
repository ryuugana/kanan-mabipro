#include <cmath>

#include <imgui.h>

#include "Log.hpp"
#include "SkillRange.hpp"
#include "Hurtboxes.hpp"

using namespace std;

namespace kanan {
    // How many characters are looked at, how many steps around a hurtbox, and how far a character
    // moves before the ground under its hurtbox is looked at again (it moves with them in between).
    constexpr int maxCharacters = 1024;
    constexpr int hurtboxSteps = 40;
    constexpr float rebuildDistance = 8.0f;
    // How thick a centre cross's bars are, against its size (and at least).
    constexpr float crossThickness = 0.25f;
    constexpr float minCrossThickness = 3.0f;

    // How often what each character is gets looked at again.
    constexpr uint32_t kindInterval = 100;

    static ground::CharacterEntry g_characters[maxCharacters]{};

    // Standard.dll's checks (called on the game's characters): whether a character is an NPC (anyone
    // not a player or pet, monsters too) and a friendly one (the client shows no target mark on those),
    // and your relation with someone (-1: an enemy, what IsHittableEnemy asks first: PvP, elves against
    // giants... make players enemies). Whether you can attack someone is ground::canAttack.
    using CharacterCheckFn = bool(__thiscall*)(void* character);
    using RelationFn = int(__thiscall*)(void* me, uint64_t id);

    constexpr int enemyRelation = -1;

    static CharacterCheckFn g_isNpc{ nullptr };
    static CharacterCheckFn g_isGoodNpc{ nullptr };
    static RelationFn g_relationWith{ nullptr };

    Hurtboxes::Kind Hurtboxes::kindOf(void* me, void* character, uint64_t id, bool checkHittable) const {
        // (Players are whatever you can do to them: attackable only in PvP, elves against giants...)
        if (ground::isPet(id)) {
            return Kind::Pet;
        }

        __try {
            if (g_isNpc != nullptr && g_isGoodNpc != nullptr && g_isNpc(character) && g_isGoodNpc(character)) {
                return Kind::Npc;
            }

            // (Not asked when ones you can't attack are shown anyway: counted as attackable.)
            if (!checkHittable) {
                return Kind::Attackable;
            }

            // Only real enemies, if asked (Basic Ghost Lock left out): by your relation with them.
            if (m_onlyRealEnemies && g_relationWith != nullptr) {
                return g_relationWith(me, id) == enemyRelation ? Kind::Attackable : Kind::CantAttack;
            }

            // Else whatever the game lets you attack (with Basic Ghost Lock on: everyone).
            return ground::canAttack(me, id) ? Kind::Attackable : Kind::CantAttack;
        }
        __except (EXCEPTION_EXECUTE_HANDLER) {
        }

        return Kind::Unknown;
    }

    bool Hurtboxes::isKindShown(Kind kind) const {
        switch (kind) {
        case Kind::Pet: return m_showPets;
        case Kind::Npc: return m_showNpcs;
        case Kind::CantAttack: return m_showCantAttack;
        default: return true;
        }
    }

    Hurtboxes::Hurtboxes()
        : m_isEnabled{ false },
        m_holdKey{},
        m_showPets{ true },
        m_showNpcs{ true },
        m_showCantAttack{ true },
        m_onlyRealEnemies{ false },
        m_color{ 1.0f, 0.3f, 0.25f, 1.0f },
        m_edge{ 0.9f },
        m_fill{ 0.25f },
        m_width{ 6.0f },
        m_showCross{ false },
        m_matchSkill{ false },
        m_crossColor{ 1.0f, 0.9f, 0.2f, 1.0f },
        m_crossSize{ 20.0f },
        m_crossOver{ false },
        m_shown{},
        m_frame{ 0 },
        m_isHooked{ false },
        m_isSettled{ false },
        m_waitLogged{ false }
    {
        // Standard.dll is loaded by the game some time after Kanan starts, so the exports may not be
        // there yet: onFrame looks again until it is.
        resolve();
    }

    bool Hurtboxes::resolve() {
        if (m_isSettled) {
            return m_isHooked;
        }

        auto standard = GetModuleHandleA("Standard.dll");

        if (standard == nullptr) {
            if (!m_waitLogged) {
                m_waitLogged = true;
                log("[Hurtboxes] Standard.dll isn't loaded yet; waiting for it to set up");
            }

            return false;
        }

        // Loaded: from here on a miss is the game's code having moved.
        m_isSettled = true;

        g_isNpc = (CharacterCheckFn)GetProcAddress(standard, "?IsNPC@ICharacter@core@@QEBA_NXZ");
        g_isGoodNpc = (CharacterCheckFn)GetProcAddress(standard, "?IsGoodNPC@ICharacter@core@@QEBA_NXZ");
        g_relationWith = (RelationFn)GetProcAddress(standard, "?GetRelationWith@ICharacter@core@@QEAA?AW4ECRelation@@_K@Z");

        if (g_isNpc == nullptr || g_isGoodNpc == nullptr || g_relationWith == nullptr) {
            log("[Hurtboxes] Optional exports missing: IsNPC %d, IsGoodNPC %d, GetRelationWith %d",
                g_isNpc != nullptr, g_isGoodNpc != nullptr, g_relationWith != nullptr);
        }

        m_isHooked = ground::addDrawer(this);

        log("[Hurtboxes] %s", m_isHooked ? "Ready" : "Failed to hook the ground drawing");

        return m_isHooked;
    }

    Hurtboxes::~Hurtboxes() {
        if (m_isHooked) {
            ground::removeDrawer(this);
        }
    }

    void Hurtboxes::onFrame() {
        ground::onFrame();

        if (!m_isSettled) {
            resolve();
        }

        ++m_frame;

        auto isShowing = m_isHooked && m_isEnabled;

        // Turned off: the hurtboxes' points are given back.
        if (!isShowing && !m_shown.empty()) {
            std::unordered_map<uint64_t, Shown>{}.swap(m_shown);
        }
    }

    bool Hurtboxes::wantsToDraw() {
        return m_isEnabled;
    }

    void Hurtboxes::drawGround(ground::Painter& painter) {
        auto me = ground::localCharacter();
        auto myId = ground::localId();

        // Only while its key is held, if asked (what's laid stays, ready for when it is).
        if (me == nullptr || !m_holdKey.allows()) {
            return;
        }

        auto mySize = ground::attackSize(me);

        if (mySize <= 0.0f) {
            return;
        }

        auto count = ground::listCharacters(g_characters, maxCharacters);
        auto rim = ground::color(m_color, m_edge);
        auto fill = ground::color(m_color, m_fill);
        auto crossColor = ground::color(m_crossColor);
        auto thickness = fmaxf(m_crossSize * crossThickness, minCrossThickness);
        auto now = GetTickCount();
        auto needsKind = !m_showPets || !m_showNpcs || !m_showCantAttack;

        // What's shown: the circle (what melee reach and Windmill measure to) and, if wanted, the cross
        // (what cast ranges measure to); or, matching the loaded skill, only the one it measures to.
        auto showCircle = true;
        auto showCross = m_showCross;

        if (m_matchSkill) {
            auto target = SkillRange::loadedSkillTarget();

            if (target == SkillRange::Target::Size) {
                showCross = false;
            }
            else if (target == SkillRange::Target::Middle) {
                showCircle = false;
                showCross = true;
            }
        }

        // Every character the game knows of (it only knows those near enough to be sent to it).
        for (int i = 0; i < count; ++i) {
            auto& entry = g_characters[i];

            // (Not you, the dead, or the client's own copies: Demigod afterimages, clones...)
            if (entry.id == myId || entry.character == me || ground::isDead(entry.character) ||
                ground::isClientOnly(entry.id, entry.character)) {
                continue;
            }

            float x{};
            float y{};
            float z{};

            if (!ground::feetPosition(entry.character, x, y, z)) {
                continue;
            }

            auto size = ground::attackSize(entry.character);

            if (size <= 0.0f) {
                continue;
            }

            // Their share of the reach between you (see ground::meleeReach): half their size while
            // you're both under 300, otherwise the larger whole less your half. Only sizes count, never
            // skills (Skill Range's ring takes what a skill adds).
            auto radius = ground::meleeReach(mySize, size) - mySize * 0.5f;

            if (radius < 1.0f) {
                continue;
            }

            auto& shown = m_shown[entry.id];

            shown.frame = m_frame;

            // Not for the kinds turned off (pets, friendly NPCs, ones you can't attack). What they are is
            // only looked at when some are off, and whether you can attack them (the costly one) only
            // when those are.
            if (needsKind && (shown.kind == Kind::Unknown || now - shown.kindTick > kindInterval)) {
                shown.kind = kindOf(me, entry.character, entry.id, !m_showCantAttack);
                shown.kindTick = now;
            }

            if (needsKind && !isKindShown(shown.kind)) {
                if (shown.disc.rim.capacity() != 0 || shown.cross.corners.capacity() != 0) {
                    shown.disc = ground::Disc{};
                    shown.cross = ground::Quads{};
                }

                continue;
            }

            if (showCircle) {
                auto width = fminf(m_width, radius * 0.5f);
                auto dx = x - shown.disc.x;
                auto dz = z - shown.disc.z;

                if (shown.disc.rim.empty() || fabsf(dx) >= rebuildDistance || fabsf(dz) >= rebuildDistance ||
                    fabsf(radius - shown.disc.radius) >= 0.5f || width != shown.disc.width) {
                    ground::buildDisc(shown.disc, x, y, z, radius, width, hurtboxSteps);
                    dx = 0.0f;
                    dz = 0.0f;
                }

                painter.draw(shown.disc, dx, dz, rim, fill);
            }
            else if (shown.disc.rim.capacity() != 0) {
                shown.disc = ground::Disc{};
            }

            // The middle, which cast ranges (bolts, Healing, alchemy, bows) are measured to.
            if (showCross) {
                auto crossX = x - shown.cross.x;
                auto crossZ = z - shown.cross.z;

                if (shown.cross.corners.empty() || fabsf(crossX) >= rebuildDistance ||
                    fabsf(crossZ) >= rebuildDistance || m_crossSize != shown.cross.size) {
                    ground::buildCross(shown.cross, x, y, z, m_crossSize, thickness);
                    crossX = 0.0f;
                    crossZ = 0.0f;
                }

                painter.draw(shown.cross, crossX, crossZ, crossColor,
                    m_crossOver ? ground::Depth::Over : ground::Depth::Close);
            }
            else if (shown.cross.corners.capacity() != 0) {
                shown.cross = ground::Quads{};
            }
        }

        // Characters no longer shown are let go of.
        for (auto it = m_shown.begin(); it != m_shown.end();) {
            it = it->second.frame != m_frame ? m_shown.erase(it) : std::next(it);
        }
    }

    void Hurtboxes::onUI() {
        if (!m_isHooked) {
            return;
        }

        if (ImGui::TreeNode("Hurtboxes")) {
            // All text here wraps at the window's edge (the grey notes too).
            ImGui::PushTextWrapPos(0.0f);
            ImGui::TextWrapped("A circle under every character showing how big they are to melee attacks."
                " Your melee ring touching it means in reach.");
            ImGui::Spacing();
            ImGui::Checkbox("Enabled##Hurtboxes", &m_isEnabled);
            m_holdKey.onUI("Hurtboxes");
            ImGui::Checkbox("Show on pets##Hurtboxes", &m_showPets);
            ImGui::Checkbox("Show on NPCs##Hurtboxes", &m_showNpcs);
            ImGui::Checkbox("Show on characters you can't attack##Hurtboxes", &m_showCantAttack);
            ImGui::TextDisabled("Like chickens, sheep, and players outside PvP. Anyone you can attack always shows.");
            ImGui::Checkbox("Ignore Basic Ghost Lock##Hurtboxes", &m_onlyRealEnemies);
            ImGui::TextDisabled("Ghost Lock lets you attack anyone, so with characters you can't attack hidden,"
                " everyone still shows. On: players only show when they're your enemy in PvP.");
            ImGui::ColorEdit3("Colour##Hurtboxes", m_color);
            ImGui::SliderFloat("Edge opacity##Hurtboxes", &m_edge, 0.0f, 1.0f, "%.2f");
            ImGui::SliderFloat("Inside fill##Hurtboxes", &m_fill, 0.0f, 1.0f, "%.2f");
            ImGui::TextDisabled("0 hides the edge or the inside.");
            ImGui::SliderFloat("Edge width##Hurtboxes", &m_width, 1.0f, 40.0f, "%.0f");
            ImGui::Checkbox("Show centre cross##Hurtboxes", &m_showCross);
            ImGui::TextDisabled("Bolts, Healing, alchemy and bows aim at the middle: the cross inside your ring"
                " means in range.");

            ImGui::Checkbox("Switch between circle and cross for my loaded skill##Hurtboxes", &m_matchSkill);
            ImGui::TextDisabled("The circle for melee skills, the cross for bolts, Healing, alchemy and bows.");

            if (m_showCross || m_matchSkill) {
                ImGui::ColorEdit4("Cross colour##Hurtboxes", m_crossColor, ImGuiColorEditFlags_AlphaBar);
                ImGui::SliderFloat("Cross size##Hurtboxes", &m_crossSize, 8.0f, 60.0f, "%.0f");
                ImGui::Checkbox("Draw the cross over characters##Hurtboxes", &m_crossOver);
                ImGui::TextDisabled("Off: characters standing on it can cover it.");
            }

            ImGui::PopTextWrapPos();
            ImGui::TreePop();
        }
    }

    void Hurtboxes::onConfigLoad(const Config& cfg) {
        m_isEnabled = cfg.get<bool>("Hurtboxes.Enabled").value_or(false);
        m_holdKey.load(cfg, "Hurtboxes.");
        m_showPets = cfg.get<bool>("Hurtboxes.ShowPets").value_or(true);
        m_showNpcs = cfg.get<bool>("Hurtboxes.ShowNpcs").value_or(true);
        m_showCantAttack = cfg.get<bool>("Hurtboxes.ShowCantAttack").value_or(true);
        m_onlyRealEnemies = cfg.get<bool>("Hurtboxes.IgnoreGhostLock").value_or(false);
        m_color[0] = cfg.get<float>("Hurtboxes.ColorR").value_or(1.0f);
        m_color[1] = cfg.get<float>("Hurtboxes.ColorG").value_or(0.3f);
        m_color[2] = cfg.get<float>("Hurtboxes.ColorB").value_or(0.25f);
        m_color[3] = 1.0f;
        // Before there was an edge opacity, the colour's alpha was it.
        m_edge = cfg.get<float>("Hurtboxes.EdgeOpacity").value_or(cfg.get<float>("Hurtboxes.ColorA").value_or(0.9f));
        m_fill = cfg.get<float>("Hurtboxes.Fill").value_or(0.25f);
        m_width = cfg.get<float>("Hurtboxes.Width").value_or(6.0f);
        m_showCross = cfg.get<bool>("Hurtboxes.ShowCross").value_or(false);
        m_matchSkill = cfg.get<bool>("Hurtboxes.MatchSkill").value_or(false);
        m_crossColor[0] = cfg.get<float>("Hurtboxes.CrossR").value_or(1.0f);
        m_crossColor[1] = cfg.get<float>("Hurtboxes.CrossG").value_or(0.9f);
        m_crossColor[2] = cfg.get<float>("Hurtboxes.CrossB").value_or(0.2f);
        m_crossColor[3] = cfg.get<float>("Hurtboxes.CrossA").value_or(1.0f);
        m_crossSize = cfg.get<float>("Hurtboxes.CrossSize").value_or(20.0f);
        m_crossOver = cfg.get<bool>("Hurtboxes.CrossOver").value_or(false);
    }

    void Hurtboxes::onConfigSave(Config& cfg) {
        cfg.set<bool>("Hurtboxes.Enabled", m_isEnabled);
        m_holdKey.save(cfg, "Hurtboxes.");
        cfg.set<bool>("Hurtboxes.ShowPets", m_showPets);
        cfg.set<bool>("Hurtboxes.ShowNpcs", m_showNpcs);
        cfg.set<bool>("Hurtboxes.ShowCantAttack", m_showCantAttack);
        cfg.set<bool>("Hurtboxes.IgnoreGhostLock", m_onlyRealEnemies);
        cfg.set<float>("Hurtboxes.ColorR", m_color[0]);
        cfg.set<float>("Hurtboxes.ColorG", m_color[1]);
        cfg.set<float>("Hurtboxes.ColorB", m_color[2]);
        cfg.set<float>("Hurtboxes.EdgeOpacity", m_edge);
        cfg.set<float>("Hurtboxes.Fill", m_fill);
        cfg.set<float>("Hurtboxes.Width", m_width);
        cfg.set<bool>("Hurtboxes.ShowCross", m_showCross);
        cfg.set<bool>("Hurtboxes.MatchSkill", m_matchSkill);
        cfg.set<float>("Hurtboxes.CrossR", m_crossColor[0]);
        cfg.set<float>("Hurtboxes.CrossG", m_crossColor[1]);
        cfg.set<float>("Hurtboxes.CrossB", m_crossColor[2]);
        cfg.set<float>("Hurtboxes.CrossA", m_crossColor[3]);
        cfg.set<float>("Hurtboxes.CrossSize", m_crossSize);
        cfg.set<bool>("Hurtboxes.CrossOver", m_crossOver);
    }
}

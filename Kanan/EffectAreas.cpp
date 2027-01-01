#include <cmath>
#include <unordered_map>

#include <imgui.h>

#include "Log.hpp"
#include "EffectAreas.hpp"
#include "RainCloudTracker.hpp"

using namespace std;

namespace kanan {
    // Where the character keeps its skill manager.
    // 700.2 x64: CCharacter + 0xB8 (ISkillMgr*, old x86 +0x90; verified in Pleione: FindCharacter result +0xB8 is
    // passed to ISkillMgr::GetProgress/GetCurrentSkill).
    constexpr uintptr_t characterSkillMgr = 0xB8;
    // core::ESkillProgress: the skill has been used and is going (or finishing).
    constexpr int progressProcessing = 3;
    constexpr int progressCompleting = 4;
    // Or it failed, or was cancelled (a channel stopped before it ended: Fury of Light's storm never
    // comes).
    constexpr int progressFailing = 5;
    constexpr int progressCanceling = 6;
    // How long an area stays on its target at most once the skill is used, and how often its timing is
    // worked out again while the skill is loaded.
    constexpr uint32_t maxShowAfterUse = 5000;
    constexpr uint32_t refreshInterval = 250;
    // How many used areas are kept at once (the oldest goes first).
    constexpr size_t maxUsedAreas = 8;

    // Where a target skill's radius comes from: the game's splash radius for the skill (the radius
    // its hit check uses around the target: Fireball 800, Thunder 500 for up to 12, Shock's rank
    // radius), Ice Spear's explosion radius, or Hailstorm's own (its rank and charge; 800 is only how
    // far the game looks first).
    enum class Source {
        Splash,
        IceSpear,
        Hailstorm,
        // A mana forming crystal: its spell's splash (or Ice Spear's explosion) at the crystal's level.
        Crystal,
        // The skill's own radius function (radiusExport: a Skill.dll export giving a whole number).
        Function,
    };

    // A skill (by its Skill.dll class) whose hit takes in everything near its target, what to call
    // the area, how long it stays after the skill has finished (the blast can come a little after:
    // Fireball's flight), and whether it stays where the target was when it was used. Fireball flies
    // to a spot fixed when it's thrown and blows up wherever it is when the hit comes (Pleione's
    // fireball effect: a fixed arc from you to that spot), so it doesn't follow the target.
    // When the hits come after it's used: right away, when Ice Spear's freeze has counted down (its
    // spear is left as a prop with that countdown, and blows up around the prop).
    // Or when Fireball's flight ends (its zone is set up with a fixed 4000 ms flight when it's thrown,
    // the same as the client's fireball arc), when Crash Shot's splinters fly (its zone, a second after the arrow
    // hits), when Spear of Light's blast goes off (its process delay, counted in 250 ms ticks), or
    // when Rage of Wings' wings get there (the distance at its attack speed, at least 200 ms).
    enum class Timing {
        Now,
        Freeze,
        Hit,
        Splinters,
        SpearBlast,
        WingsBlast,
        // Shock's static field: it stays on the target (moving with them) for its duration, or until
        // they die; enemies who come within its radius of them are charged and take the discharges.
        Field,
        // Fury of Light's storm: once the channel ends, strikes come around you (wherever you are) every
        // attack interval, for its attack count, plus its attack time.
        Storm,
    };

    // The area's shape: a circle, or a line from you to the target ending in a blast circle just in
    // front of it (Spear of Light, Rage of Wings: the blast's prop is put one radius in front of the
    // target point, toward you).
    enum class Shape {
        Circle,
        Line,
        // Around you (Fury of Light's storm): Skill Range shows it while loaded, so it's only drawn
        // once used.
        AroundYou,
    };

    struct TargetSkill {
        const char* className;
        Source source;
        const char* kind;
        uint32_t linger;
        bool staysWhereUsed;
        Timing timing;
        Shape shape;
        const char* radiusExport;
    };

    constexpr TargetSkill targetSkills[] = {
        { "CSkillFireball", Source::Splash, "Fireball's blast", 300, true, Timing::Hit, Shape::Circle, nullptr },
        { "CSkillMagicStoneFireball", Source::Splash, "Fireball's blast", 300, true, Timing::Hit, Shape::Circle, nullptr },
        // Thunder's splash tags who it hits as it lands: nothing more to show after that.
        { "CSkillThunder", Source::Splash, "Thunder's strikes", 300, false, Timing::Now, Shape::Circle, nullptr },
        { "CSkillMagicStoneThunder", Source::Splash, "Thunder's strikes", 300, false, Timing::Now, Shape::Circle, nullptr },
        { "CSkillBlizzardStrike", Source::Hailstorm, "Hailstorm's area", 1000, false, Timing::Now, Shape::Circle, nullptr },
        { "CSkillIceSpear", Source::IceSpear, "Ice Spear's explosion", 300, true, Timing::Freeze, Shape::Circle, nullptr },
        { "CSkillMagicStoneIceSpear", Source::IceSpear, "Ice Spear's explosion", 300, true, Timing::Freeze, Shape::Circle,
            nullptr },
        { "CSkillDischarge", Source::Splash, "Shock's static field", 300, false, Timing::Field, Shape::Circle, nullptr },
        // Whether it stays, and when it hits, depend on its spell.
        { "CSkillUseItemManaForming", Source::Crystal, "crystal spell's blast", 1500, false, Timing::Now, Shape::Circle,
            nullptr },
        // Splinters fly from the arrow's target to enemies around it (wherever it is then).
        { "CSkillSplinterShot", Source::Function, "Crash Shot's splinters", 300, false, Timing::Splinters, Shape::Circle,
            "?get_splash_radius@CSkillSplinterShot@core@@AEBAKAEBUSSkillContext@2@@Z" },
        { "CSkillDemigodSpearOfGod", Source::Function, "Spear of Light's blast", 300, true, Timing::SpearBlast, Shape::Line,
            "?_GetExplosionRadius@CSkillDemigodSpearOfGod@core@@AEBAKAEAUSSkillContext@2@@Z" },
        { "CSkillDemigodSpearOfGodDisposable", Source::Function, "Spear of Light's blast", 300, true, Timing::SpearBlast,
            Shape::Line, "?_GetExplosionRadius@CSkillDemigodSpearOfGodDisposable@core@@AEBAKAEAUSSkillContext@2@@Z" },
        { "CSkillDemigodRavenAttack", Source::Function, "Rage of Wings' blast", 300, true, Timing::WingsBlast, Shape::Line,
            "?_GetExplosionRadius@CSkillDemigodRavenAttack@core@@AEBAKAEAUSSkillContext@2@@Z" },
        { "CSkillDarkStorm", Source::Function, "Fury of Light's storm", 300, false, Timing::Storm, Shape::AroundYou,
            "?GetTotalAttackRange@CSkillDarkStorm@core@@AEBAKAEAUSSkillContext@2@@Z" },
        { "CSkillDarkStormDisposable", Source::Function, "Fury of Light's storm", 300, false, Timing::Storm,
            Shape::AroundYou, "?GetTotalAttackRange@CSkillDarkStormDisposable@core@@AEBAKAEAUSSkillContext@2@@Z" },
    };
    constexpr int targetSkillCount = (int)(sizeof(targetSkills) / sizeof(targetSkills[0]));
    constexpr uint16_t fireballSkill = 30202;
    constexpr uint16_t iceSpearSkill = 30302;
    // Fireball's flight (CSkillFireball::OnProcessing: its zone and the client's arc), Crash Shot's
    // splinters (its zone's tick), Spear of Light's blast countdown tick, and Rage of Wings' shortest
    // blast delay and attack speed when its own can't be had.
    constexpr uint32_t fireballFlight = 4000;
    // Ice Spear's freeze is counted from when its spear lands, about a second after it's seen used.
    constexpr uint32_t iceSpearLanding = 1000;
    // How much longer than its strikes Fury of Light's storm prop lasts.
    constexpr uint32_t stormExtra = 1000;
    constexpr uint32_t splinterDelay = 1000;
    constexpr uint32_t spearTick = 250;
    constexpr uint32_t wingsMinDelay = 200;
    constexpr float wingsDefaultSpeed = 100.0f;
    // Spear of Light's line: how wide each side, and how far into the blast circle it goes.
    constexpr float spearHalfWidth = 150.0f;
    constexpr float spearLineOverlap = 50.0f;
    // How much longer than its timing an area stays once used, for the hit to arrive.
    constexpr uint32_t hitMargin = 300;
    // Ice Spear's attack width in core::SSkillLevelDesc: CSkillIceSpear::GetAttackWidth returned this
    // field (603.4's Skill.dll), and the *_GetAttackWidth functions of the other skills still read
    // the same field in 605.0. That export is gone, so the width comes from here instead.
    constexpr uintptr_t iceSpearWidthOffset = 0x130; // 700.2 (old 0xEC + 0x44: two _GetAttackWidth bodies read 0xE0->0x124, 0xE8->0x12c)

    using ProgressFn = int(__thiscall*)(void* skillMgr, uint16_t skill);

    static ProgressFn g_progress{ nullptr };
    // Skill.dll functions (called for your character): Ice Spear's explosion radius (a float) and
    // Hailstorm's splash radius (a whole number).
    static uintptr_t g_iceSpearExplosion{ 0 };
    static uintptr_t g_hailstormSplash{ 0 };
    // Ice Spear's freeze time: its spear blows up once it has counted down (a whole number, ms). And
    // how wide each side of its path it freezes as it flies (a float; CSkillIceSpear::FindFirstDefender
    // freezes enemies between you and the target within it).
    static uintptr_t g_iceSpearFreeze{ 0 };
    static uintptr_t g_iceSpearWidth{ 0 };
    // Spear of Light's process delay (a whole number, ms), and Rage of Wings' attack speed and line
    // width (floats).
    static uintptr_t g_spearDelay{ 0 };
    // Shock's field duration, and Fury of Light's storm: its attack interval, count and time (whole
    // numbers; ms but the count).
    static uintptr_t g_shockDuration{ 0 };
    static uintptr_t g_stormInterval{ 0 };
    static uintptr_t g_stormCount{ 0 };
    static uintptr_t g_stormTime{ 0 };
    static uintptr_t g_wingsSpeed{ 0 };
    static uintptr_t g_wingsWidth{ 0 };
    static uintptr_t g_rainCloudRange{ 0 };
    // Each entry's radius function (Source::Function), found by its radiusExport.
    static uintptr_t g_radiusFunctions[targetSkillCount]{};

    // Each skill's entry in targetSkills (-1 for none), looked up once.
    static unordered_map<uint16_t, int> g_targetSkillOf{};

    static void* skillMgrOf(void* character) {
        __try {
            return *(void**)((uintptr_t)character + characterSkillMgr);
        }
        __except (EXCEPTION_EXECUTE_HANDLER) {
            return nullptr;
        }
    }

    static int targetSkillOf(void* me, uint16_t skill) {
        auto found = g_targetSkillOf.find(skill);

        if (found != g_targetSkillOf.end()) {
            return found->second;
        }

        char name[96]{};
        auto index = -1;

        if (SkillRange::skillClass(me, skill, name, sizeof(name))) {
            for (int i = 0; i < targetSkillCount; ++i) {
                if (strcmp(name, targetSkills[i].className) == 0) {
                    index = i;
                    break;
                }
            }

            // Only remembered once the class is known (it can't be while the skill data loads).
            g_targetSkillOf[skill] = index;
        }

        return index;
    }

    EffectAreas::EffectAreas()
        : m_isEnabled{ false },
        m_keepAfterCast{ true },
        m_showRainClouds{ true },
        m_showOtherRainClouds{ true },
        m_targetRing{ 1.0f, 0.35f, 0.75f, 0.9f, 0.2f, 12.0f },
        m_rainCloudRing{ 0.25f, 0.72f, 1.0f, 0.9f, 0.14f, 14.0f },
        m_aim{},
        m_used{},
        m_radiusTick{ 0 },
        m_seenUse{ 0 },
        m_isClicked{ false },
        m_isUsed{ false },
        m_timing{ 0 },
        m_staysWhereUsed{ false },
        m_delay{ 0 },
        m_speed{ 0.0f },
        m_isHooked{ false },
        m_isSettled{ false },
        m_waitLogged{ false }
    {
        // Standard.dll and Skill.dll are loaded by the game some time after Kanan starts, so the
        // exports may not be there yet: onFrame looks again until they are.
        resolve();
    }

    bool EffectAreas::resolve() {
        if (m_isSettled) {
            return m_isHooked;
        }

        auto standard = GetModuleHandleA("Standard.dll");
        auto skillDll = GetModuleHandleA("Skill.dll");

        if (standard == nullptr || skillDll == nullptr) {
            if (!m_waitLogged) {
                m_waitLogged = true;
                log("[EffectAreas] Standard.dll / Skill.dll aren't loaded yet; waiting for them to set up");
            }

            return false;
        }

        // Both are loaded: from here on a miss is the game's code having moved.
        m_isSettled = true;

        g_progress = (ProgressFn)GetProcAddress(standard, "?GetProgress@ISkillMgr@core@@QEBA?AW4ESkillProgress@2@G@Z");

        g_iceSpearExplosion = (uintptr_t)GetProcAddress(skillDll,
            "?GetExplosionRadius@CSkillIceSpear@core@@AEBAMAEAUSSkillContext@2@@Z");
        g_shockDuration = (uintptr_t)GetProcAddress(skillDll, "?_GetDuration@CSkillDischarge@core@@AEBAKAEAUSSkillContext@2@@Z");
        g_stormInterval = (uintptr_t)GetProcAddress(skillDll,
            "?GetAttackInterval@CSkillDarkStorm@core@@AEBAKAEAUSSkillContext@2@@Z");
        g_stormCount = (uintptr_t)GetProcAddress(skillDll, "?GetAttackCount@CSkillDarkStorm@core@@AEBAKAEAUSSkillContext@2@@Z");
        g_stormTime = (uintptr_t)GetProcAddress(skillDll, "?GetAttackTime@CSkillDarkStorm@core@@AEBAKAEAUSSkillContext@2@@Z");
        g_spearDelay = (uintptr_t)GetProcAddress(skillDll,
            "?_GetProcessDelay@CSkillDemigodSpearOfGod@core@@AEBAKAEAUSSkillContext@2@@Z");
        g_wingsSpeed = (uintptr_t)GetProcAddress(skillDll,
            "?_GetAttackSpeed@CSkillDemigodRavenAttack@core@@AEBAMAEAUSSkillContext@2@@Z");
        g_wingsWidth = (uintptr_t)GetProcAddress(skillDll,
            "?_GetDamageOfTimeWidth@CSkillDemigodRavenAttack@core@@AEBAMAEAUSSkillContext@2@@Z");

        for (int i = 0; i < targetSkillCount; ++i) {
            if (targetSkills[i].radiusExport != nullptr) {
                g_radiusFunctions[i] = (uintptr_t)GetProcAddress(skillDll, targetSkills[i].radiusExport);
            }
        }

        g_iceSpearFreeze = (uintptr_t)GetProcAddress(skillDll,
            "?GetFreezeDuration@CSkillIceSpear@core@@AEBAKAEAUSSkillContext@2@@Z");
        // 700.2 has no GetAttackWidth for CSkillIceSpear at all: it is not an export, not a vtable
        // slot (CSkillIceSpear vtable 0x180173668 has 122 slots; the only CSkillIceSpear methods
        // outside it are GetExplosionRadius 18009B8E0 and GetFreezeDuration 18009B910) and the
        // 606.1 x86 Skill.dll (functions.tsv) had already lost the method in 604.0, so there is
        // nothing to resolve by pattern and no VA to guess. What the old method returned is still
        // in the rank's skill data: the only surviving 700.2 attack-width readers are
        // CSkillClaimhsolasDashAttack::_GetAttackWidth (180052020, reads SSkillLevelDesc+0x124)
        // and CPythonstoneHeadAttack::_GetAttackWidth (18005CB00, reads SSkillLevelDesc+0x12C =
        // +300), plus CSkillDragonDashAttack::_GetAttackWidth (180069000, reads the race XML).
        // Those are the 606.1 offsets (+0xE0 at 10042D10 / +0xE8 at 1004BEC0) shifted by +0x44 —
        // the same shift that puts Ice Spear's width at iceSpearWidthOffset (0x130, old 0xEC). So
        // the iceSpearWidthOffset fallback below is the intended path on 700.2.
        g_iceSpearWidth = 0;
        g_hailstormSplash = (uintptr_t)GetProcAddress(skillDll,
            "?_GetSplashRadius@CSkillBlizzardStrike@core@@AEBAKAEAUSSkillContext@2@@Z");
        g_rainCloudRange = (uintptr_t)GetProcAddress(skillDll,
            "?_GetRange@CSkillCloudMaking@core@@AEBAKAEAUSSkillContext@2@@Z");

        if (g_progress == nullptr) {
            log("[EffectAreas] Missing the skill progress function");
            return false;
        }

        // Optional: what's missing here only loses that skill's radius or timing; the log says which.
        const struct {
            uintptr_t value;
            const char* name;
        } optional[] = {
            { g_iceSpearExplosion, "GetExplosionRadius@CSkillIceSpear" },
            { g_hailstormSplash, "_GetSplashRadius@CSkillBlizzardStrike" },
            { g_iceSpearFreeze, "GetFreezeDuration@CSkillIceSpear" },
            { g_iceSpearWidth, "GetAttackWidth@CSkillIceSpear" },
            { g_spearDelay, "_GetProcessDelay@CSkillDemigodSpearOfGod" },
            { g_shockDuration, "_GetDuration@CSkillDischarge" },
            { g_stormInterval, "GetAttackInterval@CSkillDarkStorm" },
            { g_stormCount, "GetAttackCount@CSkillDarkStorm" },
            { g_stormTime, "GetAttackTime@CSkillDarkStorm" },
            { g_wingsSpeed, "_GetAttackSpeed@CSkillDemigodRavenAttack" },
            { g_wingsWidth, "_GetDamageOfTimeWidth@CSkillDemigodRavenAttack" },
            { g_rainCloudRange, "_GetRange@CSkillCloudMaking" },
        };

        for (auto& entry : optional) {
            if (entry.value == 0) {
                log("[EffectAreas] Optional export not found: %s", entry.name);
            }
        }

        if (g_iceSpearWidth == 0) {
            log("[EffectAreas] Ice Spear's path width comes from its rank's skill data instead");
        }

        for (int i = 0; i < targetSkillCount; ++i) {
            if (targetSkills[i].radiusExport != nullptr && g_radiusFunctions[i] == 0) {
                log("[EffectAreas] Optional export not found: %s", targetSkills[i].radiusExport);
            }
        }

        m_isHooked = ground::addDrawer(this);

        log("[EffectAreas] %s (Ice Spear %d, Hailstorm %d)", m_isHooked ? "Ready" : "Failed to hook the ground drawing",
            g_iceSpearExplosion != 0, g_hailstormSplash != 0);

        return m_isHooked;
    }

    EffectAreas::~EffectAreas() {
        if (m_isHooked) {
            ground::removeDrawer(this);
        }
    }

    void EffectAreas::releaseAll() {
        m_aim = Area{};
        std::vector<Area>{}.swap(m_used);
        m_rainDiscs.clear();
        m_rainPreviewDisc = ground::Disc{};
    }

    void EffectAreas::onFrame() {
        ground::onFrame();

        if (!m_isSettled) {
            resolve();
        }

        // Turned off: the areas' points are given back.
        if (!m_isEnabled && (m_aim.skill != 0 || m_used.capacity() != 0 || m_aim.disc.rim.capacity() != 0 ||
            !m_rainDiscs.empty() || m_rainPreviewDisc.rim.capacity() != 0)) {
            releaseAll();
        }
    }

    bool EffectAreas::wantsToDraw() {
        return m_isEnabled;
    }

    void EffectAreas::drawGround(ground::Painter& painter) {
        auto me = ground::localCharacter();

        if (me == nullptr) {
            return;
        }

        auto now = GetTickCount();
        auto loaded = SkillRange::loadedSkill(me);
        // Only drawn while its key is held, if asked: casts are still followed, so one that's under way
        // shows the moment it is.
        auto isShown = m_holdKey.allows();

        aim(me, loaded, now);

        // Used ones: each until its hits have come (while its skill still shows as going, a little
        // after that).
        for (auto it = m_used.begin(); it != m_used.end();) {
            auto progress = progressOf(me, it->skill);
            auto isGoing = !it->isOver && (progress == progressProcessing || progress == progressCompleting) &&
                it->skill == loaded;

            if (isGoing) {
                it->goingTick = now;
                it->wasGoing = true;
            }
            else if (it->wasGoing) {
                // Done going: the skill going again later is another use (Hailstorm's next shot).
                it->isOver = true;
            }

            // Cancelled or failed while it was still going: its hits never come.
            if (!it->isOver && it->skill == loaded && (progress == progressFailing || progress == progressCanceling)) {
                it = m_used.erase(it);
                continue;
            }

            auto isDone = !isGoing && now - it->goingTick > it->linger && now - it->usedTick >= it->showFor;

            // Shock's field ends with its target.
            if (it->endsWithTarget && it->target != 0) {
                auto character = it->target == ground::localId() ? me : ground::findCharacter(it->target);

                isDone = isDone || character == nullptr || ground::isDead(character);
            }

            // (At most a while after it stopped going: a channel can last a while.)
            if (isDone || now - it->goingTick > maxShowAfterUse + it->showFor + it->linger) {
                it = m_used.erase(it);
                continue;
            }

            // (Skill Range already shows Fury of Light's area while it's channelled.)
            if (isShown && !(it->aroundYou && isGoing)) {
                draw(painter, me, *it, true);
            }

            ++it;
        }

        if (m_used.empty() && m_used.capacity() > maxUsedAreas) {
            std::vector<Area>{}.swap(m_used);
        }

        // (Skill Range already shows an area around you while it's loaded.)
        if (isShown && m_aim.skill != 0 && !m_isUsed && !m_aim.aroundYou) {
            draw(painter, me, m_aim, false);
        }

        if (isShown && m_showRainClouds) {
            drawRainClouds(painter, me, loaded);
        }
    }

    void EffectAreas::drawRainClouds(ground::Painter& painter, void* me, uint16_t loaded) {
        float myX = 0.0f;
        float myY = 0.0f;
        float myZ = 0.0f;
        const bool hasMePos = ground::feetPosition(me, myX, myY, myZ);

        // 1. Cast preview ring around your feet while preparing/waiting/processing Rain Casting.
        if (loaded == RainCloudTracker::rainCastingSkillId && g_rainCloudRange != 0 && hasMePos) {
            int prog = progressOf(me, RainCloudTracker::rainCastingSkillId);
            if (prog >= 1 && prog <= progressCompleting) {
                float previewRadius = SkillRange::callSkillFunction(me, RainCloudTracker::rainCastingSkillId, g_rainCloudRange, false);
                if (previewRadius > 0.0f) {
                    m_rainCloudRing.drawAt(painter, m_rainPreviewDisc, myX, myY, myZ, previewRadius);
                }
            }
        }

        // 2. Active Rain Casting clouds tracked from server props/effects (yours and optionally others').
        auto* tracker = RainCloudTracker::instance();
        if (tracker == nullptr) {
            return;
        }

        if (hasMePos) {
            tracker->syncWithWorld(me, ground::localId(), 0, myX, myY, myZ, -1, false, {});
        }

        auto clouds = tracker->getActiveClouds();
        if (clouds.empty()) {
            if (!m_rainDiscs.empty()) {
                m_rainDiscs.clear();
            }
            return;
        }

        const uint64_t myId = ground::localId();
        for (auto it = m_rainDiscs.begin(); it != m_rainDiscs.end();) {
            bool stillActive = false;
            for (const auto& c : clouds) {
                if (c.propId == it->first) {
                    stillActive = true;
                    break;
                }
            }
            if (!stillActive) {
                it = m_rainDiscs.erase(it);
            }
            else {
                ++it;
            }
        }

        for (const auto& c : clouds) {
            if (!m_showOtherRainClouds && !c.isLocalCaster && (myId == 0 || c.casterId != myId)) {
                continue;
            }
            float y = ground::heightAt(c.x, c.z, hasMePos ? myY : c.y);
            m_rainCloudRing.drawAt(painter, m_rainDiscs[c.propId], c.x, y, c.z, c.radius);
        }
    }

    float EffectAreas::targetArea(void* me, uint16_t skill, const char*& kind) {
        auto index = targetSkillOf(me, skill);

        if (index < 0) {
            return 0.0f;
        }

        auto& entry = targetSkills[index];

        kind = entry.kind;

        switch (entry.source) {
        case Source::IceSpear:
            return SkillRange::callSkillFunction(me, skill, g_iceSpearExplosion, true);
        case Source::Hailstorm:
            return SkillRange::callSkillFunction(me, skill, g_hailstormSplash, false);
        case Source::Function:
            return SkillRange::callSkillFunction(me, skill, g_radiusFunctions[index], false);
        case Source::Crystal:
            // Its spell at the crystal's level (the crystal's own splash radius looks the spell up
            // where the client doesn't keep it, so it's 0 here).
            switch (SkillRange::crystalSpell(me, skill)) {
            case 30102:
                kind = "crystal Thunder's strikes";
                return SkillRange::crystalSpellValue(me, skill, 0, false);
            case 30202:
                kind = "crystal Fireball's blast";
                return SkillRange::crystalSpellValue(me, skill, 0, false);
            case 30302:
                kind = "crystal Ice Spear's explosion";
                return SkillRange::crystalSpellValue(me, skill, g_iceSpearExplosion, true);
            default:
                return 0.0f;
            }
        default:
            return SkillRange::splashRadius(me, skill);
        }
    }

    void EffectAreas::planTiming(void* me) {
        auto index = targetSkillOf(me, m_aim.skill);

        if (index < 0) {
            return;
        }

        // Fireball blows up where the target was when it was thrown; Ice Spear where the spear stuck,
        // once its freeze has run out. A
        // crystal's are its spell's.
        auto isCrystal = targetSkills[index].source == Source::Crystal;
        auto spell = isCrystal ? SkillRange::crystalSpell(me, m_aim.skill) : (uint16_t)0;

        if (isCrystal && spell == 0) {
            return;
        }

        auto timing = spell == iceSpearSkill ? Timing::Freeze : (spell == fireballSkill ? Timing::Hit :
            targetSkills[index].timing);
        // A crystal's spell, called at the crystal's level; or the skill's own.
        auto spellValue = [&](uintptr_t function, bool isFloat) {
            return function == 0 ? 0.0f : (isCrystal ? SkillRange::crystalSpellValue(me, m_aim.skill, function, isFloat) :
                SkillRange::callSkillFunction(me, m_aim.skill, function, isFloat));
        };

        m_timing = (int)timing;
        m_staysWhereUsed = targetSkills[index].staysWhereUsed || spell == fireballSkill || spell == iceSpearSkill;
        m_delay = 0;
        m_speed = 0.0f;

        switch (timing) {
        case Timing::Freeze: {
            // Ice Spear: it also freezes everyone along its path from you to the target as it flies (a
            // crystal's too: it hands finding its targets to its spell). The spear sticks in the target.
            // Its own GetAttackWidth export is gone from 604.0 on; the rank's attack width (what it
            // returned) is still there. A crystal's spell is left without one, as before.
            auto width = g_iceSpearWidth != 0 ? spellValue(g_iceSpearWidth, true) :
                (isCrystal ? 0.0f : SkillRange::levelValueAt(me, m_aim.skill, iceSpearWidthOffset));

            m_delay = (uint32_t)spellValue(g_iceSpearFreeze, false);
            m_aim.isLine = width > 0.0f;
            m_aim.lineStops = false;
            m_aim.blastOnTarget = true;
            m_aim.lineAtCast = true;
            m_aim.lineHalf = width;
            break;
        }
        case Timing::SpearBlast: m_delay = (uint32_t)spellValue(g_spearDelay, false); break;
        case Timing::WingsBlast: m_speed = spellValue(g_wingsSpeed, true); break;
        case Timing::Field: m_delay = (uint32_t)spellValue(g_shockDuration, false); break;
        case Timing::Storm:
            // Its prop lasts this long once the channel ends (a second more than its strikes).
            m_delay = (uint32_t)spellValue(g_stormInterval, false) * (uint32_t)spellValue(g_stormCount, false) +
                (uint32_t)spellValue(g_stormTime, false) + stormExtra;
            break;
        default: break;
        }
    }

    int EffectAreas::progressOf(void* me, uint16_t skill) {
        __try {
            auto skillMgr = skillMgrOf(me);

            return skillMgr != nullptr ? g_progress(skillMgr, skill) : 0;
        }
        __except (EXCEPTION_EXECUTE_HANDLER) {
            return 0;
        }
    }

    void EffectAreas::aim(void* me, uint16_t loaded, uint32_t now) {
        // Clicked: the game's handler for using the loaded skill on a target (a character, or a spot on
        // the ground) says what it's used on as you click. You may walk there first, so the skill
        // counts as used once it's no longer loaded (above), or shows as going (some never do: a
        // crystal's Fireball goes straight from loaded to done).
        uint64_t usedOn{};
        auto useTick = ground::lastSkillUse(usedOn);

        if (m_aim.skill != 0 && !m_isUsed && useTick != 0 && useTick != m_seenUse) {
            float spotX{};
            float spotZ{};

            m_seenUse = useTick;
            m_isClicked = true;

            if (ground::spotOf(usedOn, spotX, spotZ)) {
                // On a spot on the ground: it's there.
                float x{};
                float y{};
                float z{};
                auto nearY = ground::feetPosition(me, x, y, z) ? y : m_aim.pos[1];

                m_aim.target = 0;
                m_aim.pos[0] = spotX;
                m_aim.pos[1] = ground::heightAt(spotX, spotZ, nearY);
                m_aim.pos[2] = spotZ;
                m_aim.hasPos = true;
            }
            else if (usedOn != 0 && (usedOn != ground::localId() || m_aim.allowsSelf) && !m_aim.aroundYou) {
                // On a character (it keeps where it was last seen until they're found).
                m_aim.target = usedOn;
            }
        }

        // Clicked on its target, and now no longer loaded: it was used.
        if (m_aim.skill != 0 && loaded != m_aim.skill && m_isClicked && !m_isUsed) {
            use(me, now);
        }

        // A different skill loaded (or none): a new area for it, if it has one.
        if (loaded != m_aim.skill) {
            const char* kind = "";
            auto radius = loaded != 0 ? targetArea(me, loaded, kind) : 0.0f;

            m_aim = Area{};
            m_isClicked = false;
            m_isUsed = false;

            if (radius <= 0.0f) {
                return;
            }

            auto index = targetSkillOf(me, loaded);
            auto timing = index >= 0 ? targetSkills[index].timing : Timing::Now;

            m_aim.skill = loaded;
            m_aim.radius = radius;
            m_aim.kind = kind;
            m_aim.linger = index >= 0 ? targetSkills[index].linger : 0;
            // Its shape: a circle, or a line to it ending in the blast (how wide each side).
            m_aim.isLine = index >= 0 && targetSkills[index].shape == Shape::Line;
            m_aim.aroundYou = index >= 0 && targetSkills[index].shape == Shape::AroundYou;
            m_aim.endsWithTarget = timing == Timing::Field;
            // Shock can be used on yourself (its field is then around you).
            m_aim.allowsSelf = timing == Timing::Field;
            m_aim.lineStops = timing == Timing::SpearBlast;
            m_aim.lineHalf = timing == Timing::WingsBlast ? SkillRange::callSkillFunction(me, loaded, g_wingsWidth, true) :
                spearHalfWidth;
            m_radiusTick = now;
            m_timing = (int)Timing::Now;
            m_staysWhereUsed = false;
            m_delay = 0;
            m_speed = 0.0f;
            planTiming(me);

            // Uses from before it was loaded aren't its own.
            uint64_t ignored{};

            m_seenUse = ground::lastSkillUse(ignored);
        }

        if (m_aim.skill == 0) {
            return;
        }

        auto progress = progressOf(me, m_aim.skill);
        auto isGoing = progress == progressProcessing || progress == progressCompleting;

        if (!m_isUsed && isGoing) {
            use(me, now);
            return;
        }

        // Used, and still loaded but no longer going: it can be used again (Hailstorm keeps its charges
        // for its duration, a shot each). Aimed again, from scratch.
        if (m_isUsed && !isGoing) {
            uint64_t ignored{};

            m_isUsed = false;
            m_isClicked = false;
            m_aim.target = 0;
            m_aim.hasPos = false;
            m_seenUse = ground::lastSkillUse(ignored);
        }

        if (m_isUsed) {
            return;
        }

        // Its size can change while it's loaded (Hailstorm's grows with each charge, and starts over
        // after each shot): worked out every frame, so it keeps up. Its timing a few times a second
        // (rank, a crystal's spell).
        {
            const char* kind = m_aim.kind;
            auto radius = targetArea(me, m_aim.skill, kind);
            auto index = targetSkillOf(me, m_aim.skill);
            // Hailstorm's is none until it's charged enough to splash (CSkillBlizzardStrike::
            // _GetSplashRadius: phase 3 and up); others keep their last size if it can't be had.
            auto canBeNone = index >= 0 && targetSkills[index].source == Source::Hailstorm;

            m_aim.radius = radius > 0.0f || canBeNone ? radius : m_aim.radius;
            m_aim.kind = kind;
        }

        if (now - m_radiusTick > refreshInterval) {
            m_radiusTick = now;
            planTiming(me);
        }

        // Around you: on you.
        if (m_aim.aroundYou) {
            m_aim.target = ground::localId();
            return;
        }

        // Aimed at (until it's clicked on something): the character under the mouse, else the one you're
        // aiming at or attacking.
        if (m_isClicked) {
            return;
        }

        auto target = ground::hoveredCharacter();

        if (!canAimAt(me, target)) {
            target = 0;
        }

        if (target == 0) {
            target = ground::targetOf(me);
        }

        if (!canAimAt(me, target)) {
            target = 0;
        }

        // A different character (or none): its position is had again (none: nothing shown).
        if (target != m_aim.target || target == 0) {
            m_aim.hasPos = false;
            m_aim.target = target;
        }
    }

    bool EffectAreas::canAimAt(void* me, uint64_t target) const {
        if (target == 0) {
            return false;
        }

        // Shock can be used on anyone (you, your pet...); the rest only on those you can attack (as the
        // game decides: not your pet, NPCs, chickens... unless Basic Ghost Lock is on).
        if (m_aim.allowsSelf) {
            return true;
        }

        return target != ground::localId() && ground::canAttack(me, target);
    }

    void EffectAreas::use(void* me, uint32_t now) {
        // Used without a click seen (a hotkey...): on the one you're aiming at, else the one shown.
        if (!m_isClicked && !m_aim.aroundYou) {
            auto aimed = ground::targetOf(me);

            if (aimed != 0 && canAimAt(me, aimed)) {
                m_aim.target = aimed;
            }
        }

        // Where the target is now (it stays there, if it stays put).
        if (m_aim.target != 0) {
            auto character = m_aim.target == ground::localId() ? me : ground::findCharacter(m_aim.target);
            float x{};
            float y{};
            float z{};

            if (character != nullptr && !ground::isDead(character) && ground::feetPosition(character, x, y, z)) {
                m_aim.pos[0] = x;
                m_aim.pos[1] = y;
                m_aim.pos[2] = z;
                m_aim.hasPos = true;
            }
        }

        // Its timing, as worked out while it was loaded (a crystal forgets its spell once used).
        auto timing = (Timing)m_timing;
        auto showFor = 0u;

        if (timing == Timing::Freeze) {
            showFor = m_delay > 0 ? m_delay + iceSpearLanding + hitMargin : 0;
        }
        else if (timing == Timing::Hit) {
            // Fireball: until its flight ends.
            showFor = fireballFlight + hitMargin;
        }
        else if (timing == Timing::Splinters) {
            showFor = splinterDelay + hitMargin;
        }
        else if (timing == Timing::SpearBlast) {
            // Counted down in 250 ms ticks.
            showFor = (m_delay + spearTick - 1) / spearTick * spearTick + hitMargin;
        }
        else if (timing == Timing::Field) {
            showFor = m_delay + hitMargin;
        }
        else if (timing == Timing::WingsBlast) {
            // As far as the target is, at its attack speed.
            float x{};
            float y{};
            float z{};
            auto distance = ground::feetPosition(me, x, y, z) && m_aim.hasPos ?
                sqrtf((m_aim.pos[0] - x) * (m_aim.pos[0] - x) + (m_aim.pos[2] - z) * (m_aim.pos[2] - z)) : 0.0f;
            auto delay = (uint32_t)(distance / (m_speed > 0.0f ? m_speed : wingsDefaultSpeed) * 1000.0f);

            showFor = max(delay, wingsMinDelay) + hitMargin;
        }

        m_isUsed = true;

        // Only the area while aiming, if asked.
        if (!m_aim.hasPos || !m_keepAfterCast) {
            return;
        }

        // A copy that lives on its own until its hits have come; on a spot, it stays there.
        Area used = m_aim;
        float x{};
        float y{};
        float z{};

        used.staysPut = m_staysWhereUsed || used.target == 0;
        used.usedTick = now;
        used.goingTick = now;
        used.showFor = showFor;

        // Fury of Light's storm comes once its channel (while it shows as going) ends.
        if (timing == Timing::Storm) {
            used.linger = m_delay + hitMargin;
        }

        // A line starts where you were when it was used.
        if (ground::feetPosition(me, x, y, z)) {
            used.from[0] = x;
            used.from[1] = y;
            used.from[2] = z;
            used.hasFrom = true;
        }

        // Ice Spear's path froze who was on it as it was cast: only its explosion is still to come.
        if (used.lineAtCast) {
            used.isLine = false;
            used.line = ground::Quads{};
        }

        if (m_used.size() >= maxUsedAreas) {
            m_used.erase(m_used.begin());
        }

        m_used.push_back(std::move(used));
        m_aim.disc = ground::Disc{};
        m_aim.line = ground::Quads{};
    }

    void EffectAreas::draw(ground::Painter& painter, void* me, Area& area, bool isUsed) {
        // On its target while it's there (it follows them), else where it was last seen; once used, one
        // that stays put stays where it was.
        if (area.target != 0 && !(isUsed && area.staysPut && area.hasPos)) {
            auto character = area.target == ground::localId() ? me : ground::findCharacter(area.target);
            float x{};
            float y{};
            float z{};

            if (character != nullptr && !ground::isDead(character) && ground::feetPosition(character, x, y, z)) {
                area.pos[0] = x;
                area.pos[1] = y;
                area.pos[2] = z;
                area.hasPos = true;
            }
        }

        if (!area.hasPos || area.radius <= 0.0f) {
            return;
        }

        if (!area.isLine) {
            m_targetRing.drawAt(painter, area.disc, area.pos[0], area.pos[1], area.pos[2], area.radius);
            return;
        }

        // A line from you (where you were, once used) to the blast, which is one radius in front of the
        // target point, toward you (Ice Spear's is on the target).
        float fromX = area.from[0];
        float fromY = area.from[1];
        float fromZ = area.from[2];

        if (!(isUsed && area.hasFrom) && !ground::feetPosition(me, fromX, fromY, fromZ)) {
            return;
        }

        auto dx = area.pos[0] - fromX;
        auto dz = area.pos[2] - fromZ;
        auto distance = sqrtf(dx * dx + dz * dz);

        if (distance < 1.0f) {
            m_targetRing.drawAt(painter, area.disc, area.pos[0], area.pos[1], area.pos[2], area.radius);
            return;
        }

        auto ux = dx / distance;
        auto uz = dz / distance;
        auto back = area.blastOnTarget ? 0.0f : min(area.radius, distance);
        auto blastX = area.pos[0] - ux * back;
        auto blastZ = area.pos[2] - uz * back;
        // Spear of Light's line stops a little inside the blast; Rage of Wings' and Ice Spear's run to the
        // target.
        auto length = area.lineStops ? max(distance - (area.radius - spearLineOverlap), 0.0f) : distance;

        if (area.lineHalf > 0.0f && length > 0.0f) {
            auto endX = fromX + ux * length;
            auto endZ = fromZ + uz * length;

            if (area.line.corners.empty() || fabsf(area.line.x - fromX) > 2.0f || fabsf(area.line.z - fromZ) > 2.0f ||
                area.line.thickness != area.lineHalf * 2.0f || fabsf(area.lineEnd[0] - endX) > 2.0f ||
                fabsf(area.lineEnd[1] - endZ) > 2.0f) {
                ground::buildStrip(area.line, fromX, fromY, fromZ, endX, endZ, area.lineHalf);
                area.lineEnd[0] = endX;
                area.lineEnd[1] = endZ;
            }

            m_targetRing.drawPieces(painter, area.line);
        }

        m_targetRing.drawAt(painter, area.disc, blastX, ground::heightAt(blastX, blastZ, area.pos[1]), blastZ, area.radius);
    }

    void EffectAreas::onUI() {
        if (!m_isHooked) {
            return;
        }

        if (ImGui::TreeNode("Effect Areas")) {
            // All text here wraps at the window's edge (the grey notes too).
            ImGui::PushTextWrapPos(0.0f);
            ImGui::TextWrapped("Shows the area your skills hit.");
            ImGui::TextDisabled("Work in progress: some timings are still being checked.");
            ImGui::Spacing();
            ImGui::Checkbox("Enabled##EffectAreas", &m_isEnabled);
            m_holdKey.onUI("EffectAreas");
            ImGui::Checkbox("Keep showing the area until the skill fully processes##EffectAreas", &m_keepAfterCast);
            ImGui::TextDisabled("Off: the area only shows while you're aiming.");

            ImGui::TextDisabled("Fireball, Thunder, Hailstorm, Ice Spear, Shock, Crash Shot, Spear of Light, Rage of"
                " Wings, Fury of Light and Rain Casting, including magic stones and crystals.");
            m_targetRing.onUI("EffectAreasTarget");

            ImGui::Spacing();
            ImGui::Checkbox("Show Rain Casting clouds##EffectAreasRain", &m_showRainClouds);
            if (m_showRainClouds) {
                ImGui::Checkbox("Include other players' Rain Casting clouds##EffectAreasRainOthers", &m_showOtherRainClouds);
                if (ImGui::TreeNode("Rain Casting ring style##EffectAreasRainStyle")) {
                    m_rainCloudRing.onUI("EffectAreasRainRing");
                    ImGui::TreePop();
                }
            }

            if (m_aim.skill != 0 && m_aim.radius > 0.0f) {
                ImGui::TextDisabled("Showing %.0f (%s).", m_aim.radius, m_aim.kind);
            }

            ImGui::PopTextWrapPos();
            ImGui::TreePop();
        }
    }

    void EffectAreas::onConfigLoad(const Config& cfg) {
        m_isEnabled = cfg.get<bool>("EffectAreas.Enabled").value_or(false);
        m_keepAfterCast = cfg.get<bool>("EffectAreas.KeepAfterCast").value_or(true);
        m_showRainClouds = cfg.get<bool>("EffectAreas.ShowRainClouds").value_or(true);
        m_showOtherRainClouds = cfg.get<bool>("EffectAreas.ShowOtherRainClouds").value_or(true);
        m_holdKey.load(cfg, "EffectAreas.");
        m_targetRing.load(cfg, "EffectAreas.Target.");
        m_rainCloudRing.load(cfg, "EffectAreas.RainCloud.");
    }

    void EffectAreas::onConfigSave(Config& cfg) {
        cfg.set<bool>("EffectAreas.Enabled", m_isEnabled);
        cfg.set<bool>("EffectAreas.KeepAfterCast", m_keepAfterCast);
        cfg.set<bool>("EffectAreas.ShowRainClouds", m_showRainClouds);
        cfg.set<bool>("EffectAreas.ShowOtherRainClouds", m_showOtherRainClouds);
        m_holdKey.save(cfg, "EffectAreas.");
        m_targetRing.save(cfg, "EffectAreas.Target.");
        m_rainCloudRing.save(cfg, "EffectAreas.RainCloud.");
    }
}

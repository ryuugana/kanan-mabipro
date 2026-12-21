#pragma once

#include <chrono>
#include <cstdint>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#include "MessageMod.hpp"

namespace kanan {
    // Tracks active Rain Casting (core::CSkillCloudMaking, skill 35010) clouds across
    // the world by listening to PropAppears (0x52D0), EntitiesAppear (0x5334),
    // PropDisappears (0x52D1), EntitiesDisappear (0x5335), and Effect (0x9090/0x9091
    // sub-types 0xA2 cast and 0xA3 active cloud).
    //
    // Shared by EffectAreas (ground radius rings) and BuffIndicators (Condition 74
    // remaining duration / benefit breakdown and separate caster cloud timer).
    class RainCloudTracker : public MessageMod {
    public:
        using Clock = std::chrono::steady_clock;

        static constexpr uint16_t rainCastingSkillId = 35010;
        static constexpr uint32_t rainCloudConditionId = 74;
        static constexpr uint32_t rainCloudPropClassId = 280;

        enum class WeatherTier {
            Cloudy = 0,       // Novice (no rain bonus)
            Rain = 1,         // Ranks F-2 (Rain)
            Thunderstorm = 2, // Rank 1 (Thunderstorm + lightning)
        };

        struct ActiveCloud {
            uint64_t propId{ 0 };
            uint64_t casterId{ 0 };
            int32_t region{ 0 };
            float x{ 0.0f };
            float y{ 0.0f };
            float z{ 0.0f };
            bool hasPos{ false };
            float radius{ 0.0f };
            std::string effect;
            uint32_t durationMs{ 0 };
            Clock::time_point createdAt{};
            Clock::time_point expiresAt{};
            bool isLocalCaster{ false };
        };

        struct LocalCasterCloud {
            bool active{ false };
            uint64_t propId{ 0 };
            int32_t region{ 0 };
            float x{ 0.0f };
            float y{ 0.0f };
            float z{ 0.0f };
            bool hasPos{ false };
            float radius{ 0.0f };
            std::string effect;
            uint32_t durationMs{ 0 };
            Clock::time_point createdAt{};
            Clock::time_point expiresAt{};
            int knownSkillLevel{ -1 };
        };

        struct RainCloudBenefits {
            WeatherTier tier{ WeatherTier::Rain };
            int knownSkillLevel{ -1 }; // 0..15 if exact, -1 if unknown
            int wcBonusMinPct{ 0 };
            int wcBonusMaxPct{ 0 };
            float rainMinPct{ 0.0f };
            float rainMaxPct{ 0.0f };
            int synthBonusPct{ 0 };
            bool hasThunderBonus{ false };
        };

        RainCloudTracker();
        virtual ~RainCloudTracker();

        void onRecv(MabiMessage mabiMessage) override;

        // Access singleton instance registered in Mods.
        static RainCloudTracker* instance();

        // Main-thread synchronization: resolves any pending prop positions via Standard.dll
        // stdapi_FindProp, handles region changes, prunes expired/gone clouds, and correlates
        // Condition 74's caster metadata.
        void syncWithWorld(void* localChar, uint64_t localId, int32_t localRegion,
            float myX, float myY, float myZ, int localSkillLevel,
            bool cond74Active, const std::string& cond74Meta);

        // Snapshot of currently active Rain Casting clouds (already pruned for expiry).
        std::vector<ActiveCloud> getActiveClouds() const;

        // Returns the best active cloud covering (myX, myZ), preferring a cloud whose
        // caster matches cond74Meta (or highest tier / longest remaining if overlapping).
        bool findCoveringCloud(float myX, float myZ, uint64_t localId,
            const std::string& cond74Meta, ActiveCloud& outCloud) const;

        // Snapshot of the local player's own active Rain Casting cloud (persists even if
        // the player walks out of range/view, until expiry, region change, or recast).
        bool getLocalCasterCloud(LocalCasterCloud& outCloud) const;

        // Computes exact (when rank known / Novice / Rank 1) or narrowed buff benefits
        // from db/skill/skill_leveldetail.xml formulas.
        static RainCloudBenefits computeBenefits(const std::string& effect, float radius, int knownSkillLevel);

        // Formats skill level 0..15 as "Novice", "Rank F" .. "Rank 1".
        static const char* rankLabel(int skillLevel);

        // Reads current active region ID from pleione::CWorld (0 if unavailable).
        static int32_t currentRegionId();

    private:
        struct RecentProp {
            uint64_t propId{ 0 };
            int32_t region{ 0 };
            float x{ 0.0f };
            float y{ 0.0f };
            float z{ 0.0f };
            Clock::time_point seenAt{};
        };

        struct RecentCast {
            uint64_t casterId{ 0 };
            std::string effect;
            float range{ 0.0f };
            uint32_t delayMs{ 0 };
            bool isFire{ false };
            bool isActive{ false };
            Clock::time_point updatedAt{};
        };

        void handlePropAppear(class CMabiPacket& packet);
        void handlePropDisappear(uint64_t propId);
        void handleEffect(class CMabiPacket& packet);

        static void ensureGameApis();
        static uint64_t getGlobalTimeSafe();
        static bool queryLivePropSafe(uint64_t propId, int32_t& outRegion, float& outX, float& outY, float& outZ);
        static bool casterIdMatchesMeta(uint64_t casterId, const std::string& metaStr);
        static bool parseXmlAttr(const std::string& xml, const char* attrName, std::string& outVal);

        mutable std::mutex m_mutex;
        std::unordered_map<uint64_t, RecentProp> m_recentProps;
        std::unordered_map<uint64_t, RecentCast> m_recentCasts;
        std::unordered_map<uint64_t, ActiveCloud> m_clouds;
        LocalCasterCloud m_localCasterCloud{};
        uint64_t m_lastLocalId{ 0 };
        int32_t m_lastRegion{ 0 };
        Clock::time_point m_lastPropVerify{};
    };
}

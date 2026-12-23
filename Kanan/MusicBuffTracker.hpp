#pragma once

#include <atomic>
#include <chrono>
#include <cstdint>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#include "MessageMod.hpp"

namespace kanan {
    // Tracks active Bard's Song / Playing Instrument (skill 10003) music buffs received
    // from other players (or self) by listening to:
    //   - 0x526D (Notice / stdapi_ShowCaption): exact song name, bard name, server-computed
    //     effect values (including Playing Instrument rank & enchant bonuses), and expiry notices
    //     ("The effects of the music have disappeared." / "The effect of the peformance has disappeared.").
    //   - 0x9090 / 0x9091 (Effect / ICharacter::PlayEffect):
    //       * 0x11: Playing Instrument start (preset scoreId or compressed MML + repeatCount -> exact
    //         play length and pulse count, verified from Skill.dll!CSkillPlay::OnProcessing).
    //       * 0x12 / 0x15(0): Playing Instrument stop.
    //       * 0x15(1/4/5/6/7): 10-second music buff pulses with exact target character IDs
    //         (refreshes timers cleanly and detects V1's final 3x song-length linger pulse).
    //
    // All Standard.dll / ESL.dll calls (stdapi_GetPSGLength, GetDisplayName, CC 114 check)
    // are deferred strictly to syncWithLocal() on the main game thread.
    class MusicBuffTracker : public MessageMod {
    public:
        using Clock = std::chrono::steady_clock;

        static constexpr uint16_t playingInstrumentSkillId = 10003;
        static constexpr uint32_t bardSongUpConditionId = 114; // 0x72: BardSongUp duration multiplier

        enum class EffectTone {
            Neutral = 0,
            Buff = 1,
            Debuff = 2,
        };

        struct EffectLine {
            std::string text;
            EffectTone tone{ EffectTone::Buff };
        };

        // Active stat / regen music buff (IBufferMgr slot 5 = BardSong, or active heal-over-time song).
        // Server replaces slot 5 whenever a new music stat buff lands on the player.
        struct ActiveMusicStatBuff {
            bool active{ false };
            bool isV2{ false };
            bool isHealOnly{ false };
            bool isDebuffOnly{ false };
            bool isEstimate{ false };
            bool bardStillPlaying{ false };
            uint32_t songId{ 0 };          // 0 if unknown custom song
            uint64_t bardId{ 0 };
            std::string bardName;
            std::string songName;          // e.g., "Roar of the Battleground", "+ Strength"
            std::string badgeText;         // Compact top-of-tile tag: "ATK", "STR", "DEF", "CRIT", etc.
            std::vector<EffectLine> effects;
            float baseMaintainSec{ 0.0f }; // V2 XML maintain_time (before CC 114 & +10s)
            float durationSec{ 0.0f };     // Current active timer total duration (s)
            Clock::time_point startedAt{};
            Clock::time_point expiresAt{};
        };

        // Enriched timing & attribution for music-applied CharacterConditions:
        //   CC 29 (Sharp Aiming), CC 30 (Fast Casting), CC 7 (Berserk), CC 17 (Weakness).
        struct ActiveMusicCondBuff {
            bool active{ false };
            bool isEstimate{ false };
            bool bardStillPlaying{ false };
            uint32_t condId{ 0 };
            uint64_t bardId{ 0 };
            std::string bardName;
            std::string songName;
            float durationSec{ 0.0f };
            Clock::time_point startedAt{};
            Clock::time_point expiresAt{};
        };

        MusicBuffTracker();
        virtual ~MusicBuffTracker();

        void onRecv(MabiMessage mabiMessage) override;

        static MusicBuffTracker* instance();

        // Main-thread synchronization called from BuffIndicators::poll():
        //   - Resolves pending 0x11 song lengths via Standard.dll stdapi_GetPSGLength
        //   - Resolves bard display names & CC 114 (BardSongUp) bonus from live world characters
        //   - Processes target-less 0x15(4/5/6) music condition pulses (CC 7/17/29/30) with 2000-unit range check
        //   - Clears buffs on character switch / death and prunes expired entries
        void syncWithLocal(uint64_t localId, bool isDead, uint64_t activeCondWord0 = 0, bool hasCondWord0 = false);

        // Consumes the dirty flag raised when a music packet arrives.
        bool consumeDirty();

        // Thread-safe snapshots for BuffIndicators rendering.
        bool getActiveStatBuff(ActiveMusicStatBuff& out) const;
        bool getActiveCondBuff(uint32_t condId, ActiveMusicCondBuff& out) const;
        void copyActiveOverheadTargets(std::vector<uint64_t>& outTargetIds) const;
        void markTargetDead(uint64_t targetId);

    private:
        struct PlayingSession {
            uint64_t bardId{ 0 };
            bool playing{ false };
            bool lengthPending{ false };
            bool hasLength{ false };
            bool isCustomScore{ false };
            uint32_t scoreId{ 0 };
            std::string compressedMml;
            uint8_t repeatCount{ 1 };
            uint32_t playLenMs{ 0 };       // Clamped >= 5000 ms (and <= 60000 ms for V2)
            uint32_t totalPulses{ 0 };     // playLenMs / 10000
            uint32_t pulseCount{ 0 };      // Number of 0x15 stat pulses observed so far
            float bardDurBonus{ 0.0f };    // From bard's CC 114 (BardSongUp) if active
            float lastKnownBuffDurSec{ 12.5f }; // Duration used for nearby ally overhead icons
            std::string bardName;
            Clock::time_point startedAt{};
            Clock::time_point lastSeenAt{};
            Clock::time_point lastBonusCheckAt{};
        };

        struct RecentPulse {
            uint64_t bardId{ 0 };
            uint8_t subType{ 0 };          // 1=heal, 4=sharp_aiming, 5=fast_casting, 6=berserk/weakness, 7=stat
            Clock::time_point at{};
        };

        void handleNotice(class CMabiPacket& packet);
        void handleEffect(class CMabiPacket& packet);

        void handleCaptionTextLocked(const std::string& rawText, Clock::time_point now);
        void applyV1StatBuffLocked(const std::string& bardName, const std::string& statKey,
            const std::string& valStr, Clock::time_point now);
        void applyV2SongBuffLocked(const std::string& bardName, const std::string& songTitle,
            const std::vector<std::string>& lines, bool isEnemyMsg, Clock::time_point now);
        void applyMusicCondLocked(uint32_t condId, const std::string& bardName,
            const std::string& songName, Clock::time_point now);
        uint64_t matchBardIdLocked(const std::string& bardName, uint8_t preferredSubType,
            Clock::time_point now) const;
        void recomputeActiveStatDurationLocked(Clock::time_point now, bool resetTimer);
        void pruneSessionsLocked(Clock::time_point now);

        static void ensureGameApis();
        static uint32_t queryPsgLengthByIdSafe(uint32_t scoreId);
        static uint32_t queryPsgLengthByCompressedMmlSafe(const std::string& compressedUtf8);
        static std::string queryCharacterNameSafe(void* character);
        static float queryBardDurationBonusSafe(void* character);

        mutable std::mutex m_mutex;
        std::atomic<bool> m_dirty{ false };
        uint64_t m_localId{ 0 };

        struct PendingCondPulse {
            uint64_t bardId{ 0 };
            uint8_t subType{ 0 };          // 4=sharp_aiming(29), 5=fast_casting(30), 6=berserk(7)/weakness(17)
            Clock::time_point at{};
        };

        std::unordered_map<uint64_t, PlayingSession> m_sessions;
        RecentPulse m_lastStatPulse{};
        RecentPulse m_lastHealPulse{};
        RecentPulse m_lastCondPulse{};
        std::vector<PendingCondPulse> m_pendingCondPulses;

        ActiveMusicStatBuff m_activeStatBuff{};
        ActiveMusicStatBuff m_lastExpiredStatBuff{};
        Clock::time_point m_lastExpiredAt{};
        bool m_pendingExpiry{ false };
        Clock::time_point m_pendingExpiryAt{};
        Clock::time_point m_lastStatPulseAppliedAt{};
        std::unordered_map<uint32_t, ActiveMusicCondBuff> m_activeCondBuffs;
        std::unordered_map<uint64_t, Clock::time_point> m_otherOverheadExpires;
    };
}

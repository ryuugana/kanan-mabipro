#pragma once

#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include <d3d9.h>

#include <FunctionHook.hpp>

#include "Mod.hpp"

namespace kanan {
    // MapleStory-style buff, toggle, food, and debuff indicator bar.
    //
    // The bar can be dragged anywhere on screen and resized from any side or corner.
    // Icons reflow dynamically as width/height change, and the container can never shrink
    // smaller than what fits all visible icons at their current icon size (minimum 24 px).
    class BuffIndicators : public Mod {
    public:
        BuffIndicators();
        virtual ~BuffIndicators();

        std::string getName() override { return "Buff Indicators"; }

        void onFrame() override;
        bool onWindow() override;
        void onUI() override;

        void onConfigLoad(const Config& cfg) override;
        void onConfigSave(Config& cfg) override;

        // Called by Pleione.dll item-use hooks and Skill.dll skill hooks on the main game thread.
        void onItemUseStarting(uint32_t itemClassId, int quality);
        void onItemConsumed(uint32_t itemClassId, bool fromShared);
        void onRestorationCast(void* caster, uint64_t targetId);

        enum class LineTone {
            Neutral,
            Buff,
            Debuff
        };

        struct TooltipLine {
            std::string text;
            LineTone tone{ LineTone::Neutral };
        };

    private:
        using Clock = std::chrono::steady_clock;

        enum class Category {
            CombatBuff = 0,
            Toggle = 1,
            Food = 2,
            Boost = 3,
            Debuff = 4,
        };

        struct IconSheet {
            IDirect3DTexture9* texture{ nullptr };
            uint32_t width{ 0 };
            uint32_t height{ 0 };
            // Non-transparent content bounds (used for aspect-fitted item/food icons).
            uint32_t contentMinX{ 0 };
            uint32_t contentMinY{ 0 };
            uint32_t contentMaxX{ 0 };
            uint32_t contentMaxY{ 0 };
            bool hasContentBounds{ false };
            bool attempted{ false };
        };

        struct IconRef {
            std::string sheetPath;
            uint32_t cellX{ 0 };
            uint32_t cellY{ 0 };
            uint32_t cellSize{ 32 };
            bool isFullImage{ false }; // Draw content-cropped full DDS image (aspect-fitted) instead of atlas cell.
        };

        struct DisplayEntry {
            std::string key;
            std::string name;
            std::vector<TooltipLine> detailLines;
            Category category{ Category::CombatBuff };
            IconRef icon{};
            IconRef fallbackIcon{};
            std::string fallbackTag;
            std::string badgeText; // Optional compact top-of-tile label (e.g., target name on cast buffs).
            bool hasTimer{ false };
            bool isEstimate{ false };
            bool isStartKnown{ true };
            float durationSec{ 0.0f };
            float remainingSec{ 0.0f };
            float elapsedSec{ 0.0f };
        };

        struct TrackedStart {
            bool active{ false };
            bool startKnown{ false };
            Clock::time_point start{};
            float durationSec{ 0.0f };
            uint32_t sourceItemId{ 0 };
            std::string invImage;
        };

        struct PotionToxicState {
            bool active{ false };          // True whenever CC 2 is active OR any toxic* stat penalty > 0 (Toxic > 500)
            bool cond2Active{ false };     // True only when official CC 2 (PotionToxicosis, Toxic >= 800) is active
            bool startKnown{ false };
            Clock::time_point start{};
            float strPen{ 0.0f };
            float intPen{ 0.0f };
            float dexPen{ 0.0f };
            float willPen{ 0.0f };
            float luckPen{ 0.0f };
            float prevMaxPen{ 0.0f };
            float toxic{ 0.0f };          // Client-mirrored server Toxic value (CalcToxicRate + -60/min online)
            bool hasTrackedToxic{ false }; // True when toxic was accumulated via drinks, restored from disk, or estimated from server stats
            bool isEstimated{ false };     // True when toxic was seeded from server toxic*/CC 2 on login rather than tracked from 0
            bool hasLastDrink{ false };
            Clock::time_point lastDrink{};
            bool hasDecayAnchor{ false };
            Clock::time_point lastDecayTick{};
            bool restoredFromDisk{ false };
            bool sawFastRecovery{ false };
            bool sawSlowRecovery{ false };
            bool hasTickTime{ false };
            Clock::time_point lastTick{};
            float peakRemSec{ 0.0f };
            int estimatedTotalSec{ 14 * 60 };
        };

        struct PersistedToxicState {
            float toxic{ 0.0f };
            float secToNextTick{ 60.0f };
            bool wasPoisoned{ false };
            bool isEstimated{ false };
            bool sawFastRecovery{ false };
            int64_t lastDrinkEpochSec{ 0 };
            bool missing{ false };        // Runtime-only 3s OFF debounce before pruning a cured persisted state
            Clock::time_point missingSince{};
        };

        struct FoodEffectStat {
            std::string param;
            float amount{ 0.0f };
        };

        struct FoodBufferBlock {
            int minQuality{ 0 };
            int maxQuality{ 100 };
            uint32_t durationSec{ 0 };
            bool isRandomPick{ false };
            std::vector<FoodEffectStat> effects;
        };

        struct FoodBuffDbEntry {
            std::string fallbackName;
            std::string invImage;
            std::vector<FoodBufferBlock> blocks;
        };

        struct PendingFoodUse {
            bool valid{ false };
            uint32_t itemClassId{ 0 };
            int quality{ 50 };
            Clock::time_point at{};
        };

        struct ActiveFoodBuff {
            bool active{ false };
            uint32_t itemClassId{ 0 };
            std::string name;
            std::string invImage;
            std::vector<TooltipLine> detailLines;
            Clock::time_point start{};
            float durationSec{ 0.0f };
        };

        struct ActiveRestorationBuff {
            uint64_t targetId{ 0 };
            bool isSelf{ false };
            std::string targetName;
            Clock::time_point start{};
            float durationSec{ 0.0f };
            float instantHeal{ 0.0f };
            float healPerTick{ 0.0f };
            float tickIntervalSec{ 1.0f };
        };

        struct PotionBuffDbEntry {
            float durationSec{ 0.0f };
            std::string conditionEngName;
            std::string invImage;
            std::vector<uint32_t> targetConds;
        };

        struct PendingPotionBuff {
            bool valid{ false };
            bool confirmed{ false }; // true = UseItemR/PlayItemSound confirmed; false = UseItemDefault pre-confirmation
            uint32_t itemClassId{ 0 };
            float durationSec{ 0.0f };
            std::string conditionEngName;
            std::string invImage;
            std::vector<uint32_t> targetConds;
            Clock::time_point consumedAt{};
        };

        struct RecentItemUse {
            bool valid{ false };
            uint32_t itemClassId{ 0 };
            std::string invImage;
            Clock::time_point at{};
        };

        struct PersistedCondTimer {
            std::string name;
            std::string invImage;
            bool isRealTime{ true }; // true = DurationType 4 (ticks offline); false = DurationType 2 (pauses offline)
            float durationSec{ 0.0f };
            int64_t endEpochSec{ 0 }; // Wall-clock expiry epoch (for real-time timers)
            float remainingSec{ 0.0f }; // Last known remaining seconds (for online-only timers)
            Clock::time_point start{}; // In-session steady_clock anchor
            bool hasSteadyStart{ false };
            bool missing{ false }; // Runtime-only debounce before pruning an OFF condition
            Clock::time_point missingSince{};
        };

        struct StatSnapshot {
            Clock::time_point at{};
            float lifeMax{ 0.0f };
            float manaMax{ 0.0f };
            float staminaMax{ 0.0f };
            float str{ 0.0f };
            float intel{ 0.0f };
            float dex{ 0.0f };
            float will{ 0.0f };
            float luck{ 0.0f };
            int def{ 0 };
            float prot{ 0.0f };
            int minAtk{ 0 };
            int maxAtk{ 0 };
            float crit{ 0.0f };
            int balance{ 0 };
        };

        struct TransformStatState {
            bool active{ false };
            uint16_t skillId{ 0 };
            bool hasBaseline{ false };
            bool hasDelta{ false };
            bool settled{ false };
            Clock::time_point startedAt{};
            StatSnapshot baseline{};
            StatSnapshot delta{};
        };

        struct CondStatDeltaState {
            bool active{ false };
            bool hasBaseline{ false };
            bool hasDelta{ false };
            bool settled{ false };
            Clock::time_point startedAt{};
            StatSnapshot baseline{};
            StatSnapshot delta{};
        };

        enum class ResizeEdge {
            None,
            Top,
            Bottom,
            Left,
            Right
        };

        struct BarConfig {
            bool locked{ false };
            bool preview{ false };
            bool vertical{ false };       // false = Horizontal (drag left/right, auto rows below), true = Vertical (drag top/bottom, auto cols right)
            bool rightToLeft{ true };     // Horizontal row fill direction
            bool bottomToTop{ false };    // Fill rows/columns from bottom upward
            bool outlineOnHover{ false };
            bool interacting{ false };
            ResizeEdge activeEdge{ ResizeEdge::None };
            float dragAnchorEdge{ 0.0f }; // Anchored opposite edge (Bottom Y for Top drag, Right X for Left drag)
            float dragStartOrigin{ 0.0f };// Anchored origin edge (Top Y for Bottom drag, Left X for Right drag)
            int mainSlots{ 8 };           // Icons per row (Horizontal) or icons per column (Vertical)
            float iconSize{ 36.0f };
            float bgOpacity{ 0.35f };
            float x{ -1.0f };
            float y{ -1.0f };
            float lastBarH{ 0.0f };       // Tracks height across auto-row changes when bottomToTop is enabled
            bool geometryPending{ true };
        };

        struct IgnoreCatalogEntry {
            std::string displayName;
            std::string engName;
            std::string comboLabel;
            std::string searchText;
            std::string token;       // Numeric ID string for conditions, or skill name for skill-only entries
            int condId{ -1 };        // >= 0 for game conditions, -1 for skill-only entries
        };

        bool ensureInit();
        void rebuildIgnoredConditions();
        void syncIgnoredTextFromTokens();
        void ensureIgnoreCatalog();
        bool isCatalogEntryIgnored(const IgnoreCatalogEntry& entry) const;
        void addIgnoredToken(const std::string& token);
        void removeIgnoredTokenByIndex(size_t index);
        void removeIgnoredCatalogEntry(const IgnoreCatalogEntry& entry);
        std::string friendlyIgnoredLabel(const std::string& token) const;
        bool isIgnoredConditionId(uint32_t condId) const;
        bool isIgnoredConditionName(const std::string& name) const;
        void installFoodHooks();
        void installSkillHooks();
        void loadItemBuffDb();
        void loadCustomPotions();
        std::string timerStorePath() const;
        std::string customPotionsPath() const;
        void loadPersistedTimers();
        void savePersistedTimers();
        void snapshotOnlineTimers(uint64_t characterId, Clock::time_point now);
        void recordPersistedTimer(uint64_t characterId, uint32_t condId, const std::string& name,
            bool isRealTime, Clock::time_point start, float durationSec, const std::string& invImage = {});
        void releaseTextures();
        IconSheet* getIconSheet(const std::string& path);

        void poll();
        void syncMusicOverheadTargets();
        void onCharacterUpdate(uintptr_t character);
        void resetCharacterState();
        void syncPersistedToxic(uint64_t characterId, Clock::time_point now);
        void updatePotionToxicity(void* character, bool isToxicActive, Clock::time_point now,
            bool isFirstPoll, bool inEnterGrace, bool& outPersistedDirty);

        bool drawBar();
        void drawIconTile(const DisplayEntry& entry, float x, float y, float size, bool isLocked,
            bool& outHovered, const DisplayEntry*& hoveredEntry);
        void drawTooltip(const DisplayEntry& entry) const;
        std::vector<DisplayEntry> buildPreviewEntries() const;

        bool m_isEnabled{ false };
        bool m_isInitialized{ false };
        bool m_isReady{ false };
        bool m_itemDbLoaded{ false };
        bool m_timersLoaded{ false };
        Clock::time_point m_lastTimerSave{};

        BarConfig m_bar{};

        // Category filters.
        bool m_showCombatBuffs{ true };
        bool m_showToggles{ true };
        bool m_showFoodBuffs{ true };
        bool m_showBoosts{ true };
        bool m_showDebuffs{ true };
        bool m_showPassiveConditions{ false };

        // Conditions to hide, specified as comma-separated condition IDs and/or names.
        std::array<char, 512> m_ignoredConditions{};
        std::array<char, 128> m_ignoreSearchBuf{};
        std::vector<std::string> m_ignoredTokens{};
        std::unordered_set<uint32_t> m_ignoredConditionIds{};
        std::unordered_set<std::string> m_ignoredConditionNames{};
        std::vector<IgnoreCatalogEntry> m_ignoreCatalog{};
        bool m_ignoreCatalogBuilt{ false };

        // Display options.
        bool m_showTimerText{ true };
        bool m_showTooltips{ true };
        bool m_blinkExpiring{ true };
        float m_blinkSeconds{ 5.0f };
        bool m_showRestorationOverhead{ true };
        bool m_restorationCondLoaded{ false };
        bool m_showMusicBuffOverhead{ true };
        bool m_musicBuffCondLoaded{ false };
        bool m_showRainCasterTimer{ true };
        bool m_showMusicBuffs{ true };

        // Live character tracking state.
        uint64_t m_characterId{ 0 };
        Clock::time_point m_characterEnterAt{};
        bool m_isFirstPoll{ true };
        bool m_hasPolled{ false };
        Clock::time_point m_lastPoll{};
        Clock::time_point m_lastFrameTick{};
        std::atomic<bool> m_pollDirty{ true };
        std::atomic<bool> m_hasRestorationWork{ false };
        std::atomic<bool> m_hasMusicOverheadWork{ false };
        std::unordered_map<uint32_t, TrackedStart> m_conditionTimers{};
        std::unordered_map<uint16_t, TrackedStart> m_skillTimers{};
        PotionToxicState m_potionToxic{};
        PendingFoodUse m_pendingFoodUse{};
        ActiveFoodBuff m_activeFood{};
        std::vector<ActiveRestorationBuff> m_restorationBuffs{};
        std::mutex m_restorationOverheadMutex{};
        std::unordered_set<uint64_t> m_restorationTargetIds{};
        std::unordered_set<uintptr_t> m_restorationOverheadShown{};
        std::unordered_set<uint64_t> m_musicOverheadTargetIds{};
        std::unordered_set<uintptr_t> m_musicOverheadShown{};
        PendingPotionBuff m_pendingPotionBuff{};
        RecentItemUse m_recentItemUse{};
        std::vector<StatSnapshot> m_statHistory{};
        Clock::time_point m_lastStatSample{};
        TransformStatState m_transformStats{};
        CondStatDeltaState m_berserkCondStats{};
        CondStatDeltaState m_weaknessCondStats{};

        // Per-character persisted timers and potion toxicity across channel changes / relogs / character switches.
        std::unordered_map<uint64_t, std::string> m_characterNames{};
        std::unordered_map<uint64_t, std::unordered_map<uint32_t, PersistedCondTimer>> m_persistedCondTimers{};
        std::unordered_map<uint64_t, PersistedToxicState> m_persistedToxic{};

        // Parsed food buffer, timed potion, and item toxicity definitions from MabiPro's data/db/itemdb.xml.
        std::unordered_map<uint32_t, FoodBuffDbEntry> m_foodBuffDb{};
        std::unordered_map<uint32_t, PotionBuffDbEntry> m_potionBuffDb{};
        std::unordered_map<uint32_t, uint32_t> m_itemToxicDb{};

        std::vector<DisplayEntry> m_entries{};

        // Main-thread hooks for eating food (inventory + campfire/catering sharing) and skill casts.
        std::unique_ptr<FunctionHook> m_useItemDefaultHook{};
        std::unique_ptr<FunctionHook> m_invPlaySoundHook{};
        std::unique_ptr<FunctionHook> m_actionPlaySoundHook{};
        std::unique_ptr<FunctionHook> m_healingProcessHook{};

        // Cached DDS icon sheets on the active D3D9 device.
        IDirect3DDevice9* m_device{ nullptr };
        std::unordered_map<std::string, IconSheet> m_sheets{};
    };
}

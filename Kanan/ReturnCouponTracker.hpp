#pragma once

#include <cstdint>
#include <deque>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>

#include "MessageMod.hpp"

namespace kanan {
    // Displays the server-synced return destination (region name, region ID, and coordinates) in
    // the tooltip of Housing Return Coupons (81202) and Help Return Coupons (70504), as well as
    // the house owner, shop name, and housing region on Housing Flyers (81201) — automatically
    // pre-loaded silently in the background and persisted to KananFlyers.json.
    class ReturnCouponTracker : public MessageMod {
    public:
        ReturnCouponTracker();
        ~ReturnCouponTracker();

        bool isToggle() const override { return true; }
        void onPatchUI() override;
        bool onWindow() override;
        void onSend(MabiMessage mabiMessage) override;
        void onRecv(MabiMessage mabiMessage) override;

        void onConfigLoad(const Config& cfg) override;
        void onConfigSave(Config& cfg) override;

    private:
        struct FlyerInfo {
            std::string ownerName;
            std::string shopName;
            std::string areaName;
            uint32_t regionId{ 0 };
        };

        struct UserViewPending {
            uint64_t itemId{ 0 };
            uint32_t sentTick{ 0 };
        };

        bool ensureInit();
        void loadRegionNames();
        std::string resolveRegionName(uint32_t regionId);
        std::wstring describe(void* item);

        std::string flyerCachePath() const;
        void loadFlyerCache();
        void saveFlyerCache();

        void resetSessionProbeState();
        void enqueueProbeLocked(uint64_t itemId, bool front);
        bool isTrackedFlyerLocked(uint64_t itemId) const;
        void eraseFlyerLocked(uint64_t itemId, uint32_t now);
        void processPendingDeletes(uint32_t now);
        void scanLocalInventory(void* inv);
        void pumpProbeQueue(uint64_t localCharId, void* inv, uint32_t now);

        bool m_isInitialized{ false };
        bool m_isReady{ false };
        bool m_regionsLoaded{ false };
        bool m_cacheLoaded{ false };
        bool m_wasEnabled{ false };

        std::unordered_map<uint32_t, std::string> m_regionNames{};

        // Flyer details learned from KananFlyers.json, silent background 0xA865 probes,
        // and passive Issue Flyer (0xA864) / View Flyer (0xA866) packets.
        std::mutex m_flyerMutex{};
        std::unordered_map<uint64_t, FlyerInfo> m_flyerByItemId{};
        std::unordered_map<std::string, FlyerInfo> m_flyerByOwner{};
        std::unordered_map<std::string, FlyerInfo> m_flyerByAccount{};
        bool m_cacheDirty{ false };
        uint32_t m_lastSaveTick{ 0 };

        // Silent background prober state (guarded by m_flyerMutex).
        uint64_t m_lastCharId{ 0 };
        uint32_t m_lastScanTick{ 0 };
        std::deque<uint64_t> m_probeQueue{};
        uint64_t m_activeProbeItemId{ 0 };
        uint32_t m_activeProbeSentTick{ 0 };
        uint32_t m_lastProbeFinishTick{ 0 };
        std::unordered_map<uint64_t, uint32_t> m_failedProbeTick{};
        std::unordered_set<uint64_t> m_confirmedExpired{};
        std::unordered_map<uint64_t, uint32_t> m_recentTimedOutProbes{};
        std::deque<UserViewPending> m_userPendingViews{};
        std::unordered_map<uint64_t, uint32_t> m_confirmedDestroyIntent{};
        std::unordered_map<uint64_t, uint32_t> m_pendingDeletes{};
        std::unordered_map<uint64_t, uint32_t> m_recentTransferCreates{};
    };
}

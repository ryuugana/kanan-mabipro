#pragma once

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "Mod.hpp"

namespace kanan {
    // Mabinogi Character Simulator: opens the browser-based 3D character simulator
    // (MabiCharSim_Standalone.html) and runs a loopback-only HTTP bridge (127.0.0.1:47391)
    // so the simulator can stream game packs with zero folder picking, load the currently
    // logged-in character's appearance/equipment/dyes, and apply or revert selections live
    // on the local character in-game.
    class MabiCharSim : public Mod {
    public:
        MabiCharSim();
        ~MabiCharSim();

        void onFrame() override;
        void onUI() override;

        // Opens the Character Simulator in the default browser.
        bool open(std::wstring& error);

        // Path to MabiCharSim_Standalone.html (game folder, else Kanan.asi's folder).
        static std::wstring pagePath();

        static MabiCharSim* instance();

    private:
        struct SlotData {
            uint32_t id{ 0 };
            uint32_t colors[3]{ 0, 0, 0 };
            bool isTwoHand{ false };
            bool isUsingC4Layer{ false };
        };

        // Verified POD prefix (+0x00..+0x20) of Pleione.dll CEquipment 0x2C-byte slot struct.
        // Bytes +0x24..+0x2B are esl::CMetaData and must never be raw-copied.
        struct EquipSlotPod {
            uint8_t active{ 0 };
            uint32_t itemClassId{ 0 };
            uint8_t isTwoHand{ 0 };
            uint8_t isUsingC4Layer{ 0 };
            uint32_t extraParam{ 0 };
            uint8_t extraFlag{ 0 };
            uint32_t colors[3]{ 0xFFFFFFu, 0xFFFFFFu, 0xFFFFFFu };
            uint8_t attached{ 0 };
        };

        struct LiveSnapshot {
            bool inGame{ false };
            uint64_t entityId{ 0 };
            std::string name;
            uint32_t raceId{ 0 };
            uint16_t age{ 17 };
            uint8_t skinColor{ 16 };
            uint8_t eyeType{ 0 };
            uint8_t eyeColor{ 0 };
            uint8_t mouthType{ 0 };
            uint8_t weaponSet{ 0 };
            float scaleHeight{ 1.0f };
            float scaleFatness{ 1.0f };
            float scaleUpper{ 1.0f };
            float scaleLower{ 1.0f };
            std::map<int, SlotData> slots; // pocket -> SlotData
        };

        struct ApplyPayload {
            bool hasRace{ false };
            uint32_t raceId{ 0 };
            bool hasAge{ false };
            uint16_t age{ 17 };
            bool hasHoodUp{ false };
            bool hoodUp{ false };
            bool hasSkin{ false };
            uint8_t skinColor{ 16 };
            bool hasEyeType{ false };
            uint8_t eyeType{ 0 };
            bool hasEyeColor{ false };
            uint8_t eyeColor{ 0 };
            bool hasMouthType{ false };
            uint8_t mouthType{ 0 };
            bool hasScales{ false };
            float scaleHeight{ 1.0f };
            float scaleFatness{ 1.0f };
            float scaleUpper{ 1.0f };
            float scaleLower{ 1.0f };
            std::map<int, SlotData> slots; // pocket -> SlotData (id == 0 means clear)
        };

        struct OriginalAppearance {
            bool valid{ false };
            uint64_t entityId{ 0 };
            uintptr_t characterPtr{ 0 };
            uintptr_t appearancePtr{ 0 };
            uint32_t raceId{ 0 };
            bool hasEquipSnapshot{ false };
            EquipSlotPod primarySlots[17]{};
            EquipSlotPod backupSlots[17]{};
        };

        struct PackEntry {
            std::wstring packPath;
            uint32_t seed{ 0 };
            uint64_t dataOffset{ 0 };
            uint32_t packedSize{ 0 };
            uint32_t size{ 0 };
            uint32_t compressed{ 0 };
        };

        enum class PendingAction {
            None,
            Apply,
            Revert,
        };

        void startServer();
        void stopServer();
        void serverLoop();
        void handleClient(uintptr_t clientSock);
        void ensurePackIndex();
        bool readPackEntry(const std::string& name, std::vector<uint8_t>& out);

        void refreshSnapshotOnMainThread();
        void processPendingActionOnMainThread(uintptr_t character);
        bool executeApplyOnMainThread(uintptr_t character, const ApplyPayload& payload, std::string& outMsg);
        bool executeRevertOnMainThread(uintptr_t character, std::string& outMsg);

        // Server state
        std::atomic<bool> m_stop{ false };
        std::atomic<bool> m_serverRunning{ false };
        uint16_t m_port{ 47391 };
        void* m_ownerEvent{ nullptr };
        uintptr_t m_listenSock{ ~uintptr_t(0) };
        std::thread m_serverThread;

        // Pack index (owned by HTTP thread / m_packMutex)
        std::mutex m_packMutex;
        bool m_packsIndexed{ false };
        std::map<std::string, PackEntry> m_packIndex;
        std::string m_packListJson;

        // Live character snapshot (written on main thread, read on HTTP thread)
        std::mutex m_snapshotMutex;
        LiveSnapshot m_snapshot;
        uint32_t m_lastSnapshotTick{ 0 };
        std::atomic<uint32_t> m_lastHttpActivityTick{ 0 };

        // Pending apply/revert queue (pushed on HTTP/UI thread, executed on main thread)
        std::mutex m_actionMutex;
        std::condition_variable m_actionCv;
        std::atomic<bool> m_hasPendingAction{ false };
        PendingAction m_pendingAction{ PendingAction::None };
        ApplyPayload m_pendingPayload;
        bool m_actionDone{ false };
        bool m_actionOk{ false };
        std::string m_actionMessage;

        // Saved original state for Revert (main thread only)
        OriginalAppearance m_original;
        uint32_t m_currentVisualRace{ 0 };
        std::atomic<bool> m_isApplied{ false };

        std::string m_openStatus;
    };
}

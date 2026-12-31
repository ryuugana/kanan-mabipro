#pragma once

#include <array>
#include <atomic>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#include <FunctionHook.hpp>

#include "MessageMod.hpp"

namespace kanan {
    // Replaces Mabinogi's Fireball visual effects (Charging, Ready, Flying Projectile, and Explosion)
    // with custom Fireball FX packs (.zip packs or folders inside <GameDir>/KananFireballFX/),
    // AI-generated example packs, or compatible Mabinogi Fireball Effect packs.
    //
    // Includes a silent localhost-only import bridge (127.0.0.1:47393) so
    // MabiFireballFXStudio_Standalone.html (opened via file:///) can 1-click save & equip packs
    // directly into KananFireballFX/ without restarting MabiPro.
    class FireballEffect : public MessageMod {
    public:
        FireballEffect();
        ~FireballEffect();

        void onUI() override;
        bool onWindow() override;
        void onConfigLoad(const Config& cfg) override;
        void onConfigSave(Config& cfg) override;
        void onRecv(MabiMessage mabiMessage) override;

        struct Preset {
            std::string id;
            std::string name;
            std::string category;
            std::wstring castingEmitter;
            std::wstring castingEmitterG13;
            std::array<float, 3> castingOffset{ 100.0f, 0.0f, 0.0f };
            std::wstring completeEmitter;
            std::wstring projectileEmitter;
            std::wstring projectileEmitterG13;
            std::wstring boomEmitter;
            std::wstring boomEmitterG13;
            bool builtIn{ false };
            bool verified{ false };
        };

        struct TextureReg {
            std::wstring nameLower;
            std::wstring materialName;
            bool inPack{ true };
            std::filesystem::path diskPath;
            std::vector<uint8_t> memoryBytes;
        };

        // Internal hook trampolines (called from static hook callbacks).
        bool handleAddEffect(void* ep, const void* emitterName, const void* instanceName, uint32_t* outIdx, bool flag);
        void handlePlay(void* ep, uint32_t idx, uint32_t time, bool restart, bool flag);
        // 700.2 (x64): void FireballTick(controller in rcx, owner context in rdx).
        void handleFireballTick(void* controller, void* owner);

    private:
        struct TimedFlag {
            bool isAlchemy{ false };
            uint64_t tickMs{ 0 };
        };

        struct PendingBridgeImport {
            std::filesystem::path savedPath;
            std::string presetId;
            std::string statusMsg;
            bool equip{ true };
        };

        bool resolveExports();
        void installHooks();
        void startBridgeServer();
        void stopBridgeServer();
        void bridgeServerLoop();
        void handleBridgeClient(uintptr_t clientSock);
        void openFxStudioInBrowser();
        void ensureFolderReadme() const;

        void loadManifestFromDisk();
        void loadPackFromZip(const std::filesystem::path& zipPath);
        void loadPackFromDirectory(const std::filesystem::path& dirPath, const std::string& defaultCategory);
        void parsePackJson(const std::string& jsonText,
                           const std::string& defaultCategory,
                           const std::filesystem::path& baseDir,
                           const std::unordered_map<std::string, std::vector<uint8_t>>* zipFiles);
        void appendXmlPayload(const std::vector<uint8_t>& rawBytes, const char* label);
        void addOrUpdateTexture(TextureReg tex);
        bool hasPresetId(const std::string& id) const;

        void ensureAssetsInjected();
        void verifyPresets(bool logMissing);
        const Preset* activePreset() const;
        TimedFlag consumeReadyFlag();
        TimedFlag consumeLaunchFlag();
        bool lookupPropFlag(uint64_t propId, TimedFlag& outFlag);
        void pruneTrackersLocked(uint64_t nowMs);
        void selectPresetById(const std::string& id);

        // Persisted settings (m_isEnabled is inherited from MessageMod so MabiMessageHook dispatches onRecv).
        std::string m_selectedPresetId{ "example_sakura_tempest" };
        int m_selectedIndex{ 0 };
        bool m_includeAlchemy{ true };
        bool m_matchG13Timing{ true };
        float m_scale{ 1.0f };

        // Loaded presets, texture registrations, and XML payloads.
        std::vector<Preset> m_presets;
        std::vector<TextureReg> m_textures;
        std::vector<std::wstring> m_xmlPayloadsW;
        int m_zipPackCount{ 0 };
        bool m_hasExternalBundle{ false };
        bool m_manifestLoaded{ false };
        bool m_exportsReady{ false };
        bool m_hooksInstalled{ false };
        bool m_emittersLoaded{ false };
        bool m_presetsVerified{ false };
        bool m_forceReinject{ false };
        bool m_everAppliedCustomCast{ false };
        int m_readyPresetCount{ 0 };
        int m_loadedTexCount{ 0 };
        int m_verifyRetryCount{ 0 };
        uint64_t m_lastVerifyMs{ 0 };
        std::string m_statusText;

        // Hooks.
        std::unique_ptr<FunctionHook> m_addEffectHook;
        std::unique_ptr<FunctionHook> m_playHook;
        std::unique_ptr<FunctionHook> m_fbTickHook;

        // Thread-safe Alchemy Fireball (Mana Forming) tracking across Stages 2-4.
        std::mutex m_trackMutex;
        std::deque<TimedFlag> m_readyQueue;
        std::deque<TimedFlag> m_launchQueue;
        std::unordered_map<uint64_t, TimedFlag> m_propFlags;

        // Silent loopback HTTP bridge (127.0.0.1:47393) for 1-click Studio import.
        std::atomic<bool> m_bridgeStop{ false };
        std::atomic<bool> m_bridgeRunning{ false };
        std::atomic<bool> m_hasPendingBridgeImport{ false };
        void* m_bridgeOwnerEvent{ nullptr };
        uintptr_t m_bridgeListenSock{ ~uintptr_t(0) };
        std::thread m_bridgeThread;
        std::mutex m_bridgeMutex;
        PendingBridgeImport m_pendingBridgeImport{};
        std::string m_bridgeActivePresetName{};
        int m_bridgePresetCount{ 0 };
    };
}

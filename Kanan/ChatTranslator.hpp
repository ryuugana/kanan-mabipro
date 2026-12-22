#pragma once

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <list>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#include <FunctionHook.hpp>

#include "MessageMod.hpp"

namespace kanan {
    class ChatTranslator : public MessageMod {
    public:
        ChatTranslator();
        ~ChatTranslator();

        std::string getName() override { return "Chat Translator"; }

        void onUI() override;
        bool onWindow() override;

        void onConfigLoad(const Config& cfg) override;
        void onConfigSave(Config& cfg) override;

        void onRecv(MabiMessage mabiMessage) override;

        // Called by our CMessengerClient::OnReceive hook (main thread) for Friend Chat (50026)
        // and Guild Chat (50031 / 50065), which arrive on the Messenger socket rather than CVirtualMachine.
        bool handleMessengerReceive(void* clientSelf, const void* buf, unsigned long size);
        void* onMessengerDestroyed(void* clientSelf, unsigned int flags);

    private:
        enum class Provider : int {
            Auto = 0,           // Google (gtx -> clients5) with 429 backoff + MyMemory fallback
            Google = 1,         // Google Translate only
            MyMemory = 2,       // MyMemory only
            DeepL = 3,          // Official DeepL API (user key; supports Free :fx and Pro)
            LocalAI = 4,        // OpenAI-compatible local/remote LLM (Ollama / LM Studio / etc.)
            LibreTranslate = 5  // Self-hosted / custom LibreTranslate endpoint
        };

        struct PendingJob {
            bool isTest = false;
            bool isModelRefresh = false; // Background refresh of Ollama / LM Studio model list
            bool isMessenger = false; // True for CMessengerClient packets (50026 Friend, 50031/50065 Guild)
            void* messengerClient = nullptr;
            std::vector<unsigned char> rawPacket;
            int op = 0;
            unsigned int textElementIndex = 0;
            std::string originalText;
            std::string sourceLang;
            std::string targetLang;
            bool showLangTag = true;
            bool keepOriginal = false;
            Provider provider = Provider::Auto;
            std::string deeplKey;
            std::string localAiUrl;
            std::string localAiModel;
            std::string localAiKey;
            std::string libreUrl;
            std::string libreKey;
        };

        struct CacheEntry {
            std::string sourceLang;
            std::string translatedText;
            bool unchanged = false; // Cached "no-translation" outcome so spam/names aren't re-queried
        };

        struct ProviderHealth {
            int consecutive429s = 0;
            int consecutiveErrors = 0;
            std::chrono::steady_clock::time_point cooldownUntil{};

            bool isCoolingDown(std::chrono::steady_clock::time_point now) const {
                return now < cooldownUntil;
            }
            void recordSuccess() {
                consecutive429s = 0;
                consecutiveErrors = 0;
                cooldownUntil = {};
            }
            int recordRateLimit(std::chrono::steady_clock::time_point now) {
                ++consecutive429s;
                static constexpr int kMinutes[] = { 2, 5, 15, 30 };
                int idx = (consecutive429s - 1 < 3) ? (consecutive429s - 1) : 3;
                int mins = kMinutes[idx];
                cooldownUntil = now + std::chrono::minutes(mins);
                return mins;
            }
            void recordError(std::chrono::steady_clock::time_point now) {
                ++consecutiveErrors;
                if (consecutiveErrors >= 3) {
                    static constexpr int kSec[] = { 60, 180, 300 };
                    int idx = (consecutiveErrors - 3 < 2) ? (consecutiveErrors - 3) : 2;
                    cooldownUntil = now + std::chrono::seconds(kSec[idx]);
                }
            }
        };

        struct TranslationResult {
            bool ok = false;
            bool rateLimited = false;
            std::string translatedText;
            std::string providerUsed;
            std::string errorMsg;
        };

        struct LocalAiModelInfo {
            std::string name;
            bool loaded = false; // Currently loaded in VRAM (from Ollama /api/ps)
        };

        // Background worker & WinHTTP helpers (owned exclusively by m_worker thread)
        void workerLoop();
        void closeHttpHandles();
        bool ensureHttpSession();
        void paceGoogleRequest();
        void requestLocalAiModelRefresh();
        void fetchLocalAiModels(const std::string& url, const std::string& apiKey);

        TranslationResult translateJob(const PendingJob& job);
        TranslationResult translateGoogleGtx(const std::string& utf8Text, const std::string& srcLang, const std::string& targetLang);
        TranslationResult translateGoogleClients5(const std::string& utf8Text, const std::string& srcLang, const std::string& targetLang);
        TranslationResult translateMyMemory(const std::string& utf8Text, const std::string& srcLang, const std::string& targetLang);
        TranslationResult translateDeepL(const std::string& utf8Text, const std::string& srcLang, const std::string& targetLang,
            const std::string& apiKey);
        TranslationResult translateLocalAI(const std::string& utf8Text, const std::string& srcLang, const std::string& targetLang,
            const std::string& url, const std::string& model, const std::string& apiKey);
        TranslationResult translateLibreTranslate(const std::string& utf8Text, const std::string& srcLang, const std::string& targetLang,
            const std::string& url, const std::string& apiKey);

        // Offline script detection & formatting
        std::string detectSourceLanguage(const std::string& utf8Text, const std::string& targetLang) const;
        bool isSourceLanguageEnabled(const std::string& langCode) const;
        bool shouldSkipText(const std::string& utf8Text) const;
        std::string formatTranslatedText(const std::string& sourceLang, const std::string& translated,
            const std::string& original, bool showLangTag, bool keepOriginal) const;

        // Cache & packet helpers
        bool lookupCache(const std::string& key, CacheEntry& out);
        void storeCache(const std::string& key, const CacheEntry& entry);
        void clearCache();
        void loadDiskCache();
        void saveDiskCache(bool force = false);
        std::wstring getCacheFilePath() const;
        void enqueueOriginalReplay(const std::vector<unsigned char>& rawPacket,
            bool isMessenger = false, void* messengerClient = nullptr);
        void enqueuePacketDelivery(std::vector<unsigned char> packet,
            bool isMessenger, void* messengerClient);
        void installMessengerHook();
        void ensureMessengerDtorHook(void* clientSelf);
        void drainMessengerReplayQueue();
        bool buildRewrittenPacket(const std::vector<unsigned char>& rawPacket, unsigned int textIndex,
            const std::string& newUtf8, std::vector<unsigned char>& outPacket);
        void refreshLocalCharacterName();

        // Settings
        int m_targetLangIndex = 0; // 0 = English (NA/EU)
        int m_providerIndex = 0;   // 0 = Auto (Google + MyMemory fallback)
        bool m_translateNormal = true;
        bool m_translateParty = true;
        bool m_translateGuild = true;
        bool m_translateWhisper = true;
        bool m_translateFriend = true;
        bool m_translateGlobal = true;
        bool m_srcKorean = true;
        bool m_srcJapanese = true;
        bool m_srcChineseSimp = true;
        bool m_srcChineseTrad = true;
        bool m_srcEnglish = true;
        bool m_skipOwnMessages = true;
        bool m_showLangTag = true;
        bool m_keepOriginal = false;

        // Optional power-user provider settings (stored in config.txt)
        char m_deeplKeyBuf[256]{};
        char m_localAiUrlBuf[256]{};
        char m_localAiModelBuf[128]{};
        char m_localAiKeyBuf[256]{};
        char m_libreUrlBuf[256]{};
        char m_libreKeyBuf[256]{};

        // Cached local character name (updated safely on main thread in onWindow)
        std::mutex m_localNameMutex;
        std::string m_localCharName;
        std::chrono::steady_clock::time_point m_lastLocalNameCheck{};

        // Background worker & job queue
        std::mutex m_queueMutex;
        std::condition_variable m_queueCv;
        std::deque<PendingJob> m_jobs;
        std::atomic<bool> m_stopping{ false };
        std::thread m_worker;

        // Persistent LRU cache (protected by m_cacheMutex)
        static constexpr size_t MAX_CACHE_ENTRIES = 2000;
        std::mutex m_cacheMutex;
        std::list<std::pair<std::string, CacheEntry>> m_cacheList;
        std::unordered_map<std::string, std::list<std::pair<std::string, CacheEntry>>::iterator> m_cacheMap;
        bool m_cacheLoaded = false;
        std::atomic<uint32_t> m_dirtyCacheWrites{ 0 };
        std::chrono::steady_clock::time_point m_lastCacheSave{};

        // Status / diagnostics for Kanan menu UI
        std::mutex m_statusMutex;
        std::string m_lastStatus{ "Ready (no setup required)" };
        std::string m_testResult;
        std::atomic<uint32_t> m_translatedCount{ 0 };
        std::atomic<uint32_t> m_errorCount{ 0 };

        // Discovered Local AI models (Ollama /api/tags + /api/ps, or OpenAI /v1/models)
        std::mutex m_modelsMutex;
        std::vector<LocalAiModelInfo> m_localAiModels;
        std::string m_localAiModelsStatus;
        std::atomic<bool> m_localAiModelsLoading{ false };
        bool m_localAiModelsQueriedOnce = false;
        bool m_localAiCustomModel = false;

        // Messenger socket hook (Friend Chat 50026 + Guild Chat 50031 / 50065)
        std::unique_ptr<FunctionHook> m_messengerRecvHook;
        std::unique_ptr<FunctionHook> m_messengerDtorHook;
        void* m_activeMessengerClient = nullptr;
        bool m_inMessengerReplay = false;
        struct MessengerReplay {
            void* clientSelf = nullptr;
            std::vector<unsigned char> packet;
        };
        std::mutex m_messengerReplayMutex;
        std::deque<MessengerReplay> m_messengerReplayQueue;

        // Persistent WinHTTP handles & circuit-breaker health state (owned exclusively by m_worker)
        void* m_hSession = nullptr;
        void* m_hGoogleConnect = nullptr;
        void* m_hClients5Connect = nullptr;
        void* m_hMyMemoryConnect = nullptr;
        void* m_hLocalAiConnect = nullptr;
        std::wstring m_localAiConnectHost;
        uint16_t m_localAiConnectPort = 0;
        std::chrono::steady_clock::time_point m_lastGoogleReqTime{};
        ProviderHealth m_googleHealth{};
        ProviderHealth m_clients5Health{};
        ProviderHealth m_myMemoryHealth{};
    };
}

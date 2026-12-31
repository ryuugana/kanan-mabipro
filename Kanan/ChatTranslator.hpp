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

        // 700.2 x64: mint::CMessage is 24 bytes (x86 was 12). Opaque storage: every access goes
        // through the Mint exports (Ctor/Read*/Write*/Get*) with a pointer, so the field layout
        // doesn't matter here.
        // x64 ABI: CGameClient::Send / CMessengerClient::Send take the by-value CMessage as a
        // hidden pointer in rdx (rcx = this); the callee destroys that temp before returning. The
        // hook signatures therefore take RawCMessage* (matching rcx/rdx exactly) instead of a
        // by-value copy, and the callee (our hook or the original) owns destroying the message.
        struct RawCMessage {
            alignas(8) uint8_t storage[24];
        };
        static_assert(sizeof(RawCMessage) == 24, "RawCMessage must hold the x64 mint::CMessage (24 bytes)");

        // Called by our outgoing send hooks on CGameClient::Send and CMessengerClient::Send.
        bool handleGameClientSend(void* clientSelf, RawCMessage* msg);
        bool handleMessengerClientSend(void* clientSelf, RawCMessage* msg);

        // Handles .tr <args> chat command and returns the local status message to display.
        std::wstring handleTranslateCommand(const std::wstring& args);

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
            bool isMessenger = false; // True for CMessengerClient packets (50026 Friend, 50031/50065 Guild, or outgoing 50024/50030/50064)
            bool isOutgoing = false;  // True for outgoing player chat awaiting translation before send
            void* messengerClient = nullptr;
            void* outgoingClient = nullptr;
            std::vector<unsigned char> rawPacket;
            int op = 0;
            unsigned int textElementIndex = 0;
            uint64_t outgoingReceiverId = 0;
            uint8_t outgoingNormalFlag = 0;
            uint64_t outgoingSessionId = 0;
            std::wstring outgoingWhisperTarget;
            std::string outgoingLeadingPrefix;
            bool outgoingEcho = false;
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

        // Per-worker persistent WinHTTP handles (owned exclusively by a single worker thread)
        struct WorkerHttpState {
            void* hSession = nullptr;
            void* hGoogleConnect = nullptr;
            void* hClients5Connect = nullptr;
            void* hMyMemoryConnect = nullptr;
            void* hDeepLConnect = nullptr;
            bool deepLIsFree = false;
            void* hLocalAiConnect = nullptr;
            std::wstring localAiConnectHost;
            uint16_t localAiConnectPort = 0;
        };

        // Background worker pool & WinHTTP helpers
        void workerLoop();
        void closeHttpHandles(WorkerHttpState& http);
        bool ensureHttpSession(WorkerHttpState& http);
        void paceGoogleRequest();
        void enqueuePriorityJob(PendingJob&& job);
        void requestLocalAiModelRefresh();
        void fetchLocalAiModels(WorkerHttpState& http, const std::string& url, const std::string& apiKey);
        void requestLocalAiWarmup(bool force = false, const std::string& unloadPrevModel = {});
        void runLocalAiWarmup(std::string url, std::string model, std::string apiKey, std::string unloadPrevModel);

        TranslationResult translateJob(WorkerHttpState& http, const PendingJob& job);
        TranslationResult translateGoogleGtx(WorkerHttpState& http, const std::string& utf8Text, const std::string& srcLang, const std::string& targetLang);
        TranslationResult translateGoogleClients5(WorkerHttpState& http, const std::string& utf8Text, const std::string& srcLang, const std::string& targetLang);
        TranslationResult translateMyMemory(WorkerHttpState& http, const std::string& utf8Text, const std::string& srcLang, const std::string& targetLang);
        TranslationResult translateDeepL(WorkerHttpState& http, const std::string& utf8Text, const std::string& srcLang, const std::string& targetLang,
            const std::string& apiKey);
        TranslationResult translateLocalAI(WorkerHttpState& http, const std::string& utf8Text, const std::string& srcLang, const std::string& targetLang,
            const std::string& url, const std::string& model, const std::string& apiKey);
        TranslationResult translateLibreTranslate(WorkerHttpState& http, const std::string& utf8Text, const std::string& srcLang, const std::string& targetLang,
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
        void installOutgoingHooks();
        void resolveRuntimeApis();
        void ensureMessengerDtorHook(void* clientSelf);
        void drainMessengerReplayQueue();
        void drainOutgoingReplayQueue();
        bool handleOutgoingSend(bool isMessenger, void* clientSelf, RawCMessage* msg);
        bool sendRebuiltOutgoingMessage(bool isMessenger, void* clientSelf, int op, uint64_t receiverId,
            uint8_t normalFlag, uint64_t sessionId, const std::wstring& whisperTarget,
            const std::string& utf8Text);
        void printLocalChat(const std::wstring& message) const;
        void recordRecentOutgoingTranslation(const std::string& fullSentUtf8, const std::string& bodyUtf8);
        bool consumeRecentOutgoingEcho(const std::string& incomingUtf8, bool isOwnSender, bool hasSenderIdentity);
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
        bool m_srcOtherLanguages = true;
        bool m_skipOwnMessages = true;
        bool m_showLangTag = true;
        bool m_keepOriginal = false;

        // Outgoing translation settings (OFF by default)
        bool m_outgoingEnabled = false;
        int m_outgoingLangIndex = 0;
        bool m_outgoingEcho = false;

        // Optional power-user provider settings (stored in config.txt)
        char m_deeplKeyBuf[256]{};
        char m_localAiUrlBuf[256]{};
        char m_localAiModelBuf[128]{};
        char m_localAiKeyBuf[256]{};
        char m_libreUrlBuf[256]{};
        char m_libreKeyBuf[256]{};

        // Recently sent outgoing translations (prevents double-translating our own echoed messages
        // even when "Skip my own messages" is unchecked). Bounded to 32 entries, 15s TTL.
        struct RecentOutgoingEntry {
            std::string fullText;
            std::string bodyText;
            std::chrono::steady_clock::time_point sentAt{};
        };
        std::mutex m_recentOutgoingMutex;
        std::deque<RecentOutgoingEntry> m_recentOutgoingSent;

        // Cached local character name (updated safely on main thread in onWindow)
        std::mutex m_localNameMutex;
        std::string m_localCharName;
        std::chrono::steady_clock::time_point m_lastLocalNameCheck{};

        // Background worker pool & job queue (2 workers for parallel Local AI / DeepL / burst chat)
        static constexpr size_t kWorkerThreadCount = 2;
        std::mutex m_queueMutex;
        std::condition_variable m_queueCv;
        std::deque<PendingJob> m_jobs;
        std::atomic<bool> m_stopping{ false };
        std::vector<std::thread> m_workers;

        // Background Local AI (Ollama) model preload thread (runs off worker pool; aborted cleanly on shutdown)
        std::mutex m_warmupMutex;
        std::thread m_warmupThread;
        void* m_warmupRequest = nullptr;
        std::atomic<bool> m_warmupInProgress{ false };
        std::string m_lastWarmedKey;

        // Persistent LRU cache (protected by m_cacheMutex; disk writes serialized by m_cacheSaveMutex)
        static constexpr size_t MAX_CACHE_ENTRIES = 2000;
        std::mutex m_cacheMutex;
        std::mutex m_cacheSaveMutex;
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
        std::atomic<uint32_t> m_outgoingTranslatedCount{ 0 };
        std::atomic<uint32_t> m_errorCount{ 0 };
        std::chrono::steady_clock::time_point m_ollamaTipsCopiedUntil{};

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
        std::unique_ptr<FunctionHook> m_gameSendHook;
        std::unique_ptr<FunctionHook> m_messengerSendHook;
        bool m_runtimeApisReady = false;
        void* m_activeMessengerClient = nullptr;
        bool m_inMessengerReplay = false;
        struct MessengerReplay {
            void* clientSelf = nullptr;
            std::vector<unsigned char> packet;
        };
        std::mutex m_messengerReplayMutex;
        std::deque<MessengerReplay> m_messengerReplayQueue;

        struct OutgoingReplay {
            bool isMessenger = false;
            void* clientSelf = nullptr;
            int op = 0;
            uint64_t receiverId = 0;
            uint8_t normalFlag = 0;
            uint64_t sessionId = 0;
            std::wstring whisperTarget;
            std::string finalUtf8;
            std::string originalUtf8;
            std::string targetLang;
            bool wasTranslated = false;
            bool echo = false;
            std::string errorMsg;
        };
        std::mutex m_outgoingReplayMutex;
        std::deque<OutgoingReplay> m_outgoingReplayQueue;

        // Shared provider pacing & circuit-breaker health state (protected by m_healthMutex)
        std::mutex m_healthMutex;
        std::chrono::steady_clock::time_point m_nextGoogleReqTime{};
        ProviderHealth m_googleHealth{};
        ProviderHealth m_clients5Health{};
        ProviderHealth m_myMemoryHealth{};
    };
}

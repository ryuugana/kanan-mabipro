#include "ChatTranslator.hpp"

#include <algorithm>
#include <cctype>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <unordered_set>

#include <Windows.h>
#include <winhttp.h>
#include <imgui.h>
#include <json.hpp>

#include <Scan.hpp>
#include <String.hpp>

#include "Kanan.hpp"
#include "Log.hpp"
#include "MabiPacket.h"

#pragma comment(lib, "winhttp.lib")

using nlohmann::json;

namespace kanan {
    namespace {
        ChatTranslator* g_chatTranslator = nullptr;

        using MessengerRecvFn = bool(__thiscall*)(void* self, const void* buf, unsigned long size);
        using MessengerDtorFn = void* (__thiscall*)(void* self, unsigned int flags);

        bool __fastcall hookedMessengerReceive(void* self, void* /*edx*/, const void* buf, unsigned long size) {
            if (g_chatTranslator != nullptr) {
                return g_chatTranslator->handleMessengerReceive(self, buf, size);
            }
            return true;
        }

        void* __fastcall hookedMessengerDtor(void* self, void* /*edx*/, unsigned int flags) {
            if (g_chatTranslator != nullptr) {
                return g_chatTranslator->onMessengerDestroyed(self, flags);
            }
            return self;
        }

        struct LanguageOption {
            const char* code;       // Canonical internal / Google code
            const char* shortTag;   // Short chat tag [KR], [JP], [CN], [TW], [EN]
            const char* label;      // UI label
            const char* englishName;// Full name for LLM prompt
            const char* deeplCode;  // DeepL target code
            const char* libreCode;  // LibreTranslate code
        };

        // Official Mabinogi service region languages (script-distinct for 0ms offline detection)
        constexpr LanguageOption kLanguages[] = {
            { "en",    "EN", "English (NA / EU)",             "English",             "EN-US",   "en" },
            { "ko",    "KR", "Korean (KR)",                   "Korean",              "KO",      "ko" },
            { "ja",    "JP", "Japanese (JP)",                 "Japanese",            "JA",      "ja" },
            { "zh-CN", "CN", "Chinese Simplified (CN)",       "Simplified Chinese",  "ZH-HANS", "zh" },
            { "zh-TW", "TW", "Chinese Traditional (TW / HK)", "Traditional Chinese", "ZH-HANT", "zt" },
        };

        constexpr int kLanguageCount = static_cast<int>(sizeof(kLanguages) / sizeof(kLanguages[0]));

        constexpr const char* kProviderLabels[] = {
            "Auto (Google + MyMemory fallback) [Free, No Setup]",
            "Google Translate only [Free, No Setup]",
            "MyMemory only [Free, 5k chars/day]",
            "DeepL API (API Key)",
            "Local AI / Ollama / LM Studio (Offline)",
            "Custom LibreTranslate Server",
        };

        constexpr const char* kEmotes[] = {
            "(laugh)", "(angry)", "(serious)", "(jeah)", "(confused)",
            "(pain)", "(eyesclosed)", "(surprised)", "(love)", "(sad)"
        };

        constexpr size_t kMaxPendingJobs = 20;
        constexpr size_t kMaxChatUtf8Bytes = 400;
        constexpr DWORD kHttpResolveTimeoutMs = 2000;
        constexpr DWORD kHttpConnectTimeoutMs = 2500;
        constexpr DWORD kHttpSendTimeoutMs = 2500;
        constexpr DWORD kHttpReceiveTimeoutMs = 3500;
        constexpr int kGoogleMinSpacingMs = 350;

        const LanguageOption* findLanguageOption(const std::string& code) {
            for (const auto& opt : kLanguages) {
                if (code == opt.code) {
                    return &opt;
                }
            }
            return nullptr;
        }

        const char* tagForLangCode(const std::string& code) {
            if (const auto* opt = findLanguageOption(code)) {
                return opt->shortTag;
            }
            return "TR";
        }

        std::string toLowerAscii(const std::string& s) {
            std::string out;
            out.reserve(s.size());
            for (unsigned char c : s) {
                out.push_back(static_cast<char>(std::tolower(c)));
            }
            return out;
        }

        std::string toUpperAscii(const std::string& s) {
            std::string out;
            out.reserve(s.size());
            for (unsigned char c : s) {
                out.push_back(static_cast<char>(std::toupper(c)));
            }
            return out;
        }

        std::string trimAscii(const std::string& s) {
            size_t start = 0;
            while (start < s.size() && std::isspace(static_cast<unsigned char>(s[start]))) {
                ++start;
            }
            size_t end = s.size();
            while (end > start && std::isspace(static_cast<unsigned char>(s[end - 1]))) {
                --end;
            }
            return s.substr(start, end - start);
        }

        void copyToBuf(char* dst, size_t dstSize, const std::string& src) {
            if (dstSize == 0) return;
            size_t n = (std::min)(dstSize - 1, src.size());
            std::memcpy(dst, src.data(), n);
            dst[n] = '\0';
        }

        std::vector<uint32_t> decodeUtf8(const std::string& s) {
            std::vector<uint32_t> cps;
            cps.reserve(s.size());
            size_t i = 0;
            const size_t n = s.size();
            while (i < n) {
                unsigned char c = static_cast<unsigned char>(s[i]);
                if (c < 0x80) {
                    cps.push_back(c);
                    ++i;
                }
                else if ((c & 0xE0) == 0xC0 && i + 1 < n) {
                    uint32_t cp = ((c & 0x1Fu) << 6) | (static_cast<unsigned char>(s[i + 1]) & 0x3Fu);
                    cps.push_back(cp);
                    i += 2;
                }
                else if ((c & 0xF0) == 0xE0 && i + 2 < n) {
                    uint32_t cp = ((c & 0x0Fu) << 12) |
                        ((static_cast<unsigned char>(s[i + 1]) & 0x3Fu) << 6) |
                        (static_cast<unsigned char>(s[i + 2]) & 0x3Fu);
                    cps.push_back(cp);
                    i += 3;
                }
                else if ((c & 0xF8) == 0xF0 && i + 3 < n) {
                    uint32_t cp = ((c & 0x07u) << 18) |
                        ((static_cast<unsigned char>(s[i + 1]) & 0x3Fu) << 12) |
                        ((static_cast<unsigned char>(s[i + 2]) & 0x3Fu) << 6) |
                        (static_cast<unsigned char>(s[i + 3]) & 0x3Fu);
                    cps.push_back(cp);
                    i += 4;
                }
                else {
                    ++i;
                }
            }
            return cps;
        }

        bool isHangul(uint32_t cp) {
            return (cp >= 0xAC00 && cp <= 0xD7AF) ||
                (cp >= 0x1100 && cp <= 0x11FF) ||
                (cp >= 0x3130 && cp <= 0x318F) ||
                (cp >= 0xA960 && cp <= 0xA97F) ||
                (cp >= 0xD7B0 && cp <= 0xD7FF);
        }

        bool isKana(uint32_t cp) {
            return (cp >= 0x3040 && cp <= 0x309F) ||
                (cp >= 0x30A0 && cp <= 0x30FF) ||
                (cp >= 0x31F0 && cp <= 0x31FF) ||
                (cp >= 0xFF66 && cp <= 0xFF9F);
        }

        bool isHan(uint32_t cp) {
            return (cp >= 0x4E00 && cp <= 0x9FFF) ||
                (cp >= 0x3400 && cp <= 0x4DBF) ||
                (cp >= 0xF900 && cp <= 0xFAFF);
        }

        bool isTraditionalOnlyHan(uint32_t cp) {
            static const std::unordered_set<uint32_t> kTrad = {
                0x9019, 0x500B, 0x5011, 0x4F86, 0x8AAA, 0x6642, 0x570B, 0x5B78, 0x6703, 0x5C0D,
                0x767C, 0x958B, 0x95DC, 0x9084, 0x6C92, 0x9EDE, 0x9577, 0x96FB, 0x8ECA, 0x6771,
                0x70BA, 0x5F9E, 0x73FE, 0x7D93, 0x9032, 0x904E, 0x7A2E, 0x52D5, 0x52D9, 0x7522,
                0x6A5F, 0x982D, 0x5BE6, 0x807D, 0x898B, 0x7D66, 0x8B93, 0x8ACB, 0x8B1D, 0x8CB7,
                0x8CE3, 0x9322, 0x968A, 0x7D44, 0x7D1A, 0x88DD, 0x5099, 0x5E2B, 0x5E6B, 0x55CE,
                0x9EBC, 0x88E1, 0x89BA, 0x6B61, 0x554F, 0x984C, 0x8A71, 0x8A9E, 0x66F8, 0x756B,
                0x9AD4, 0x842C, 0x8207, 0x7121, 0x7576, 0x5F8C, 0x61C9, 0x8A72, 0x5225, 0x932F,
                0x806F, 0x96E3, 0x9593, 0x99AC, 0x9B54, 0x528D, 0x6230, 0x9B25, 0x8077, 0x696D,
                0x7DF4, 0x7FD2, 0x611B, 0x6A02, 0x5EE3, 0x5834, 0x5546, 0x5E97, 0x7BC0, 0x8CC7,
                0x6E96, 0x78BA, 0x8A8D, 0x9078, 0x64C7, 0x6C7A, 0x5B9A, 0x9700, 0x8981, 0x9080
            };
            return kTrad.find(cp) != kTrad.end();
        }

        bool isSimplifiedOnlyHan(uint32_t cp) {
            static const std::unordered_set<uint32_t> kSimp = {
                0x8FD9, 0x4E2A, 0x4EEC, 0x6765, 0x8BF4, 0x65F6, 0x56FD, 0x5B66, 0x4F1A, 0x5BF9,
                0x53D1, 0x5F00, 0x5173, 0x8FD8, 0x70B9, 0x957F, 0x7535, 0x8F66, 0x4E1C, 0x4E3A,
                0x4ECE, 0x73B0, 0x7ECF, 0x8FDB, 0x8FC7, 0x79CD, 0x52A8, 0x52A1, 0x4EA7, 0x673A,
                0x5934, 0x5B9E, 0x542C, 0x89C1, 0x7ED9, 0x8BA9, 0x8BF7, 0x8C22, 0x4E70, 0x5356,
                0x94B1, 0x961F, 0x7EC4, 0x7EA7, 0x88C5, 0x5907, 0x5E08, 0x5E2E, 0x5417, 0x4E48,
                0x91CC, 0x89C9, 0x6B22, 0x95EE, 0x9898, 0x8BDD, 0x8BED, 0x4E66, 0x753B, 0x4F53,
                0x4E07, 0x4E0E, 0x65E0, 0x5F53, 0x540E, 0x5E94, 0x8BE5, 0x9519, 0x8054, 0x96BE,
                0x95F4, 0x9A6C, 0x5251, 0x6218, 0x6597, 0x804C, 0x4E1A, 0x7EC3, 0x4E60, 0x7231,
                0x4E50, 0x5E7F, 0x573A, 0x8282, 0x8D44, 0x51C6, 0x786E, 0x8BA4, 0x9009, 0x62E9
            };
            return kSimp.find(cp) != kSimp.end();
        }

        std::string truncateUtf8(const std::string& s, size_t maxBytes) {
            if (s.size() <= maxBytes) {
                return s;
            }
            size_t len = maxBytes;
            while (len > 0 && (static_cast<unsigned char>(s[len]) & 0xC0) == 0x80) {
                --len;
            }
            return s.substr(0, len);
        }

        std::string urlEncodeUtf8(const std::string& s) {
            static constexpr char kHex[] = "0123456789ABCDEF";
            std::string out;
            out.reserve(s.size() * 3);
            for (unsigned char c : s) {
                if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
                    (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.' || c == '~') {
                    out.push_back(static_cast<char>(c));
                }
                else {
                    out.push_back('%');
                    out.push_back(kHex[(c >> 4) & 0xF]);
                    out.push_back(kHex[c & 0xF]);
                }
            }
            return out;
        }

        std::string normalizeForCompare(const std::string& s) {
            std::string out;
            out.reserve(s.size());
            for (unsigned char c : s) {
                if (c >= 0x80) {
                    out.push_back(static_cast<char>(c));
                }
                else if (std::isalnum(c)) {
                    out.push_back(static_cast<char>(std::tolower(c)));
                }
            }
            return out;
        }

        bool isCommonGamingToken(const std::string& trimmed) {
            if (trimmed.size() > 12) return false;
            for (unsigned char c : trimmed) {
                if (c >= 0x80) return false;
            }
            std::string core = toLowerAscii(trimmed);
            while (!core.empty() && (core.back() == '!' || core.back() == '?' || core.back() == '.' || core.back() == '~')) {
                core.pop_back();
            }
            if (core.empty() || core.size() == 1) return true;
            if (core.size() == 3 && core[0] == 'c' && core[1] == 'h' && std::isdigit(static_cast<unsigned char>(core[2]))) {
                return true;
            }
            static const std::unordered_set<std::string> kSlang = {
                "gg", "ggs", "ty", "tyvm", "tysm", "thx", "np", "yw", "ok", "okay", "kk",
                "lol", "lmao", "lmfao", "rofl", "xd", "brb", "afk", "wb", "gz", "gratz",
                "grats", "hi", "hey", "yo", "sup", "bye", "cya", "bb", "gn", "gm",
                "yes", "no", "yep", "nope", "nah", "yea", "yeah", "idk", "nvm", "mb",
                "rip", "oof", "omg", "wtf", "wth", "rdy", "ready", "inv", "lf", "lfp",
                "lfm", "wtb", "wts", "wtt", "pc", "sm", "hm", "adv", "int", "basic",
                "elite", "s>", "b>", "t>", "s/", "b/", "t/", "gl", "hf", "glhf"
            };
            return kSlang.find(core) != kSlang.end();
        }

        bool readHttpResponse(HINTERNET hRequest, DWORD& outStatusCode, std::string& outBody) {
            outStatusCode = 0;
            outBody.clear();

            DWORD statusSize = sizeof(outStatusCode);
            if (!WinHttpQueryHeaders(hRequest, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                WINHTTP_HEADER_NAME_BY_INDEX, &outStatusCode, &statusSize, WINHTTP_NO_HEADER_INDEX)) {
                return false;
            }

            DWORD available = 0;
            while (WinHttpQueryDataAvailable(hRequest, &available) && available > 0) {
                if (outBody.size() + available > 256 * 1024) {
                    return false;
                }
                size_t prevSize = outBody.size();
                outBody.resize(prevSize + available);
                DWORD downloaded = 0;
                if (!WinHttpReadData(hRequest, outBody.data() + prevSize, available, &downloaded)) {
                    return false;
                }
                outBody.resize(prevSize + downloaded);
                if (downloaded == 0) break;
            }
            return true;
        }

        struct ParsedUrl {
            bool isHttps = false;
            std::wstring host;
            INTERNET_PORT port = 80;
            std::wstring path;
        };

        bool parseHttpUrl(const std::string& rawUrl, ParsedUrl& out) {
            std::wstring wurl = widen(trimAscii(rawUrl));
            if (wurl.empty()) return false;

            URL_COMPONENTS uc{};
            uc.dwStructSize = sizeof(uc);
            wchar_t hostBuf[256]{};
            wchar_t pathBuf[1024]{};
            uc.lpszHostName = hostBuf;
            uc.dwHostNameLength = static_cast<DWORD>(std::size(hostBuf));
            uc.lpszUrlPath = pathBuf;
            uc.dwUrlPathLength = static_cast<DWORD>(std::size(pathBuf));

            if (!WinHttpCrackUrl(wurl.c_str(), static_cast<DWORD>(wurl.size()), 0, &uc)) {
                return false;
            }
            if (uc.nScheme != INTERNET_SCHEME_HTTP && uc.nScheme != INTERNET_SCHEME_HTTPS) {
                return false;
            }
            out.isHttps = (uc.nScheme == INTERNET_SCHEME_HTTPS);
            out.host = std::wstring(uc.lpszHostName, uc.dwHostNameLength);
            out.port = uc.nPort;
            out.path = (uc.dwUrlPathLength > 0) ? std::wstring(uc.lpszUrlPath, uc.dwUrlPathLength) : L"/";
            return !out.host.empty();
        }

        // Cleans up common LLM formatting quirks across open models (Qwen, Gemma, Llama, Mistral, DeepSeek):
        //   - <think> / <thought> / <reasoning> blocks
        //   - Surrounding markdown code fences (```...```) and **bold** wrappers
        //   - Embedded newlines collapsed to spaces for single-line Mabinogi chat bubbles
        //   - Leading chatty labels ("Translation: ", "Translated text: ", etc.)
        //   - Accidental wrapping quotes ("..." or '...')
        std::string sanitizeLocalAiOutput(std::string tr) {
            tr = trimAscii(tr);

            // 1. Strip reasoning tag blocks (case-insensitive)
            static constexpr const char* kReasonTags[] = { "THINK", "THOUGHT", "REASONING" };
            for (const char* tag : kReasonTags) {
                std::string openNeedle = std::string("<") + tag + ">";
                std::string closeNeedle = std::string("</") + tag + ">";
                for (;;) {
                    std::string upper = toUpperAscii(tr);
                    size_t openPos = upper.find(openNeedle);
                    if (openPos == std::string::npos) break;
                    size_t closePos = upper.find(closeNeedle, openPos + openNeedle.size());
                    if (closePos == std::string::npos) {
                        tr.erase(openPos);
                        break;
                    }
                    tr.erase(openPos, (closePos + closeNeedle.size()) - openPos);
                }
            }
            tr = trimAscii(tr);

            // 2. Strip surrounding markdown code fence (```[lang]\n...\n```)
            if (tr.size() >= 6 && tr.compare(0, 3, "```") == 0) {
                size_t closeFence = tr.rfind("```");
                if (closeFence != std::string::npos && closeFence > 2) {
                    size_t contentStart = 3;
                    size_t nl = tr.find('\n', 3);
                    if (nl != std::string::npos && nl < closeFence) {
                        contentStart = nl + 1;
                    }
                    tr = trimAscii(tr.substr(contentStart, closeFence - contentStart));
                }
            }

            // 3. Collapse embedded CR/LF newlines into single spaces for Mabinogi chat bubbles
            {
                std::string flat;
                flat.reserve(tr.size());
                bool lastWasSpace = false;
                for (unsigned char c : tr) {
                    if (c == '\r' || c == '\n' || c == '\t') {
                        if (!flat.empty() && !lastWasSpace) {
                            flat.push_back(' ');
                            lastWasSpace = true;
                        }
                    }
                    else {
                        flat.push_back(static_cast<char>(c));
                        lastWasSpace = (c == ' ');
                    }
                }
                tr = trimAscii(flat);
            }

            // 4. Strip leading chatty label prefixes (only if non-empty text remains)
            static constexpr const char* kPrefixes[] = {
                "TRANSLATION:", "TRANSLATED TEXT:", "TRANSLATED:",
                "OUTPUT:", "ENGLISH:", "KOREAN:", "JAPANESE:", "CHINESE:"
            };
            {
                std::string upper = toUpperAscii(tr);
                for (const char* pfx : kPrefixes) {
                    size_t pfxLen = std::strlen(pfx);
                    if (upper.size() > pfxLen && upper.compare(0, pfxLen, pfx) == 0) {
                        std::string rest = trimAscii(tr.substr(pfxLen));
                        if (!rest.empty()) {
                            tr = std::move(rest);
                        }
                        break;
                    }
                }
            }

            // 5. Strip outer **bold** and wrapping "..." / '...' quotes (up to 2 passes, e.g. **"Hi"**)
            for (int pass = 0; pass < 2; ++pass) {
                if (tr.size() >= 4 && tr.compare(0, 2, "**") == 0 && tr.compare(tr.size() - 2, 2, "**") == 0) {
                    tr = trimAscii(tr.substr(2, tr.size() - 4));
                }
                if (tr.size() >= 2 &&
                    ((tr.front() == '"' && tr.back() == '"') ||
                     (tr.front() == '\'' && tr.back() == '\''))) {
                    tr = trimAscii(tr.substr(1, tr.size() - 2));
                }
            }

            return tr;
        }
    }

    ChatTranslator::ChatTranslator() {
        m_hasSend = false;
        m_hasRecv = true;
        m_isEnabled = false;

        copyToBuf(m_localAiUrlBuf, sizeof(m_localAiUrlBuf), "http://127.0.0.1:11434/v1/chat/completions");
        copyToBuf(m_localAiModelBuf, sizeof(m_localAiModelBuf), "qwen2.5:3b");
        copyToBuf(m_libreUrlBuf, sizeof(m_libreUrlBuf), "http://127.0.0.1:5000/translate");

        // Game-server incoming chat opcodes (handled via MabiMessageHook + CVirtualMachine::Post).
        // Messenger-server chat opcodes (50026 Friend Chat, 50031/50065 Guild Chat) are handled via
        // our CMessengerClient::OnReceive hook so async replays deliver straight back to CMessengerClient.
        m_op.push_back(21100); // Normal Say / Local
        m_op.push_back(21107); // Whisper
        m_op.push_back(21109); // Global / Beginner
        m_op.push_back(36520); // Party

        g_chatTranslator = this;
        installMessengerHook();

        m_worker = std::thread(&ChatTranslator::workerLoop, this);
    }

    ChatTranslator::~ChatTranslator() {
        m_stopping.store(true);
        m_queueCv.notify_all();
        if (m_worker.joinable()) {
            m_worker.join();
        }
        m_messengerDtorHook.reset();
        m_messengerRecvHook.reset();
        if (g_chatTranslator == this) {
            g_chatTranslator = nullptr;
        }
    }

    void ChatTranslator::installMessengerHook() {
        // pleione::CMessengerClient::OnReceive(const void* buf, unsigned long size)
        auto addr = scan("Pleione.dll",
            "6A 0C B8 ? ? ? ? E8 ? ? ? ? 8B F1 8D 4D E8 FF 15 ? ? ? ? FF 75 0C 83 65 FC 00 "
            "FF 75 08 8D 4D E8 FF 15 ? ? ? ? 84 C0 74 0B 8B 06 8D 4D E8 51 8B CE FF 50 20");
        if (!addr) {
            log("[ChatTranslator] Failed to find CMessengerClient::OnReceive; Friend/Guild chat translation unavailable.");
            return;
        }
        m_messengerRecvHook = std::make_unique<FunctionHook>(*addr, reinterpret_cast<uintptr_t>(&hookedMessengerReceive));
        if (!m_messengerRecvHook->isValid()) {
            log("[ChatTranslator] Failed to hook CMessengerClient::OnReceive at %p.", (void*)*addr);
            m_messengerRecvHook.reset();
        }
        else {
            log("[ChatTranslator] Hooked CMessengerClient::OnReceive at %p.", (void*)*addr);
        }
    }

    void ChatTranslator::ensureMessengerDtorHook(void* clientSelf) {
        if (m_messengerDtorHook || clientSelf == nullptr) {
            return;
        }
        auto* vtable = *reinterpret_cast<uintptr_t**>(clientSelf);
        if (vtable == nullptr || vtable[0] == 0) {
            return;
        }
        auto hook = std::make_unique<FunctionHook>(vtable[0], reinterpret_cast<uintptr_t>(&hookedMessengerDtor));
        if (hook->isValid()) {
            m_messengerDtorHook = std::move(hook);
        }
    }

    void* ChatTranslator::onMessengerDestroyed(void* clientSelf, unsigned int flags) {
        if (m_activeMessengerClient == clientSelf) {
            m_activeMessengerClient = nullptr;
            std::lock_guard<std::mutex> lock(m_messengerReplayMutex);
            m_messengerReplayQueue.clear();
        }
        if (m_messengerDtorHook) {
            auto orig = reinterpret_cast<MessengerDtorFn>(m_messengerDtorHook->getOriginal());
            if (orig) {
                return orig(clientSelf, flags);
            }
        }
        return clientSelf;
    }

    void ChatTranslator::onConfigLoad(const Config& cfg) {
        loadDiskCache();
        m_isEnabled = cfg.get<bool>("ChatTranslator.Enabled").value_or(false);
        m_targetLangIndex = cfg.get<int>("ChatTranslator.TargetLanguage").value_or(0);
        if (m_targetLangIndex < 0 || m_targetLangIndex >= kLanguageCount) {
            m_targetLangIndex = 0;
        }
        m_providerIndex = cfg.get<int>("ChatTranslator.Provider").value_or(0);
        if (m_providerIndex < 0 || m_providerIndex > 5) {
            m_providerIndex = 0;
        }
        m_translateNormal = cfg.get<bool>("ChatTranslator.Normal").value_or(true);
        m_translateParty = cfg.get<bool>("ChatTranslator.Party").value_or(true);
        m_translateGuild = cfg.get<bool>("ChatTranslator.Guild").value_or(true);
        m_translateWhisper = cfg.get<bool>("ChatTranslator.Whisper").value_or(true);
        m_translateFriend = cfg.get<bool>("ChatTranslator.Friend").value_or(true);
        m_translateGlobal = cfg.get<bool>("ChatTranslator.Global").value_or(true);
        m_srcKorean = cfg.get<bool>("ChatTranslator.SrcKorean").value_or(true);
        m_srcJapanese = cfg.get<bool>("ChatTranslator.SrcJapanese").value_or(true);
        m_srcChineseSimp = cfg.get<bool>("ChatTranslator.SrcChineseSimp").value_or(true);
        m_srcChineseTrad = cfg.get<bool>("ChatTranslator.SrcChineseTrad").value_or(true);
        m_srcEnglish = cfg.get<bool>("ChatTranslator.SrcEnglish").value_or(true);
        m_skipOwnMessages = cfg.get<bool>("ChatTranslator.SkipOwn").value_or(true);
        m_showLangTag = cfg.get<bool>("ChatTranslator.ShowLangTag").value_or(true);
        m_keepOriginal = cfg.get<bool>("ChatTranslator.KeepOriginal").value_or(false);

        copyToBuf(m_deeplKeyBuf, sizeof(m_deeplKeyBuf),
            cfg.get("ChatTranslator.DeepLKey").value_or(""));
        copyToBuf(m_localAiUrlBuf, sizeof(m_localAiUrlBuf),
            cfg.get("ChatTranslator.LocalAiUrl").value_or("http://127.0.0.1:11434/v1/chat/completions"));
        copyToBuf(m_localAiModelBuf, sizeof(m_localAiModelBuf),
            cfg.get("ChatTranslator.LocalAiModel").value_or("qwen2.5:3b"));
        copyToBuf(m_localAiKeyBuf, sizeof(m_localAiKeyBuf),
            cfg.get("ChatTranslator.LocalAiKey").value_or(""));
        copyToBuf(m_libreUrlBuf, sizeof(m_libreUrlBuf),
            cfg.get("ChatTranslator.LibreUrl").value_or("http://127.0.0.1:5000/translate"));
        copyToBuf(m_libreKeyBuf, sizeof(m_libreKeyBuf),
            cfg.get("ChatTranslator.LibreKey").value_or(""));
    }

    void ChatTranslator::onConfigSave(Config& cfg) {
        cfg.set<bool>("ChatTranslator.Enabled", m_isEnabled);
        cfg.set<int>("ChatTranslator.TargetLanguage", m_targetLangIndex);
        cfg.set<int>("ChatTranslator.Provider", m_providerIndex);
        cfg.set<bool>("ChatTranslator.Normal", m_translateNormal);
        cfg.set<bool>("ChatTranslator.Party", m_translateParty);
        cfg.set<bool>("ChatTranslator.Guild", m_translateGuild);
        cfg.set<bool>("ChatTranslator.Whisper", m_translateWhisper);
        cfg.set<bool>("ChatTranslator.Friend", m_translateFriend);
        cfg.set<bool>("ChatTranslator.Global", m_translateGlobal);
        cfg.set<bool>("ChatTranslator.SrcKorean", m_srcKorean);
        cfg.set<bool>("ChatTranslator.SrcJapanese", m_srcJapanese);
        cfg.set<bool>("ChatTranslator.SrcChineseSimp", m_srcChineseSimp);
        cfg.set<bool>("ChatTranslator.SrcChineseTrad", m_srcChineseTrad);
        cfg.set<bool>("ChatTranslator.SrcEnglish", m_srcEnglish);
        cfg.set<bool>("ChatTranslator.SkipOwn", m_skipOwnMessages);
        cfg.set<bool>("ChatTranslator.ShowLangTag", m_showLangTag);
        cfg.set<bool>("ChatTranslator.KeepOriginal", m_keepOriginal);

        cfg.set("ChatTranslator.DeepLKey", std::string(m_deeplKeyBuf));
        cfg.set("ChatTranslator.LocalAiUrl", std::string(m_localAiUrlBuf));
        cfg.set("ChatTranslator.LocalAiModel", std::string(m_localAiModelBuf));
        cfg.set("ChatTranslator.LocalAiKey", std::string(m_localAiKeyBuf));
        cfg.set("ChatTranslator.LibreUrl", std::string(m_libreUrlBuf));
        cfg.set("ChatTranslator.LibreKey", std::string(m_libreKeyBuf));
    }

    void ChatTranslator::refreshLocalCharacterName() {
        auto now = std::chrono::steady_clock::now();
        if (now - m_lastLocalNameCheck < std::chrono::seconds(1)) {
            return;
        }
        m_lastLocalNameCheck = now;

        if (!g_kanan) return;
        auto* game = g_kanan->getGame();
        if (!game) return;
        auto* local = game->getLocalCharacter();
        if (!local) return;
        auto nameOpt = local->getName();
        if (!nameOpt || nameOpt->empty()) return;

        std::lock_guard<std::mutex> lock(m_localNameMutex);
        m_localCharName = *nameOpt;
    }

    void ChatTranslator::drainMessengerReplayQueue() {
        if (!m_messengerRecvHook) {
            return;
        }
        std::deque<MessengerReplay> local;
        {
            std::lock_guard<std::mutex> lock(m_messengerReplayMutex);
            if (m_messengerReplayQueue.empty()) {
                return;
            }
            local.swap(m_messengerReplayQueue);
        }

        auto orig = reinterpret_cast<MessengerRecvFn>(m_messengerRecvHook->getOriginal());
        if (!orig) {
            return;
        }

        for (auto& item : local) {
            if (item.clientSelf == nullptr || item.clientSelf != m_activeMessengerClient || item.packet.empty()) {
                continue;
            }
            // Verify CMessengerClient is still connected (state at +0x24 != 1 disconnected)
            if (*reinterpret_cast<const uint32_t*>(reinterpret_cast<const uint8_t*>(item.clientSelf) + 0x24) == 1) {
                continue;
            }
            m_inMessengerReplay = true;
            orig(item.clientSelf, item.packet.data(), static_cast<unsigned long>(item.packet.size()));
            m_inMessengerReplay = false;
        }
    }

    bool ChatTranslator::onWindow() {
        // No floating overlay UI — drain Messenger replays & keep local char name fresh on the main thread.
        drainMessengerReplayQueue();
        if (m_isEnabled && m_skipOwnMessages) {
            refreshLocalCharacterName();
        }
        return false;
    }

    void ChatTranslator::onUI() {
        if (!ImGui::TreeNode(getName().c_str())) {
            return;
        }

        ImGui::TextWrapped(
            "Automatically translates incoming player messages between English, Korean, Japanese, and Chinese "
            "before MabiPro displays them in chat and speech bubbles. Messages already in your target language "
            "are skipped locally with 0ms delay and 0 network requests.");
        ImGui::Spacing();

        ImGui::Checkbox("Enable Chat Translator", &m_isEnabled);

        if (ImGui::BeginCombo("Target Language", kLanguages[m_targetLangIndex].label)) {
            for (int i = 0; i < kLanguageCount; ++i) {
                bool selected = (i == m_targetLangIndex);
                if (ImGui::Selectable(kLanguages[i].label, selected)) {
                    if (m_targetLangIndex != i) {
                        m_targetLangIndex = i;
                        clearCache();
                    }
                }
                if (selected) {
                    ImGui::SetItemDefaultFocus();
                }
            }
            ImGui::EndCombo();
        }

        if (ImGui::BeginCombo("Provider", kProviderLabels[m_providerIndex])) {
            for (int i = 0; i < 6; ++i) {
                bool selected = (i == m_providerIndex);
                if (ImGui::Selectable(kProviderLabels[i], selected)) {
                    m_providerIndex = i;
                }
                if (selected) {
                    ImGui::SetItemDefaultFocus();
                }
            }
            ImGui::EndCombo();
        }

        const auto prov = static_cast<Provider>(m_providerIndex);
        if (prov == Provider::DeepL) {
            ImGui::InputText("DeepL API Key", m_deeplKeyBuf, sizeof(m_deeplKeyBuf), ImGuiInputTextFlags_Password);
            ImGui::TextDisabled("Supports both DeepL Free (:fx) and Pro keys.");
        }
        else if (prov == Provider::LocalAI) {
            if (!m_localAiModelsQueriedOnce) {
                m_localAiModelsQueriedOnce = true;
                requestLocalAiModelRefresh();
            }

            ImGui::InputText("Endpoint URL", m_localAiUrlBuf, sizeof(m_localAiUrlBuf));

            // Discovered models dropdown (Ollama /api/tags + /api/ps, or OpenAI /v1/models) + Refresh button
            std::vector<LocalAiModelInfo> modelsCopy;
            std::string modelsStatus;
            {
                std::lock_guard<std::mutex> lock(m_modelsMutex);
                modelsCopy = m_localAiModels;
                modelsStatus = m_localAiModelsStatus;
            }
            const bool isLoading = m_localAiModelsLoading.load();
            if (!modelsCopy.empty()) {
                std::string curModel = trimAscii(m_localAiModelBuf);
                if (curModel.empty()) {
                    copyToBuf(m_localAiModelBuf, sizeof(m_localAiModelBuf), modelsCopy[0].name);
                    curModel = modelsCopy[0].name;
                }
                std::string comboPreview = m_localAiCustomModel
                    ? (curModel.empty() ? "Custom..." : ("Custom: " + curModel))
                    : curModel;
                for (const auto& mi : modelsCopy) {
                    if (!m_localAiCustomModel && mi.name == curModel) {
                        comboPreview = mi.loaded ? (mi.name + " [Loaded]") : mi.name;
                        break;
                    }
                }

                if (ImGui::BeginCombo("Model", comboPreview.c_str())) {
                    for (const auto& mi : modelsCopy) {
                        std::string itemLabel = mi.loaded ? (mi.name + " [Loaded]") : mi.name;
                        bool selected = (!m_localAiCustomModel && mi.name == curModel);
                        if (ImGui::Selectable(itemLabel.c_str(), selected)) {
                            m_localAiCustomModel = false;
                            copyToBuf(m_localAiModelBuf, sizeof(m_localAiModelBuf), mi.name);
                        }
                        if (selected) {
                            ImGui::SetItemDefaultFocus();
                        }
                    }
                    ImGui::Separator();
                    if (ImGui::Selectable("Custom...", m_localAiCustomModel)) {
                        m_localAiCustomModel = true;
                    }
                    ImGui::EndCombo();
                }

                if (m_localAiCustomModel) {
                    ImGui::InputText("Custom Model Name", m_localAiModelBuf, sizeof(m_localAiModelBuf));
                }
            }
            else {
                ImGui::InputText("Model Name", m_localAiModelBuf, sizeof(m_localAiModelBuf));
            }

            if (ImGui::Button(isLoading ? "Scanning..." : "Refresh Models") && !isLoading) {
                requestLocalAiModelRefresh();
            }
            if (!modelsStatus.empty()) {
                ImGui::SameLine();
                ImGui::TextDisabled("%s", modelsStatus.c_str());
            }

            ImGui::InputText("API Key (optional)", m_localAiKeyBuf, sizeof(m_localAiKeyBuf), ImGuiInputTextFlags_Password);
            ImGui::TextDisabled("OpenAI-compatible endpoint (Ollama, LM Studio, llama-server, etc.).");
        }
        else if (prov == Provider::LibreTranslate) {
            ImGui::InputText("LibreTranslate URL", m_libreUrlBuf, sizeof(m_libreUrlBuf));
            ImGui::InputText("API Key (optional)", m_libreKeyBuf, sizeof(m_libreKeyBuf), ImGuiInputTextFlags_Password);
        }

        ImGui::Spacing();
        ImGui::TextUnformatted("Channels:");
        ImGui::Checkbox("Normal / Local", &m_translateNormal);
        ImGui::SameLine();
        ImGui::Checkbox("Party", &m_translateParty);
        ImGui::SameLine();
        ImGui::Checkbox("Guild", &m_translateGuild);
        ImGui::Checkbox("Whisper", &m_translateWhisper);
        ImGui::SameLine();
        ImGui::Checkbox("Friend Chat", &m_translateFriend);
        ImGui::SameLine();
        ImGui::Checkbox("Global / Beginner", &m_translateGlobal);

        ImGui::Spacing();
        ImGui::TextUnformatted("Translate From (Mabinogi Regions):");
        ImGui::Checkbox("Korean (KR)", &m_srcKorean);
        ImGui::SameLine();
        ImGui::Checkbox("Japanese (JP)", &m_srcJapanese);
        ImGui::Checkbox("Chinese Simplified (CN)", &m_srcChineseSimp);
        ImGui::SameLine();
        ImGui::Checkbox("Chinese Traditional (TW/HK)", &m_srcChineseTrad);
        if (m_targetLangIndex != 0) {
            ImGui::Checkbox("English (NA/EU)", &m_srcEnglish);
        }

        ImGui::Spacing();
        ImGui::TextUnformatted("Options:");
        ImGui::Checkbox("Show language tag (e.g. [KR], [JP], [CN], [TW])", &m_showLangTag);
        ImGui::Checkbox("Keep original text in parentheses", &m_keepOriginal);
        ImGui::Checkbox("Skip my own messages", &m_skipOwnMessages);

        ImGui::Spacing();
        if (ImGui::Button("Test Translation")) {
            PendingJob job{};
            job.isTest = true;
            const std::string targetCode = kLanguages[m_targetLangIndex].code;
            if (targetCode == "en") {
                job.sourceLang = "ko";
                // "하이요! 같이 던전 갈까요?" (tests Korean chat slang + MMO phrasing)
                job.originalText = "\xED\x95\x98\xEC\x9D\xB4\xEC\x9A\x94! \xEA\xB0\x99\xEC\x9D\xB4 \xEB\x8D\x98\xEC\xA0\x84 \xEA\xB0\x88\xEA\xB9\x8C\xEC\x9A\x94?";
            }
            else {
                job.sourceLang = "en";
                job.originalText = "Hey everyone! Want to run a dungeon together?";
            }
            job.targetLang = targetCode;
            job.showLangTag = m_showLangTag;
            job.keepOriginal = m_keepOriginal;
            job.provider = prov;
            job.deeplKey = m_deeplKeyBuf;
            job.localAiUrl = m_localAiUrlBuf;
            job.localAiModel = m_localAiModelBuf;
            job.localAiKey = m_localAiKeyBuf;
            job.libreUrl = m_libreUrlBuf;
            job.libreKey = m_libreKeyBuf;
            {
                std::lock_guard<std::mutex> lock(m_statusMutex);
                m_testResult = "Testing...";
            }
            {
                std::lock_guard<std::mutex> lock(m_queueMutex);
                m_jobs.push_back(std::move(job));
            }
            m_queueCv.notify_one();
        }
        ImGui::SameLine();
        if (ImGui::Button("Clear Cache")) {
            clearCache();
        }

        size_t cacheSize = 0;
        {
            std::lock_guard<std::mutex> lock(m_cacheMutex);
            cacheSize = m_cacheList.size();
        }

        std::string statusCopy;
        std::string testCopy;
        {
            std::lock_guard<std::mutex> lock(m_statusMutex);
            statusCopy = m_lastStatus;
            testCopy = m_testResult;
        }

        ImGui::TextDisabled("Status: %s | Translated: %u | Cached: %u | Errors: %u",
            statusCopy.c_str(), m_translatedCount.load(), static_cast<unsigned>(cacheSize), m_errorCount.load());
        if (!testCopy.empty()) {
            ImGui::TextWrapped("Test: %s", testCopy.c_str());
        }

        ImGui::TreePop();
    }

    std::string ChatTranslator::detectSourceLanguage(const std::string& utf8Text, const std::string& targetLang) const {
        auto cps = decodeUtf8(utf8Text);
        int hangul = 0;
        int kana = 0;
        int han = 0;
        int tradHits = 0;
        int simpHits = 0;
        int latin = 0;

        for (uint32_t cp : cps) {
            if (isHangul(cp)) {
                ++hangul;
            }
            else if (isKana(cp)) {
                ++kana;
            }
            else if (isHan(cp)) {
                ++han;
                if (isTraditionalOnlyHan(cp)) ++tradHits;
                if (isSimplifiedOnlyHan(cp)) ++simpHits;
            }
            else if ((cp >= 'A' && cp <= 'Z') || (cp >= 'a' && cp <= 'z')) {
                ++latin;
            }
        }

        std::string cjkLang;
        if (hangul > 0 && hangul >= kana) {
            cjkLang = "ko";
        }
        else if (kana > 0) {
            cjkLang = "ja";
        }
        else if (han > 0) {
            cjkLang = (tradHits > simpHits) ? "zh-TW" : "zh-CN";
        }

        if (!cjkLang.empty()) {
            // If the player targets this CJK language (e.g. Korean) and someone writes a
            // predominantly English line with a tiny CJK laugh/tag (e.g. "thanks for the run ㅎㅎ"),
            // still translate the English part instead of skipping the message.
            const int cjkCount = hangul + kana + han;
            if (cjkLang == targetLang && targetLang != "en" && latin >= 6 && latin > cjkCount * 2) {
                return "en";
            }
            return cjkLang;
        }

        if (latin > 0) return "en";
        return {};
    }

    bool ChatTranslator::isSourceLanguageEnabled(const std::string& langCode) const {
        if (langCode == "ko") return m_srcKorean;
        if (langCode == "ja") return m_srcJapanese;
        if (langCode == "zh-CN") return m_srcChineseSimp;
        if (langCode == "zh-TW") return m_srcChineseTrad;
        if (langCode == "en") return m_srcEnglish;
        return false;
    }

    bool ChatTranslator::shouldSkipText(const std::string& utf8Text) const {
        auto trimmed = trimAscii(utf8Text);
        if (trimmed.empty()) return true;
        char first = trimmed[0];
        if (first == '/' || first == '.' || first == '>') return true;
        if (isCommonGamingToken(trimmed)) return true;
        for (const char* emote : kEmotes) {
            if (trimmed == emote) return true;
        }
        return false;
    }

    std::string ChatTranslator::formatTranslatedText(const std::string& sourceLang,
        const std::string& translated, const std::string& original,
        bool showLangTag, bool keepOriginal) const
    {
        std::string out;
        if (showLangTag && !sourceLang.empty()) {
            out += "[";
            out += tagForLangCode(sourceLang);
            out += "] ";
        }
        out += translated;
        if (keepOriginal && !original.empty()) {
            out += " (" + original + ")";
        }
        return truncateUtf8(out, kMaxChatUtf8Bytes);
    }

    bool ChatTranslator::lookupCache(const std::string& key, CacheEntry& out) {
        std::lock_guard<std::mutex> lock(m_cacheMutex);
        auto it = m_cacheMap.find(key);
        if (it == m_cacheMap.end()) return false;
        m_cacheList.splice(m_cacheList.begin(), m_cacheList, it->second);
        out = it->second->second;
        return true;
    }

    void ChatTranslator::storeCache(const std::string& key, const CacheEntry& entry) {
        std::lock_guard<std::mutex> lock(m_cacheMutex);
        auto it = m_cacheMap.find(key);
        if (it != m_cacheMap.end()) {
            it->second->second = entry;
            m_cacheList.splice(m_cacheList.begin(), m_cacheList, it->second);
            m_dirtyCacheWrites.fetch_add(1);
            return;
        }
        m_cacheList.emplace_front(key, entry);
        m_cacheMap[key] = m_cacheList.begin();
        if (m_cacheList.size() > MAX_CACHE_ENTRIES) {
            auto last = std::prev(m_cacheList.end());
            m_cacheMap.erase(last->first);
            m_cacheList.erase(last);
        }
        m_dirtyCacheWrites.fetch_add(1);
    }

    std::wstring ChatTranslator::getCacheFilePath() const {
        std::filesystem::path baseDir;
        if (g_kanan) {
            baseDir = std::filesystem::path(widen(g_kanan->getPath()));
        }
        else {
            wchar_t exeBuf[MAX_PATH]{};
            GetModuleFileNameW(nullptr, exeBuf, MAX_PATH);
            baseDir = std::filesystem::path(exeBuf).parent_path();
        }
        return (baseDir / L"KananChatTranslateCache.json").wstring();
    }

    void ChatTranslator::loadDiskCache() {
        {
            std::lock_guard<std::mutex> lock(m_cacheMutex);
            if (m_cacheLoaded) return;
            m_cacheLoaded = true;
        }

        std::error_code ec;
        std::filesystem::path path(getCacheFilePath());
        if (!std::filesystem::exists(path, ec)) {
            return;
        }

        try {
            std::ifstream ifs(path, std::ios::binary);
            if (!ifs) return;
            json root = json::parse(ifs);
            if (!root.is_object() || root.count("entries") == 0 || !root["entries"].is_array()) {
                return;
            }
            const auto& entries = root["entries"];
            std::lock_guard<std::mutex> lock(m_cacheMutex);
            for (const auto& item : entries) {
                if (m_cacheList.size() >= MAX_CACHE_ENTRIES) break;
                if (!item.is_object() || item.count("k") == 0 || !item["k"].is_string()) continue;
                std::string key = item["k"].get<std::string>();
                if (m_cacheMap.find(key) != m_cacheMap.end()) continue;

                CacheEntry ce{};
                if (item.count("s") != 0 && item["s"].is_string()) ce.sourceLang = item["s"].get<std::string>();
                if (item.count("t") != 0 && item["t"].is_string()) ce.translatedText = item["t"].get<std::string>();
                if (item.count("u") != 0 && item["u"].is_boolean()) ce.unchanged = item["u"].get<bool>();
                if (!ce.unchanged && ce.translatedText.empty()) continue;

                m_cacheList.emplace_back(key, std::move(ce));
                m_cacheMap[key] = std::prev(m_cacheList.end());
            }
        }
        catch (...) {
            // Corrupt cache file: ignore safely and rebuild cleanly
        }
    }

    void ChatTranslator::saveDiskCache(bool force) {
        auto now = std::chrono::steady_clock::now();
        uint32_t dirty = m_dirtyCacheWrites.load();
        if (!force) {
            if (dirty == 0) return;
            bool enoughWrites = (dirty >= 8);
            bool enoughTime = (m_lastCacheSave.time_since_epoch().count() == 0 ||
                now - m_lastCacheSave >= std::chrono::seconds(30));
            if (!enoughWrites && !enoughTime) return;
        }

        std::vector<std::pair<std::string, CacheEntry>> snapshot;
        {
            std::lock_guard<std::mutex> lock(m_cacheMutex);
            snapshot.reserve(m_cacheList.size());
            for (const auto& kv : m_cacheList) {
                snapshot.push_back(kv);
            }
        }
        m_dirtyCacheWrites.store(0);
        m_lastCacheSave = now;

        try {
            json arr = json::array();
            for (const auto& kv : snapshot) {
                arr.push_back(json{
                    {"k", kv.first},
                    {"s", kv.second.sourceLang},
                    {"t", kv.second.translatedText},
                    {"u", kv.second.unchanged}
                });
            }
            json root{ {"version", 1}, {"entries", std::move(arr)} };
            std::string serialized = root.dump();

            std::filesystem::path path(getCacheFilePath());
            std::filesystem::path tmp = path;
            tmp += L".tmp";
            {
                std::ofstream ofs(tmp, std::ios::binary | std::ios::trunc);
                if (!ofs) return;
                ofs.write(serialized.data(), static_cast<std::streamsize>(serialized.size()));
                if (!ofs.good()) return;
            }
            std::error_code ec;
            std::filesystem::rename(tmp, path, ec);
            if (ec) {
                std::filesystem::remove(path, ec);
                ec.clear();
                std::filesystem::rename(tmp, path, ec);
                if (ec) std::filesystem::remove(tmp, ec);
            }
        }
        catch (...) {}
    }

    void ChatTranslator::clearCache() {
        {
            std::lock_guard<std::mutex> lock(m_cacheMutex);
            m_cacheMap.clear();
            m_cacheList.clear();
        }
        m_dirtyCacheWrites.store(0);
        std::error_code ec;
        std::filesystem::remove(std::filesystem::path(getCacheFilePath()), ec);
    }

    void ChatTranslator::enqueuePacketDelivery(std::vector<unsigned char> packet,
        bool isMessenger, void* messengerClient)
    {
        if (packet.empty()) return;
        if (isMessenger) {
            std::lock_guard<std::mutex> lock(m_messengerReplayMutex);
            m_messengerReplayQueue.push_back(MessengerReplay{ messengerClient, std::move(packet) });
        }
        else {
            MabiMessage msg{};
            msg.size = static_cast<LONG>(packet.size());
            msg.buffer = new unsigned char[packet.size()];
            std::memcpy(msg.buffer, packet.data(), packet.size());
            AddToRecvQ(msg);
        }
    }

    void ChatTranslator::enqueueOriginalReplay(const std::vector<unsigned char>& rawPacket,
        bool isMessenger, void* messengerClient)
    {
        if (rawPacket.empty()) return;
        enqueuePacketDelivery(rawPacket, isMessenger, messengerClient);
    }

    bool ChatTranslator::buildRewrittenPacket(const std::vector<unsigned char>& rawPacket,
        unsigned int textIndex, const std::string& newUtf8, std::vector<unsigned char>& outPacket)
    {
        if (rawPacket.empty()) return false;

        std::vector<unsigned char> scratch = rawPacket;
        CMabiPacket pkt;
        pkt.SetSource(scratch.data(), static_cast<int>(scratch.size()));
        if (static_cast<int>(textIndex) >= pkt.GetElementNum()) return false;
        const auto* elem = pkt.GetElement(textIndex);
        if (elem == nullptr || elem->type != T_STRING) return false;

        std::string safeText = truncateUtf8(newUtf8, kMaxChatUtf8Bytes);
        PacketData replacement{};
        replacement.type = T_STRING;
        replacement.len = static_cast<int>(safeText.size()) + 1;
        replacement.str = const_cast<char*>(safeText.c_str());
        pkt.SetElement(&replacement, textIndex);

        unsigned char* built = nullptr;
        int builtLen = pkt.BuildPacket(&built);
        if (built == nullptr || builtLen <= 0) {
            delete[] built;
            return false;
        }

        outPacket.assign(built, built + builtLen);
        delete[] built;
        return true;
    }

    void ChatTranslator::onRecv(MabiMessage mabiMessage) {
        if (!m_isEnabled || mabiMessage.buffer == nullptr || mabiMessage.size <= 12) {
            return;
        }

        CMabiPacket pkt;
        pkt.SetSource(mabiMessage.buffer, mabiMessage.size);
        const int op = pkt.GetOP();
        const int elemCount = pkt.GetElementNum();

        unsigned int textIndex = 0;
        std::string senderName;
        uint64_t senderId = 0;

        switch (op) {
        case 21100: { // Normal / Local Say
            if (!m_translateNormal || elemCount < 3) return;
            const auto* eSender = pkt.GetElement(1);
            const auto* eMsg = pkt.GetElement(2);
            if (!eSender || !eMsg || eSender->type != T_STRING || eMsg->type != T_STRING || !eSender->str || !eMsg->str) {
                return;
            }
            const auto recId = static_cast<uint64_t>(pkt.GetReciverId());
            if (recId > 4700000000000000ULL || (recId > 0x10010000000000ULL && recId < 0x10020000000000ULL)) {
                return;
            }
            if (std::strncmp(eSender->str, "<COMBAT>", 8) == 0 ||
                std::strcmp(eSender->str, "<PERSONALSHOP>") == 0 ||
                std::strcmp(eSender->str, "<PARTY>") == 0) {
                return;
            }
            senderId = recId;
            senderName = eSender->str;
            textIndex = 2;
            break;
        }
        case 21107: { // Whisper
            if (!m_translateWhisper || elemCount < 2) return;
            const auto* eSender = pkt.GetElement(0);
            const auto* eMsg = pkt.GetElement(1);
            if (!eSender || !eMsg || eSender->type != T_STRING || eMsg->type != T_STRING || !eSender->str || !eMsg->str) {
                return;
            }
            senderName = eSender->str;
            textIndex = 1;
            break;
        }
        case 21109: { // Global / Beginner
            if (!m_translateGlobal || elemCount < 2) return;
            const auto* eSender = pkt.GetElement(0);
            const auto* eMsg = pkt.GetElement(1);
            if (!eSender || !eMsg || eSender->type != T_STRING || eMsg->type != T_STRING || !eSender->str || !eMsg->str) {
                return;
            }
            senderName = eSender->str;
            textIndex = 1;
            break;
        }
        case 36520: { // Party
            if (!m_translateParty || elemCount < 2) return;
            const auto* eSenderId = pkt.GetElement(0);
            const auto* eMsg = pkt.GetElement(1);
            if (!eSenderId || !eMsg || eSenderId->type != T_LONG || eMsg->type != T_STRING || !eMsg->str) {
                return;
            }
            senderId = static_cast<uint64_t>(eSenderId->ID);
            textIndex = 1;
            break;
        }
        default:
            return;
        }

        if (m_skipOwnMessages) {
            if (g_kanan && g_kanan->characterId != 0 && senderId != 0 &&
                senderId == static_cast<uint64_t>(g_kanan->characterId)) {
                return;
            }
            if (!senderName.empty()) {
                std::lock_guard<std::mutex> lock(m_localNameMutex);
                if (!m_localCharName.empty() && _stricmp(senderName.c_str(), m_localCharName.c_str()) == 0) {
                    return;
                }
            }
        }

        const std::string originalText = pkt.GetElement(textIndex)->str;
        if (shouldSkipText(originalText)) {
            return;
        }

        // Offline, <1us script-based language detection: skips 100% of English chat when target is English!
        const std::string targetLang = kLanguages[m_targetLangIndex].code;
        const std::string sourceLang = detectSourceLanguage(originalText, targetLang);
        if (sourceLang.empty() || sourceLang == targetLang || !isSourceLanguageEnabled(sourceLang)) {
            return;
        }

        const std::string cacheKey = sourceLang + ">" + targetLang + "\n" + originalText;

        // Synchronous LRU cache hit -> rewrite in-place (or pass through unchanged) with 0ms & 0 network calls!
        CacheEntry cached{};
        if (lookupCache(cacheKey, cached)) {
            if (cached.unchanged) {
                return; // Cached "no-translation" outcome -> 0ms passthrough!
            }
            std::string formatted = formatTranslatedText(
                cached.sourceLang, cached.translatedText, originalText, m_showLangTag, m_keepOriginal);
            std::vector<unsigned char> rawCopy(mabiMessage.buffer, mabiMessage.buffer + mabiMessage.size);
            std::vector<unsigned char> rebuilt;
            if (buildRewrittenPacket(rawCopy, textIndex, formatted, rebuilt)) {
                if (static_cast<LONG>(rebuilt.size()) <= mabiMessage.size) {
                    std::memcpy(mabiMessage.buffer, rebuilt.data(), rebuilt.size());
                    if (static_cast<LONG>(rebuilt.size()) < mabiMessage.size) {
                        std::memset(mabiMessage.buffer + rebuilt.size(), 0,
                            static_cast<size_t>(mabiMessage.size) - rebuilt.size());
                    }
                }
                else {
                    std::memset(mabiMessage.buffer, 0, mabiMessage.size);
                    MabiMessage injected{};
                    injected.size = static_cast<LONG>(rebuilt.size());
                    injected.buffer = new unsigned char[rebuilt.size()];
                    std::memcpy(injected.buffer, rebuilt.data(), rebuilt.size());
                    AddToRecvQ(injected);
                }
                m_translatedCount.fetch_add(1);
            }
            return;
        }

        // Guard against extreme chat floods: pass original through untouched if worker queue is full
        {
            std::lock_guard<std::mutex> lock(m_queueMutex);
            if (m_jobs.size() >= kMaxPendingJobs) {
                return;
            }

            PendingJob job{};
            job.rawPacket.assign(mabiMessage.buffer, mabiMessage.buffer + mabiMessage.size);
            job.op = op;
            job.textElementIndex = textIndex;
            job.originalText = originalText;
            job.sourceLang = sourceLang;
            job.targetLang = targetLang;
            job.showLangTag = m_showLangTag;
            job.keepOriginal = m_keepOriginal;
            job.provider = static_cast<Provider>(m_providerIndex);
            job.deeplKey = m_deeplKeyBuf;
            job.localAiUrl = m_localAiUrlBuf;
            job.localAiModel = m_localAiModelBuf;
            job.localAiKey = m_localAiKeyBuf;
            job.libreUrl = m_libreUrlBuf;
            job.libreKey = m_libreKeyBuf;

            // Suppress untranslated packet; worker ALWAYS replays translated or unmodified original.
            std::memset(mabiMessage.buffer, 0, mabiMessage.size);
            m_jobs.push_back(std::move(job));
        }
        m_queueCv.notify_one();
    }

    bool ChatTranslator::handleMessengerReceive(void* clientSelf, const void* buf, unsigned long size) {
        auto orig = m_messengerRecvHook ? reinterpret_cast<MessengerRecvFn>(m_messengerRecvHook->getOriginal()) : nullptr;
        if (!orig) {
            return true;
        }

        if (clientSelf != nullptr) {
            m_activeMessengerClient = clientSelf;
            ensureMessengerDtorHook(clientSelf);
        }

        if (m_inMessengerReplay || !m_isEnabled || buf == nullptr || size <= 12) {
            return orig(clientSelf, buf, size);
        }

        const auto* rawBytes = static_cast<const unsigned char*>(buf);
        const unsigned long op = GetOP(rawBytes);
        if (op != 50026 && op != 50031 && op != 50065) {
            return orig(clientSelf, buf, size);
        }

        std::vector<unsigned char> rawCopy(rawBytes, rawBytes + size);
        CMabiPacket pkt;
        pkt.SetSource(rawCopy.data(), static_cast<int>(rawCopy.size()));
        const int elemCount = pkt.GetElementNum();

        unsigned int textIndex = 0;
        std::string senderName;

        if (op == 50026) { // 0xc36a: Friend Chat Window (elem[0]=U64 sessionId, elem[1]=U32 senderId, elem[2]=String text)
            if (!m_translateFriend || elemCount < 3) {
                return orig(clientSelf, buf, size);
            }
            const auto* eSenderId = pkt.GetElement(1);
            const auto* eMsg = pkt.GetElement(2);
            if (!eSenderId || !eMsg || eSenderId->type != T_INT || eMsg->type != T_STRING || !eMsg->str) {
                return orig(clientSelf, buf, size);
            }
            if (m_skipOwnMessages && clientSelf != nullptr) {
                const auto* selfUserPtr = *reinterpret_cast<const uint32_t* const*>(
                    reinterpret_cast<const uint8_t*>(clientSelf) + 0x28);
                if (selfUserPtr != nullptr && *selfUserPtr == eSenderId->int32) {
                    return orig(clientSelf, buf, size);
                }
            }
            textIndex = 2;
        }
        else { // 50031 (0xc36f) Guild Chat / 50065 (0xc391) Guild-Alliance Chat (elem[0]=String sender, elem[1]=String text)
            if (!m_translateGuild || elemCount < 2) {
                return orig(clientSelf, buf, size);
            }
            const auto* eSender = pkt.GetElement(0);
            const auto* eMsg = pkt.GetElement(1);
            if (!eSender || !eMsg || eSender->type != T_STRING || eMsg->type != T_STRING || !eSender->str || !eMsg->str) {
                return orig(clientSelf, buf, size);
            }
            senderName = eSender->str;
            if (m_skipOwnMessages && !senderName.empty()) {
                std::lock_guard<std::mutex> lock(m_localNameMutex);
                if (!m_localCharName.empty() && _stricmp(senderName.c_str(), m_localCharName.c_str()) == 0) {
                    return orig(clientSelf, buf, size);
                }
            }
            textIndex = 1;
        }

        const std::string originalText = pkt.GetElement(textIndex)->str;
        if (shouldSkipText(originalText)) {
            return orig(clientSelf, buf, size);
        }

        const std::string targetLang = kLanguages[m_targetLangIndex].code;
        const std::string sourceLang = detectSourceLanguage(originalText, targetLang);
        if (sourceLang.empty() || sourceLang == targetLang || !isSourceLanguageEnabled(sourceLang)) {
            return orig(clientSelf, buf, size);
        }

        const std::string cacheKey = sourceLang + ">" + targetLang + "\n" + originalText;
        CacheEntry cached{};
        if (lookupCache(cacheKey, cached)) {
            if (cached.unchanged) {
                return orig(clientSelf, buf, size);
            }
            std::string formatted = formatTranslatedText(
                cached.sourceLang, cached.translatedText, originalText, m_showLangTag, m_keepOriginal);
            std::vector<unsigned char> rebuilt;
            if (buildRewrittenPacket(rawCopy, textIndex, formatted, rebuilt)) {
                m_translatedCount.fetch_add(1);
                m_inMessengerReplay = true;
                bool r = orig(clientSelf, rebuilt.data(), static_cast<unsigned long>(rebuilt.size()));
                m_inMessengerReplay = false;
                return r;
            }
            return orig(clientSelf, buf, size);
        }

        {
            std::lock_guard<std::mutex> lock(m_queueMutex);
            if (m_jobs.size() >= kMaxPendingJobs) {
                return orig(clientSelf, buf, size);
            }

            PendingJob job{};
            job.isMessenger = true;
            job.messengerClient = clientSelf;
            job.rawPacket = std::move(rawCopy);
            job.op = static_cast<int>(op);
            job.textElementIndex = textIndex;
            job.originalText = originalText;
            job.sourceLang = sourceLang;
            job.targetLang = targetLang;
            job.showLangTag = m_showLangTag;
            job.keepOriginal = m_keepOriginal;
            job.provider = static_cast<Provider>(m_providerIndex);
            job.deeplKey = m_deeplKeyBuf;
            job.localAiUrl = m_localAiUrlBuf;
            job.localAiModel = m_localAiModelBuf;
            job.localAiKey = m_localAiKeyBuf;
            job.libreUrl = m_libreUrlBuf;
            job.libreKey = m_libreKeyBuf;
            m_jobs.push_back(std::move(job));
        }
        m_queueCv.notify_one();

        // Hold this packet until worker finishes; worker ALWAYS replays translated or unmodified original.
        return true;
    }

    void ChatTranslator::closeHttpHandles() {
        if (m_hLocalAiConnect) { WinHttpCloseHandle(m_hLocalAiConnect); m_hLocalAiConnect = nullptr; }
        m_localAiConnectHost.clear();
        m_localAiConnectPort = 0;
        if (m_hMyMemoryConnect) { WinHttpCloseHandle(m_hMyMemoryConnect); m_hMyMemoryConnect = nullptr; }
        if (m_hClients5Connect) { WinHttpCloseHandle(m_hClients5Connect); m_hClients5Connect = nullptr; }
        if (m_hGoogleConnect) { WinHttpCloseHandle(m_hGoogleConnect); m_hGoogleConnect = nullptr; }
        if (m_hSession) { WinHttpCloseHandle(m_hSession); m_hSession = nullptr; }
    }

    bool ChatTranslator::ensureHttpSession() {
        if (!m_hSession) {
            m_hSession = WinHttpOpen(
                L"Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36",
                WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY, WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
            if (!m_hSession) {
                m_hSession = WinHttpOpen(
                    L"Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36",
                    WINHTTP_ACCESS_TYPE_DEFAULT_PROXY, WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
            }
            if (!m_hSession) return false;
            WinHttpSetTimeouts(m_hSession,
                kHttpResolveTimeoutMs, kHttpConnectTimeoutMs,
                kHttpSendTimeoutMs, kHttpReceiveTimeoutMs);
        }
        return true;
    }

    void ChatTranslator::paceGoogleRequest() {
        auto now = std::chrono::steady_clock::now();
        auto minGap = std::chrono::milliseconds(kGoogleMinSpacingMs);
        if (m_lastGoogleReqTime.time_since_epoch().count() != 0 && now - m_lastGoogleReqTime < minGap) {
            auto waitFor = minGap - (now - m_lastGoogleReqTime);
            std::unique_lock<std::mutex> lock(m_queueMutex);
            m_queueCv.wait_for(lock, waitFor, [this]() { return m_stopping.load(); });
        }
        m_lastGoogleReqTime = std::chrono::steady_clock::now();
    }

    ChatTranslator::TranslationResult ChatTranslator::translateGoogleGtx(
        const std::string& utf8Text, const std::string& srcLang, const std::string& targetLang)
    {
        TranslationResult res{};
        auto now = std::chrono::steady_clock::now();
        if (m_googleHealth.isCoolingDown(now)) {
            res.rateLimited = true;
            res.errorMsg = "Google gtx circuit breaker cooling down";
            return res;
        }
        if (!ensureHttpSession()) {
            res.errorMsg = "WinHTTP init failed";
            return res;
        }
        paceGoogleRequest();
        if (m_stopping.load()) return res;

        if (!m_hGoogleConnect) {
            m_hGoogleConnect = WinHttpConnect(m_hSession, L"translate.googleapis.com", INTERNET_DEFAULT_HTTPS_PORT, 0);
            if (!m_hGoogleConnect) {
                m_googleHealth.recordError(std::chrono::steady_clock::now());
                res.errorMsg = "Google connect failed";
                return res;
            }
        }

        std::string pathUtf8 = "/translate_a/single?client=gtx&sl=" + urlEncodeUtf8(srcLang) +
            "&tl=" + urlEncodeUtf8(targetLang) + "&dt=t&q=" + urlEncodeUtf8(utf8Text);
        std::wstring pathWide = widen(pathUtf8);

        HINTERNET hRequest = WinHttpOpenRequest(m_hGoogleConnect, L"GET", pathWide.c_str(),
            nullptr, WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, WINHTTP_FLAG_SECURE);
        if (!hRequest) {
            WinHttpCloseHandle(m_hGoogleConnect);
            m_hGoogleConnect = nullptr;
            m_googleHealth.recordError(std::chrono::steady_clock::now());
            res.errorMsg = "Google open request failed";
            return res;
        }

        DWORD statusCode = 0;
        std::string body;
        bool ok = WinHttpSendRequest(hRequest, WINHTTP_NO_ADDITIONAL_HEADERS, 0, WINHTTP_NO_REQUEST_DATA, 0, 0, 0) &&
            WinHttpReceiveResponse(hRequest, nullptr) &&
            readHttpResponse(hRequest, statusCode, body);
        WinHttpCloseHandle(hRequest);

        if (statusCode == 429 || statusCode == 403) {
            int mins = m_googleHealth.recordRateLimit(std::chrono::steady_clock::now());
            res.rateLimited = true;
            res.errorMsg = "Google rate-limited (HTTP " + std::to_string(statusCode) + "), backing off " + std::to_string(mins) + "m";
            return res;
        }
        if (!ok || statusCode != 200 || body.empty()) {
            if (!ok) { WinHttpCloseHandle(m_hGoogleConnect); m_hGoogleConnect = nullptr; }
            m_googleHealth.recordError(std::chrono::steady_clock::now());
            res.errorMsg = "Google HTTP " + std::to_string(statusCode);
            return res;
        }

        try {
            json root = json::parse(body);
            if (!root.is_array() || root.empty() || !root[0].is_array()) {
                m_googleHealth.recordError(std::chrono::steady_clock::now());
                res.errorMsg = "Unexpected Google response";
                return res;
            }
            std::string combined;
            for (const auto& seg : root[0]) {
                if (seg.is_array() && !seg.empty() && seg[0].is_string()) {
                    combined += seg[0].get<std::string>();
                }
            }
            if (!combined.empty()) {
                m_googleHealth.recordSuccess();
                res.ok = true;
                res.translatedText = combined;
                res.providerUsed = "Google";
            }
        }
        catch (...) {
            m_googleHealth.recordError(std::chrono::steady_clock::now());
            res.errorMsg = "Failed parsing Google JSON";
        }
        return res;
    }

    ChatTranslator::TranslationResult ChatTranslator::translateGoogleClients5(
        const std::string& utf8Text, const std::string& srcLang, const std::string& targetLang)
    {
        TranslationResult res{};
        auto now = std::chrono::steady_clock::now();
        if (m_clients5Health.isCoolingDown(now)) {
            res.rateLimited = true;
            res.errorMsg = "Google backup circuit breaker cooling down";
            return res;
        }
        if (!ensureHttpSession()) return res;
        paceGoogleRequest();
        if (m_stopping.load()) return res;

        if (!m_hClients5Connect) {
            m_hClients5Connect = WinHttpConnect(m_hSession, L"clients5.google.com", INTERNET_DEFAULT_HTTPS_PORT, 0);
            if (!m_hClients5Connect) {
                m_clients5Health.recordError(std::chrono::steady_clock::now());
                return res;
            }
        }

        std::string pathUtf8 = "/translate_a/t?client=dict-chrome-ex&sl=" + urlEncodeUtf8(srcLang) +
            "&tl=" + urlEncodeUtf8(targetLang) + "&q=" + urlEncodeUtf8(utf8Text);
        std::wstring pathWide = widen(pathUtf8);

        HINTERNET hRequest = WinHttpOpenRequest(m_hClients5Connect, L"GET", pathWide.c_str(),
            nullptr, WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, WINHTTP_FLAG_SECURE);
        if (!hRequest) {
            WinHttpCloseHandle(m_hClients5Connect);
            m_hClients5Connect = nullptr;
            m_clients5Health.recordError(std::chrono::steady_clock::now());
            return res;
        }

        DWORD statusCode = 0;
        std::string body;
        bool ok = WinHttpSendRequest(hRequest, WINHTTP_NO_ADDITIONAL_HEADERS, 0, WINHTTP_NO_REQUEST_DATA, 0, 0, 0) &&
            WinHttpReceiveResponse(hRequest, nullptr) &&
            readHttpResponse(hRequest, statusCode, body);
        WinHttpCloseHandle(hRequest);

        if (statusCode == 429 || statusCode == 403) {
            int mins = m_clients5Health.recordRateLimit(std::chrono::steady_clock::now());
            res.rateLimited = true;
            res.errorMsg = "Google backup rate-limited (HTTP " + std::to_string(statusCode) + "), backing off " + std::to_string(mins) + "m";
            return res;
        }
        if (!ok || statusCode != 200 || body.empty()) {
            if (!ok) { WinHttpCloseHandle(m_hClients5Connect); m_hClients5Connect = nullptr; }
            m_clients5Health.recordError(std::chrono::steady_clock::now());
            return res;
        }

        try {
            json root = json::parse(body);
            // With explicit sl=..., clients5 returns ["translated text"]; with sl=auto it returns [["translated", "lang"]].
            if (root.is_array() && !root.empty()) {
                if (root[0].is_string()) {
                    res.translatedText = root[0].get<std::string>();
                }
                else if (root[0].is_array() && !root[0].empty() && root[0][0].is_string()) {
                    res.translatedText = root[0][0].get<std::string>();
                }
                if (!res.translatedText.empty()) {
                    m_clients5Health.recordSuccess();
                    res.ok = true;
                    res.providerUsed = "Google";
                }
            }
        }
        catch (...) {
            m_clients5Health.recordError(std::chrono::steady_clock::now());
        }
        return res;
    }

    ChatTranslator::TranslationResult ChatTranslator::translateMyMemory(
        const std::string& utf8Text, const std::string& srcLang, const std::string& targetLang)
    {
        TranslationResult res{};
        auto now = std::chrono::steady_clock::now();
        if (m_myMemoryHealth.isCoolingDown(now)) {
            res.rateLimited = true;
            res.errorMsg = "MyMemory cooling down";
            return res;
        }
        if (!ensureHttpSession()) return res;

        if (!m_hMyMemoryConnect) {
            m_hMyMemoryConnect = WinHttpConnect(m_hSession, L"api.mymemory.translated.net", INTERNET_DEFAULT_HTTPS_PORT, 0);
            if (!m_hMyMemoryConnect) {
                m_myMemoryHealth.recordError(std::chrono::steady_clock::now());
                return res;
            }
        }

        std::string pathUtf8 = "/get?q=" + urlEncodeUtf8(utf8Text) +
            "&langpair=" + urlEncodeUtf8(srcLang) + "|" + urlEncodeUtf8(targetLang);
        std::wstring pathWide = widen(pathUtf8);

        HINTERNET hRequest = WinHttpOpenRequest(m_hMyMemoryConnect, L"GET", pathWide.c_str(),
            nullptr, WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, WINHTTP_FLAG_SECURE);
        if (!hRequest) {
            WinHttpCloseHandle(m_hMyMemoryConnect);
            m_hMyMemoryConnect = nullptr;
            m_myMemoryHealth.recordError(std::chrono::steady_clock::now());
            return res;
        }

        DWORD statusCode = 0;
        std::string body;
        bool ok = WinHttpSendRequest(hRequest, WINHTTP_NO_ADDITIONAL_HEADERS, 0, WINHTTP_NO_REQUEST_DATA, 0, 0, 0) &&
            WinHttpReceiveResponse(hRequest, nullptr) &&
            readHttpResponse(hRequest, statusCode, body);
        WinHttpCloseHandle(hRequest);

        if (statusCode == 429) {
            int mins = m_myMemoryHealth.recordRateLimit(std::chrono::steady_clock::now());
            res.rateLimited = true;
            res.errorMsg = "MyMemory rate-limited, backing off " + std::to_string(mins) + "m";
            return res;
        }
        if (!ok || statusCode != 200 || body.empty()) {
            if (!ok) { WinHttpCloseHandle(m_hMyMemoryConnect); m_hMyMemoryConnect = nullptr; }
            m_myMemoryHealth.recordError(std::chrono::steady_clock::now());
            res.errorMsg = "MyMemory HTTP " + std::to_string(statusCode);
            return res;
        }

        try {
            json root = json::parse(body);
            if (!root.is_object()) return res;
            if (root.count("quotaFinished") != 0 && root["quotaFinished"].is_boolean() &&
                root["quotaFinished"].get<bool>()) {
                m_myMemoryHealth.cooldownUntil = std::chrono::steady_clock::now() + std::chrono::minutes(60);
                res.rateLimited = true;
                res.errorMsg = "MyMemory daily quota finished";
                return res;
            }
            if (root.count("responseData") != 0 && root["responseData"].is_object() &&
                root["responseData"].count("translatedText") != 0 &&
                root["responseData"]["translatedText"].is_string()) {
                std::string tr = root["responseData"]["translatedText"].get<std::string>();
                if (!tr.empty() && toUpperAscii(tr).find("MYMEMORY WARNING") == std::string::npos) {
                    m_myMemoryHealth.recordSuccess();
                    res.ok = true;
                    res.translatedText = tr;
                    res.providerUsed = "MyMemory";
                }
            }
        }
        catch (...) {
            m_myMemoryHealth.recordError(std::chrono::steady_clock::now());
        }
        return res;
    }

    ChatTranslator::TranslationResult ChatTranslator::translateDeepL(
        const std::string& utf8Text, const std::string& srcLang, const std::string& targetLang,
        const std::string& apiKey)
    {
        TranslationResult res{};
        std::string key = trimAscii(apiKey);
        if (key.empty()) {
            res.errorMsg = "Enter a DeepL API key in Chat Translator settings";
            return res;
        }
        if (!ensureHttpSession()) return res;

        bool isFree = key.size() >= 3 && key.compare(key.size() - 3, 3, ":fx") == 0;
        const wchar_t* host = isFree ? L"api-free.deepl.com" : L"api.deepl.com";

        HINTERNET hConnect = WinHttpConnect(m_hSession, host, INTERNET_DEFAULT_HTTPS_PORT, 0);
        if (!hConnect) {
            res.errorMsg = "DeepL connect failed";
            return res;
        }
        HINTERNET hRequest = WinHttpOpenRequest(hConnect, L"POST", L"/v2/translate",
            nullptr, WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, WINHTTP_FLAG_SECURE);
        if (!hRequest) {
            WinHttpCloseHandle(hConnect);
            return res;
        }

        const auto* dstOpt = findLanguageOption(targetLang);
        std::string targetCode = dstOpt ? dstOpt->deeplCode : "EN-US";
        std::string srcCode;
        if (srcLang == "ko") srcCode = "KO";
        else if (srcLang == "ja") srcCode = "JA";
        else if (srcLang == "zh-CN" || srcLang == "zh-TW") srcCode = "ZH";
        else if (srcLang == "en") srcCode = "EN";

        json payload = {
            {"text", json::array({ utf8Text })},
            {"target_lang", targetCode}
        };
        if (!srcCode.empty()) {
            payload["source_lang"] = srcCode;
        }
        std::string reqBody = payload.dump();
        std::wstring headers = L"Content-Type: application/json\r\nAuthorization: DeepL-Auth-Key " +
            widen(key) + L"\r\n";

        DWORD statusCode = 0;
        std::string respBody;
        bool ok = WinHttpSendRequest(hRequest, headers.c_str(), static_cast<DWORD>(headers.size()),
                const_cast<char*>(reqBody.data()), static_cast<DWORD>(reqBody.size()),
                static_cast<DWORD>(reqBody.size()), 0) &&
            WinHttpReceiveResponse(hRequest, nullptr) &&
            readHttpResponse(hRequest, statusCode, respBody);
        WinHttpCloseHandle(hRequest);
        WinHttpCloseHandle(hConnect);

        if (!ok || statusCode != 200) {
            res.errorMsg = "DeepL HTTP " + std::to_string(statusCode);
            return res;
        }

        try {
            json root = json::parse(respBody);
            if (root.is_object() && root.count("translations") != 0 && root["translations"].is_array() &&
                !root["translations"].empty() && root["translations"][0].is_object() &&
                root["translations"][0].count("text") != 0 && root["translations"][0]["text"].is_string()) {
                res.ok = true;
                res.translatedText = root["translations"][0]["text"].get<std::string>();
                res.providerUsed = "DeepL";
            }
        }
        catch (...) {
            res.errorMsg = "Failed parsing DeepL response";
        }
        return res;
    }

    ChatTranslator::TranslationResult ChatTranslator::translateLocalAI(
        const std::string& utf8Text, const std::string& srcLang, const std::string& targetLang,
        const std::string& url, const std::string& model, const std::string& apiKey)
    {
        TranslationResult res{};
        ParsedUrl parsed{};
        if (!parseHttpUrl(url, parsed)) {
            res.errorMsg = "Invalid Local AI URL";
            return res;
        }
        if (!ensureHttpSession()) return res;

        if (!m_hLocalAiConnect || m_localAiConnectHost != parsed.host || m_localAiConnectPort != parsed.port) {
            if (m_hLocalAiConnect) {
                WinHttpCloseHandle(m_hLocalAiConnect);
                m_hLocalAiConnect = nullptr;
            }
            m_hLocalAiConnect = WinHttpConnect(m_hSession, parsed.host.c_str(), parsed.port, 0);
            if (!m_hLocalAiConnect) {
                m_localAiConnectHost.clear();
                m_localAiConnectPort = 0;
                res.errorMsg = "Cannot connect to Local AI server";
                return res;
            }
            m_localAiConnectHost = parsed.host;
            m_localAiConnectPort = parsed.port;
        }
        DWORD flags = parsed.isHttps ? WINHTTP_FLAG_SECURE : 0;
        HINTERNET hRequest = WinHttpOpenRequest(m_hLocalAiConnect, L"POST", parsed.path.c_str(),
            nullptr, WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, flags);
        if (!hRequest) {
            WinHttpCloseHandle(m_hLocalAiConnect);
            m_hLocalAiConnect = nullptr;
            m_localAiConnectHost.clear();
            m_localAiConnectPort = 0;
            return res;
        }
        // Local LLM inference can take slightly longer on CPU
        WinHttpSetTimeouts(hRequest, 2000, 2500, 3000, 12000);

        const auto* srcOpt = findLanguageOption(srcLang);
        const auto* dstOpt = findLanguageOption(targetLang);
        std::string srcName = srcOpt ? srcOpt->englishName : srcLang;
        std::string dstName = dstOpt ? dstOpt->englishName : targetLang;

        std::string sysPrompt =
            "Translate the following online game chat message from " + srcName + " to natural " + dstName +
            ". Preserve gaming slang and tone. Output ONLY the translated text with no quotes or explanation.";

        std::string trimmedModel = trimAscii(model);
        json payload = {
            {"model", trimmedModel},
            {"temperature", 0.1},
            {"max_tokens", 128},
            {"messages", json::array({
                json::object({ {"role", "system"}, {"content", sysPrompt} }),
                json::object({ {"role", "user"}, {"content", utf8Text} })
            })}
        };
        // Disable chain-of-thought reasoning on local/thinking models (e.g., Qwen3 / Qwen3.5 / Qwen4)
        // so chat translations return immediately without burning latency or max_tokens on <think> blocks.
        std::string modelUpper = toUpperAscii(trimmedModel);
        const bool isLocalHost = (parsed.host == L"127.0.0.1" || _wcsicmp(parsed.host.c_str(), L"localhost") == 0);
        if (isLocalHost ||
            modelUpper.find("QWEN3") != std::string::npos ||
            modelUpper.find("QWEN4") != std::string::npos ||
            modelUpper.find("GEMMA4") != std::string::npos ||
            modelUpper.find("DEEPSEEK") != std::string::npos)
        {
            payload["reasoning_effort"] = "none";
        }
        std::string reqBody = payload.dump();

        std::wstring headers = L"Content-Type: application/json\r\n";
        std::string key = trimAscii(apiKey);
        if (!key.empty()) {
            headers += L"Authorization: Bearer " + widen(key) + L"\r\n";
        }

        DWORD statusCode = 0;
        std::string respBody;
        bool ok = WinHttpSendRequest(hRequest, headers.c_str(), static_cast<DWORD>(headers.size()),
                const_cast<char*>(reqBody.data()), static_cast<DWORD>(reqBody.size()),
                static_cast<DWORD>(reqBody.size()), 0) &&
            WinHttpReceiveResponse(hRequest, nullptr) &&
            readHttpResponse(hRequest, statusCode, respBody);
        WinHttpCloseHandle(hRequest);

        if (!ok) {
            if (m_hLocalAiConnect) {
                WinHttpCloseHandle(m_hLocalAiConnect);
                m_hLocalAiConnect = nullptr;
                m_localAiConnectHost.clear();
                m_localAiConnectPort = 0;
            }
            res.errorMsg = "Local AI HTTP " + std::to_string(statusCode);
            return res;
        }
        if (statusCode != 200) {
            res.errorMsg = "Local AI HTTP " + std::to_string(statusCode);
            return res;
        }

        try {
            json root = json::parse(respBody);
            if (root.is_object() && root.count("choices") != 0 && root["choices"].is_array() &&
                !root["choices"].empty() && root["choices"][0].is_object() &&
                root["choices"][0].count("message") != 0 && root["choices"][0]["message"].is_object() &&
                root["choices"][0]["message"].count("content") != 0 &&
                root["choices"][0]["message"]["content"].is_string()) {
                std::string tr = sanitizeLocalAiOutput(root["choices"][0]["message"]["content"].get<std::string>());
                if (!tr.empty()) {
                    res.ok = true;
                    res.translatedText = tr;
                    res.providerUsed = "LocalAI";
                }
            }
        }
        catch (...) {
            res.errorMsg = "Failed parsing Local AI JSON";
        }
        return res;
    }

    ChatTranslator::TranslationResult ChatTranslator::translateLibreTranslate(
        const std::string& utf8Text, const std::string& srcLang, const std::string& targetLang,
        const std::string& url, const std::string& apiKey)
    {
        TranslationResult res{};
        ParsedUrl parsed{};
        if (!parseHttpUrl(url, parsed)) {
            res.errorMsg = "Invalid LibreTranslate URL";
            return res;
        }
        if (!ensureHttpSession()) return res;

        HINTERNET hConnect = WinHttpConnect(m_hSession, parsed.host.c_str(), parsed.port, 0);
        if (!hConnect) {
            res.errorMsg = "Cannot connect to LibreTranslate server";
            return res;
        }
        DWORD flags = parsed.isHttps ? WINHTTP_FLAG_SECURE : 0;
        HINTERNET hRequest = WinHttpOpenRequest(hConnect, L"POST", parsed.path.c_str(),
            nullptr, WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, flags);
        if (!hRequest) {
            WinHttpCloseHandle(hConnect);
            return res;
        }

        const auto* srcOpt = findLanguageOption(srcLang);
        const auto* dstOpt = findLanguageOption(targetLang);

        json payload = {
            {"q", utf8Text},
            {"source", srcOpt ? srcOpt->libreCode : "auto"},
            {"target", dstOpt ? dstOpt->libreCode : "en"},
            {"format", "text"}
        };
        std::string key = trimAscii(apiKey);
        if (!key.empty()) {
            payload["api_key"] = key;
        }
        std::string reqBody = payload.dump();
        std::wstring headers = L"Content-Type: application/json\r\n";

        DWORD statusCode = 0;
        std::string respBody;
        bool ok = WinHttpSendRequest(hRequest, headers.c_str(), static_cast<DWORD>(headers.size()),
                const_cast<char*>(reqBody.data()), static_cast<DWORD>(reqBody.size()),
                static_cast<DWORD>(reqBody.size()), 0) &&
            WinHttpReceiveResponse(hRequest, nullptr) &&
            readHttpResponse(hRequest, statusCode, respBody);
        WinHttpCloseHandle(hRequest);
        WinHttpCloseHandle(hConnect);

        if (!ok || statusCode != 200) {
            res.errorMsg = "LibreTranslate HTTP " + std::to_string(statusCode);
            return res;
        }

        try {
            json root = json::parse(respBody);
            if (root.is_object() && root.count("translatedText") != 0 && root["translatedText"].is_string()) {
                std::string tr = trimAscii(root["translatedText"].get<std::string>());
                if (!tr.empty()) {
                    res.ok = true;
                    res.translatedText = tr;
                    res.providerUsed = "LibreTranslate";
                }
            }
        }
        catch (...) {
            res.errorMsg = "Failed parsing LibreTranslate JSON";
        }
        return res;
    }

    void ChatTranslator::requestLocalAiModelRefresh() {
        bool expected = false;
        if (!m_localAiModelsLoading.compare_exchange_strong(expected, true)) {
            return;
        }
        {
            std::lock_guard<std::mutex> lock(m_modelsMutex);
            m_localAiModelsStatus = "Scanning local server...";
        }
        PendingJob job{};
        job.isModelRefresh = true;
        job.localAiUrl = m_localAiUrlBuf;
        job.localAiKey = m_localAiKeyBuf;
        {
            std::lock_guard<std::mutex> lock(m_queueMutex);
            m_jobs.push_front(std::move(job));
        }
        m_queueCv.notify_one();
    }

    void ChatTranslator::fetchLocalAiModels(const std::string& url, const std::string& apiKey) {
        std::vector<LocalAiModelInfo> found;
        std::string statusMsg;

        ParsedUrl parsed{};
        if (!parseHttpUrl(url, parsed)) {
            statusMsg = "Invalid Endpoint URL";
        }
        else if (!ensureHttpSession()) {
            statusMsg = "WinHTTP init failed";
        }
        else {
            HINTERNET hConnect = WinHttpConnect(m_hSession, parsed.host.c_str(), parsed.port, 0);
            if (!hConnect) {
                statusMsg = "Cannot connect to Local AI server";
            }
            else {
                const DWORD flags = parsed.isHttps ? WINHTTP_FLAG_SECURE : 0;
                std::wstring authHeader;
                std::string key = trimAscii(apiKey);
                if (!key.empty()) {
                    authHeader = L"Authorization: Bearer " + widen(key) + L"\r\n";
                }

                auto httpGetJson = [&](const wchar_t* path, DWORD& outStatus, std::string& outBody) -> bool {
                    outStatus = 0;
                    outBody.clear();
                    HINTERNET hReq = WinHttpOpenRequest(hConnect, L"GET", path,
                        nullptr, WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, flags);
                    if (!hReq) return false;
                    WinHttpSetTimeouts(hReq, 1000, 1200, 1200, 2000);
                    LPCWSTR hdrPtr = authHeader.empty() ? WINHTTP_NO_ADDITIONAL_HEADERS : authHeader.c_str();
                    DWORD hdrLen = authHeader.empty() ? 0 : static_cast<DWORD>(authHeader.size());
                    bool ok = WinHttpSendRequest(hReq, hdrPtr, hdrLen, WINHTTP_NO_REQUEST_DATA, 0, 0, 0) &&
                        WinHttpReceiveResponse(hReq, nullptr) &&
                        readHttpResponse(hReq, outStatus, outBody);
                    WinHttpCloseHandle(hReq);
                    return ok && outStatus == 200 && !outBody.empty();
                };

                // 1. Try Ollama native /api/tags (downloaded) + /api/ps (currently loaded in VRAM)
                DWORD tagsStatus = 0;
                std::string tagsBody;
                bool usedOllama = false;
                if (httpGetJson(L"/api/tags", tagsStatus, tagsBody)) {
                    std::vector<std::string> loadedNames;
                    DWORD psStatus = 0;
                    std::string psBody;
                    if (httpGetJson(L"/api/ps", psStatus, psBody)) {
                        try {
                            json psRoot = json::parse(psBody);
                            if (psRoot.is_object() && psRoot.count("models") != 0 && psRoot["models"].is_array()) {
                                for (const auto& m : psRoot["models"]) {
                                    if (m.is_object() && m.count("name") != 0 && m["name"].is_string()) {
                                        loadedNames.push_back(m["name"].get<std::string>());
                                    }
                                }
                            }
                        }
                        catch (...) {}
                    }

                    try {
                        json tagsRoot = json::parse(tagsBody);
                        if (tagsRoot.is_object() && tagsRoot.count("models") != 0 && tagsRoot["models"].is_array()) {
                            usedOllama = true;
                            for (const auto& m : tagsRoot["models"]) {
                                if (m.is_object() && m.count("name") != 0 && m["name"].is_string()) {
                                    LocalAiModelInfo info{};
                                    info.name = m["name"].get<std::string>();
                                    info.loaded = std::find(loadedNames.begin(), loadedNames.end(), info.name) != loadedNames.end();
                                    found.push_back(std::move(info));
                                }
                            }
                            std::sort(found.begin(), found.end(), [](const LocalAiModelInfo& a, const LocalAiModelInfo& b) {
                                if (a.loaded != b.loaded) return a.loaded > b.loaded;
                                return a.name < b.name;
                            });
                            size_t loadedCount = 0;
                            for (const auto& mi : found) {
                                if (mi.loaded) ++loadedCount;
                            }
                            if (found.empty()) {
                                statusMsg = "Ollama running, but no models downloaded yet (run: ollama pull ...)";
                            }
                            else {
                                statusMsg = "Ollama: " + std::to_string(found.size()) +
                                    (found.size() == 1 ? " model" : " models") +
                                    " (" + std::to_string(loadedCount) + " loaded)";
                            }
                        }
                    }
                    catch (...) {}
                }

                // 2. Fallback to standard OpenAI /v1/models (LM Studio, llama-server, vLLM, etc.)
                if (!usedOllama) {
                    DWORD mStatus = 0;
                    std::string mBody;
                    if (httpGetJson(L"/v1/models", mStatus, mBody)) {
                        try {
                            json mRoot = json::parse(mBody);
                            if (mRoot.is_object() && mRoot.count("data") != 0 && mRoot["data"].is_array()) {
                                for (const auto& m : mRoot["data"]) {
                                    if (m.is_object() && m.count("id") != 0 && m["id"].is_string()) {
                                        LocalAiModelInfo info{};
                                        info.name = m["id"].get<std::string>();
                                        found.push_back(std::move(info));
                                    }
                                }
                                std::sort(found.begin(), found.end(), [](const LocalAiModelInfo& a, const LocalAiModelInfo& b) {
                                    return a.name < b.name;
                                });
                                statusMsg = found.empty()
                                    ? "Server reachable, but no models listed"
                                    : ("Found " + std::to_string(found.size()) + (found.size() == 1 ? " model" : " models"));
                            }
                        }
                        catch (...) {
                            statusMsg = "Could not parse /v1/models response";
                        }
                    }
                    else {
                        statusMsg = "Server offline or unreachable (start Ollama / LM Studio and click Refresh)";
                    }
                }

                WinHttpCloseHandle(hConnect);
            }
        }

        {
            std::lock_guard<std::mutex> lock(m_modelsMutex);
            m_localAiModels = std::move(found);
            m_localAiModelsStatus = std::move(statusMsg);
        }
        m_localAiModelsLoading.store(false);
    }

    ChatTranslator::TranslationResult ChatTranslator::translateJob(const PendingJob& job) {
        switch (job.provider) {
        case Provider::Google: {
            auto r = translateGoogleGtx(job.originalText, job.sourceLang, job.targetLang);
            return r.ok ? r : translateGoogleClients5(job.originalText, job.sourceLang, job.targetLang);
        }
        case Provider::MyMemory:
            return translateMyMemory(job.originalText, job.sourceLang, job.targetLang);
        case Provider::DeepL:
            return translateDeepL(job.originalText, job.sourceLang, job.targetLang, job.deeplKey);
        case Provider::LocalAI:
            return translateLocalAI(job.originalText, job.sourceLang, job.targetLang,
                job.localAiUrl, job.localAiModel, job.localAiKey);
        case Provider::LibreTranslate:
            return translateLibreTranslate(job.originalText, job.sourceLang, job.targetLang,
                job.libreUrl, job.libreKey);
        case Provider::Auto:
        default: {
            auto r = translateGoogleGtx(job.originalText, job.sourceLang, job.targetLang);
            if (r.ok) return r;
            auto r2 = translateGoogleClients5(job.originalText, job.sourceLang, job.targetLang);
            if (r2.ok) return r2;
            auto r3 = translateMyMemory(job.originalText, job.sourceLang, job.targetLang);
            if (r3.ok) return r3;
            return !r.errorMsg.empty() ? r : r3;
        }
        }
    }

    void ChatTranslator::workerLoop() {
        while (true) {
            PendingJob job{};
            {
                std::unique_lock<std::mutex> lock(m_queueMutex);
                m_queueCv.wait(lock, [this]() {
                    return m_stopping.load() || !m_jobs.empty();
                });

                if (m_stopping.load()) {
                    while (!m_jobs.empty()) {
                        auto rem = std::move(m_jobs.front());
                        m_jobs.pop_front();
                        if (!rem.isTest && !rem.isModelRefresh) {
                            enqueueOriginalReplay(rem.rawPacket, rem.isMessenger, rem.messengerClient);
                        }
                    }
                    break;
                }

                job = std::move(m_jobs.front());
                m_jobs.pop_front();
            }

            if (job.isModelRefresh) {
                fetchLocalAiModels(job.localAiUrl, job.localAiKey);
                continue;
            }

            const std::string cacheKey = job.sourceLang + ">" + job.targetLang + "\n" + job.originalText;
            CacheEntry cached{};
            TranslationResult res{};
            bool cachedUnchanged = false;

            auto t0 = std::chrono::steady_clock::now();
            if (!job.isTest && lookupCache(cacheKey, cached)) {
                res.ok = true;
                res.translatedText = cached.translatedText;
                res.providerUsed = "Cache";
                cachedUnchanged = cached.unchanged;
            }
            else {
                res = translateJob(job);
                if (res.ok && !job.isTest && !res.translatedText.empty()) {
                    bool isUnchanged = (normalizeForCompare(res.translatedText) == normalizeForCompare(job.originalText));
                    CacheEntry entry{};
                    entry.sourceLang = job.sourceLang;
                    entry.translatedText = isUnchanged ? std::string{} : res.translatedText;
                    entry.unchanged = isUnchanged;
                    storeCache(cacheKey, entry);
                    saveDiskCache(false);
                    cachedUnchanged = isUnchanged;
                }
            }
            auto elapsedMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now() - t0).count();

            if (job.isTest) {
                std::lock_guard<std::mutex> lock(m_statusMutex);
                if (res.ok && !res.translatedText.empty()) {
                    std::string formatted = formatTranslatedText(
                        job.sourceLang, res.translatedText, job.originalText, job.showLangTag, job.keepOriginal);
                    m_testResult = "OK (" + res.providerUsed + ", " + std::to_string(elapsedMs) +
                        "ms): \"" + formatted + "\"";
                    m_lastStatus = res.providerUsed + " (" + std::string(tagForLangCode(job.sourceLang)) +
                        " -> " + std::string(tagForLangCode(job.targetLang)) + ", " + std::to_string(elapsedMs) + "ms)";
                }
                else {
                    m_testResult = "Error: " + (res.errorMsg.empty() ? "Translation failed" : res.errorMsg);
                    m_lastStatus = res.errorMsg.empty() ? "Connection error" : res.errorMsg;
                }
                continue;
            }

            if (!res.ok || cachedUnchanged || res.translatedText.empty()) {
                if (!res.ok) {
                    m_errorCount.fetch_add(1);
                    std::lock_guard<std::mutex> lock(m_statusMutex);
                    m_lastStatus = res.errorMsg.empty() ? "Error (passed original through)" : res.errorMsg;
                }
                enqueueOriginalReplay(job.rawPacket, job.isMessenger, job.messengerClient);
                continue;
            }

            std::string formatted = formatTranslatedText(
                job.sourceLang, res.translatedText, job.originalText, job.showLangTag, job.keepOriginal);

            std::vector<unsigned char> rebuilt;
            if (buildRewrittenPacket(job.rawPacket, job.textElementIndex, formatted, rebuilt)) {
                enqueuePacketDelivery(std::move(rebuilt), job.isMessenger, job.messengerClient);

                m_translatedCount.fetch_add(1);
                std::lock_guard<std::mutex> lock(m_statusMutex);
                m_lastStatus = res.providerUsed + " (" + std::string(tagForLangCode(job.sourceLang)) +
                    " -> " + std::string(tagForLangCode(job.targetLang)) + ", " + std::to_string(elapsedMs) + "ms)";
            }
            else {
                enqueueOriginalReplay(job.rawPacket, job.isMessenger, job.messengerClient);
            }
        }

        saveDiskCache(true);
        closeHttpHandles();
    }
}

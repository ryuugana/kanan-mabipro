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
#include "UserCommands.hpp"

#pragma comment(lib, "winhttp.lib")

using nlohmann::json;

namespace kanan {
    namespace {
        ChatTranslator* g_chatTranslator = nullptr;

        using MessengerRecvFn = bool(__fastcall*)(void* self, const void* buf, unsigned long size);
        using MessengerDtorFn = void* (__fastcall*)(void* self, unsigned int flags);
        // 700.2 x64: Send(mint::CMessage) receives the by-value CMessage as a pointer in rdx
        // (caller-allocated temp) and destroys it before returning; the detour takes the pointer.
        using ClientSendFn = bool(__fastcall*)(void* self, ChatTranslator::RawCMessage* msg);

        using EslWStrCtorFn = void* (__thiscall*)(void* str, const wchar_t* text);
        using EslWStrDefaultCtorFn = void* (__thiscall*)(void* str);
        using EslWStrDtorFn = void(__thiscall*)(void* str);
        using EslWStrContentFn = const wchar_t* (__thiscall*)(const void* str);
        using ShowChatLineFn = void(__fastcall*)(void* interfaceMgr, const void* name, const void* message,
            unsigned long unknown1, unsigned long type, const void* extra, unsigned long unknown2);

        using CMsgCtorOpRecvFn = void* (__thiscall*)(void* msg, uint32_t op, uint64_t receiverId);
        using CMsgCtorOpFn = void* (__thiscall*)(void* msg, uint32_t op);
        using CMsgDtorFn = void(__thiscall*)(void* msg);
        using CMsgGetOpFn = uint32_t(__thiscall*)(const void* msg);
        using CMsgGetRecvIdFn = uint64_t(__thiscall*)(const void* msg);
        using CMsgGetFieldCountFn = uint32_t(__thiscall*)(const void* msg);
        using CMsgResetReadFn = void* (__thiscall*)(void* msg);
        using CMsgReadU8Fn = uint8_t(__thiscall*)(void* msg);
        using CMsgReadU64Fn = uint64_t(__thiscall*)(void* msg);
        using CMsgReadStringFn = void* (__thiscall*)(void* msg, void* outEslWStr);
        using CMsgWriteU8Fn = void* (__thiscall*)(void* msg, uint8_t val);
        using CMsgWriteU64Fn = void* (__thiscall*)(void* msg, uint64_t val);
        using CMsgWriteStringFn = void* (__thiscall*)(void* msg, const void* eslWStr);

        EslWStrCtorFn g_eslWStrCtor = nullptr;
        EslWStrDefaultCtorFn g_eslWStrDefaultCtor = nullptr;
        EslWStrDtorFn g_eslWStrDtor = nullptr;
        EslWStrContentFn g_eslWStrContent = nullptr;
        ShowChatLineFn g_showChatLine = nullptr;
        void** g_interfaceMgr = nullptr;

        CMsgCtorOpRecvFn g_cmsgCtorOpRecv = nullptr;
        CMsgCtorOpFn g_cmsgCtorOp = nullptr;
        CMsgDtorFn g_cmsgDtor = nullptr;
        CMsgGetOpFn g_cmsgGetOp = nullptr;
        CMsgGetRecvIdFn g_cmsgGetRecvId = nullptr;
        CMsgGetFieldCountFn g_cmsgGetFieldCount = nullptr;
        CMsgResetReadFn g_cmsgResetRead = nullptr;
        CMsgReadU8Fn g_cmsgReadU8 = nullptr;
        CMsgReadU64Fn g_cmsgReadU64 = nullptr;
        CMsgReadStringFn g_cmsgReadString = nullptr;
        CMsgWriteU8Fn g_cmsgWriteU8 = nullptr;
        CMsgWriteU64Fn g_cmsgWriteU64 = nullptr;
        CMsgWriteStringFn g_cmsgWriteString = nullptr;

        thread_local bool t_inOutgoingReplay = false;

        // 700.2 x64: mint::CMessage is 24 bytes (x86 was 12); see RawCMessage in ChatTranslator.hpp.
        static_assert(sizeof(ChatTranslator::RawCMessage) == 24, "mint::CMessage x64 size must be 24 bytes");

        // 700.2 x64: no `edx` filler argument on x64 hooks.
        bool __fastcall hookedMessengerReceive(void* self, const void* buf, unsigned long size) {
            if (g_chatTranslator != nullptr) {
                return g_chatTranslator->handleMessengerReceive(self, buf, size);
            }
            return true;
        }

        void* __fastcall hookedMessengerDtor(void* self, unsigned int flags) {
            if (g_chatTranslator != nullptr) {
                return g_chatTranslator->onMessengerDestroyed(self, flags);
            }
            return self;
        }

        bool __fastcall hookedGameClientSend(void* self, ChatTranslator::RawCMessage* msg) {
            if (g_chatTranslator != nullptr) {
                return g_chatTranslator->handleGameClientSend(self, msg);
            }
            if (g_cmsgDtor != nullptr && msg != nullptr) {
                g_cmsgDtor(msg);
            }
            return false;
        }

        bool __fastcall hookedMessengerClientSend(void* self, ChatTranslator::RawCMessage* msg) {
            if (g_chatTranslator != nullptr) {
                return g_chatTranslator->handleMessengerClientSend(self, msg);
            }
            if (g_cmsgDtor != nullptr && msg != nullptr) {
                g_cmsgDtor(msg);
            }
            return false;
        }

        struct LanguageOption {
            const char* code;       // Canonical internal / Google code
            const char* shortTag;   // Short chat tag [KR], [JP], [CN], [TW], [EN]
            const char* label;      // UI label
            const char* englishName;// Full name for LLM prompt
            const char* deeplCode;  // DeepL target code
            const char* libreCode;  // LibreTranslate code
        };

        // Unified supported languages for both Target (incoming) and Outgoing translation.
        // Excludes languages whose scripts cannot render in MabiPro's fonts (Thai, Vietnamese);
        // incoming messages in those languages are still auto-detected and translated into your target language.
        constexpr LanguageOption kLanguages[] = {
            { "en",    "EN", "English (NA / EU)",             "English",             "EN-US",   "en" },
            { "ko",    "KR", "Korean (KR)",                   "Korean",              "KO",      "ko" },
            { "ja",    "JP", "Japanese (JP)",                 "Japanese",            "JA",      "ja" },
            { "zh-CN", "CN", "Chinese Simplified (CN)",       "Simplified Chinese",  "ZH-HANS", "zh" },
            { "zh-TW", "TW", "Chinese Traditional (TW / HK)", "Traditional Chinese", "ZH-HANT", "zt" },
            { "es",    "ES", "Spanish (ES)",                  "Spanish",             "ES",      "es" },
            { "fr",    "FR", "French (FR)",                   "French",              "FR",      "fr" },
            { "de",    "DE", "German (DE)",                   "German",              "DE",      "de" },
            { "pt",    "PT", "Portuguese (PT / BR)",          "Portuguese",          "PT-BR",   "pt" },
            { "ru",    "RU", "Russian (RU)",                  "Russian",             "RU",      "ru" },
            { "id",    "ID", "Indonesian (ID)",               "Indonesian",          "ID",      "id" },
            { "it",    "IT", "Italian (IT)",                  "Italian",             "IT",      "it" },
            { "tl",    "TL", "Tagalog / Filipino (PH)",       "Tagalog",             "",        "tl" },
            { "pl",    "PL", "Polish (PL)",                   "Polish",              "PL",      "pl" },
            { "tr",    "TR", "Turkish (TR)",                  "Turkish",             "TR",      "tr" },
        };

        constexpr int kLanguageCount = static_cast<int>(sizeof(kLanguages) / sizeof(kLanguages[0]));
        constexpr size_t kMaxOutgoingWideChars = 1000;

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
        constexpr size_t kMaxChatUtf8Bytes = 3072;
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

        int findLanguageIndexByCode(const std::string& code) {
            for (int i = 0; i < kLanguageCount; ++i) {
                if (code == kLanguages[i].code) {
                    return i;
                }
            }
            return -1;
        }

        const char* tagForLangCode(const std::string& code) {
            if (const auto* opt = findLanguageOption(code)) {
                return opt->shortTag;
            }
            if (code == "ru") return "RU";
            if (code == "th") return "TH";
            if (code == "vi") return "VI";
            return "TR";
        }

        int resolveLanguageAlias(const std::string& rawToken) {
            std::string tok;
            tok.reserve(rawToken.size());
            for (unsigned char c : rawToken) {
                if (!std::isspace(c)) {
                    tok.push_back(static_cast<char>(std::tolower(c)));
                }
            }
            if (tok.empty()) return -1;

            if (tok == "en" || tok == "eng" || tok == "english" || tok == "us" || tok == "uk" || tok == "na" || tok == "eu") {
                return findLanguageIndexByCode("en");
            }
            if (tok == "ko" || tok == "kr" || tok == "kor" || tok == "korean") {
                return findLanguageIndexByCode("ko");
            }
            if (tok == "ja" || tok == "jp" || tok == "jpn" || tok == "japanese") {
                return findLanguageIndexByCode("ja");
            }
            if (tok == "zh" || tok == "cn" || tok == "zh-cn" || tok == "zhcn" || tok == "zh_cn" ||
                tok == "chs" || tok == "sc" || tok == "chinese" || tok == "simp" || tok == "simplified" || tok == "mandarin") {
                return findLanguageIndexByCode("zh-CN");
            }
            if (tok == "tw" || tok == "zh-tw" || tok == "zhtw" || tok == "zh_tw" ||
                tok == "cht" || tok == "tc" || tok == "hk" || tok == "trad" || tok == "traditional" || tok == "taiwan" || tok == "taiwanese") {
                return findLanguageIndexByCode("zh-TW");
            }
            if (tok == "es" || tok == "sp" || tok == "esp" || tok == "spanish" || tok == "espanol") {
                return findLanguageIndexByCode("es");
            }
            if (tok == "fr" || tok == "fra" || tok == "fre" || tok == "french" || tok == "francais") {
                return findLanguageIndexByCode("fr");
            }
            if (tok == "de" || tok == "ger" || tok == "deu" || tok == "german" || tok == "deutsch") {
                return findLanguageIndexByCode("de");
            }
            if (tok == "pt" || tok == "br" || tok == "pt-br" || tok == "ptbr" || tok == "portuguese" || tok == "portugues") {
                return findLanguageIndexByCode("pt");
            }
            if (tok == "ru" || tok == "rus" || tok == "russian") {
                return findLanguageIndexByCode("ru");
            }
            if (tok == "id" || tok == "ind" || tok == "indonesian") {
                return findLanguageIndexByCode("id");
            }
            if (tok == "it" || tok == "ita" || tok == "italian" || tok == "italiano") {
                return findLanguageIndexByCode("it");
            }
            if (tok == "tl" || tok == "fil" || tok == "ph" || tok == "tagalog" || tok == "filipino") {
                return findLanguageIndexByCode("tl");
            }
            if (tok == "pl" || tok == "pol" || tok == "polish" || tok == "polski") {
                return findLanguageIndexByCode("pl");
            }
            if (tok == "tr" || tok == "tur" || tok == "turkish" || tok == "turkce") {
                return findLanguageIndexByCode("tr");
            }
            return -1;
        }

        bool isLatinScriptLanguage(const std::string& code) {
            return code == "en" || code == "es" || code == "fr" || code == "de" ||
                code == "pt" || code == "id" || code == "it" ||
                code == "tl" || code == "pl" || code == "tr";
        }

        bool isCjkTargetCode(const std::string& code) {
            return code == "ko" || code == "ja" || code == "zh-CN" || code == "zh-TW";
        }

        bool hasTranslatableLetters(const std::string& utf8Text) {
            for (unsigned char c : utf8Text) {
                if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || c >= 0x80) {
                    return true;
                }
            }
            return false;
        }

        bool tryExtractTrCommandArgs(const std::string& utf8Text, std::wstring& outArgs) {
            size_t start = 0;
            while (start < utf8Text.size() && std::isspace(static_cast<unsigned char>(utf8Text[start]))) {
                ++start;
            }
            const std::string pfx = UserCommands::getPrefix();
            if (pfx.empty() || start + pfx.size() + 2 > utf8Text.size()) {
                return false;
            }
            if (utf8Text.compare(start, pfx.size(), pfx) != 0) {
                return false;
            }
            size_t cmdPos = start + pfx.size();
            if (std::tolower(static_cast<unsigned char>(utf8Text[cmdPos])) != 't' ||
                std::tolower(static_cast<unsigned char>(utf8Text[cmdPos + 1])) != 'r') {
                return false;
            }
            size_t after = cmdPos + 2;
            if (after < utf8Text.size() && !std::isspace(static_cast<unsigned char>(utf8Text[after]))) {
                return false;
            }
            while (after < utf8Text.size() && std::isspace(static_cast<unsigned char>(utf8Text[after]))) {
                ++after;
            }
            outArgs = widen(utf8Text.substr(after));
            return true;
        }

        std::wstring readCMessageWideString(void* msgPtr) {
            if (!g_cmsgReadString || !g_eslWStrContent || !g_eslWStrDtor) {
                return {};
            }
            uintptr_t strBuf[4]{};
            g_cmsgReadString(msgPtr, strBuf);
            const wchar_t* content = g_eslWStrContent(strBuf);
            std::wstring out = (content != nullptr) ? std::wstring(content) : std::wstring{};
            g_eslWStrDtor(strBuf);
            return out;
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

        bool isCyrillic(uint32_t cp) {
            return (cp >= 0x0400 && cp <= 0x052F);
        }

        bool isThai(uint32_t cp) {
            return (cp >= 0x0E00 && cp <= 0x0E7F);
        }

        bool isLatinDiacritic(uint32_t cp) {
            return cp == 0x00A1 || cp == 0x00BF ||
                (cp >= 0x00C0 && cp <= 0x024F) ||
                (cp >= 0x1E00 && cp <= 0x1EFF);
        }

        bool isOtherNonLatinLetter(uint32_t cp) {
            return (cp >= 0x0370 && cp <= 0x03FF) || // Greek
                (cp >= 0x0530 && cp <= 0x07BF) ||    // Armenian, Hebrew, Arabic, Syriac
                (cp >= 0x0900 && cp <= 0x0D7F) ||    // Indic scripts (Devanagari, Bengali, Tamil, etc.)
                (cp >= 0x0E80 && cp <= 0x109F) ||    // Lao, Tibetan, Myanmar
                (cp >= 0x10A0 && cp <= 0x10FF) ||    // Georgian
                (cp >= 0x1780 && cp <= 0x17FF);      // Khmer
        }

        // Fast offline Latin-word classifier used when target is English (or another Latin language)
        // so normal English MabiPro chat skips in <3us while unaccented ES/FR/PT/DE/IT/ID/TL/PL/TR
        // and mixed English+foreign sentences are automatically detected.
        struct LatinWordStats {
            int wordCount = 0;
            int englishHits = 0;
            int strongForeignHits = 0;
        };

        bool hasEnglishSuffix(const std::string& w) {
            const size_t n = w.size();
            if (n >= 5) {
                if (w.compare(n - 3, 3, "ing") == 0 ||
                    w.compare(n - 4, 4, "tion") == 0 ||
                    w.compare(n - 4, 4, "ment") == 0 ||
                    w.compare(n - 4, 4, "ness") == 0 ||
                    w.compare(n - 4, 4, "able") == 0 ||
                    w.compare(n - 4, 4, "less") == 0)
                {
                    return true;
                }
            }
            if (n >= 4) {
                if (w.compare(n - 2, 2, "ed") == 0 ||
                    w.compare(n - 2, 2, "ly") == 0 ||
                    w.compare(n - 3, 3, "ful") == 0 ||
                    w.compare(n - 3, 3, "n't") == 0 ||
                    w.compare(n - 3, 3, "'re") == 0 ||
                    w.compare(n - 3, 3, "'ve") == 0 ||
                    w.compare(n - 3, 3, "'ll") == 0)
                {
                    return true;
                }
            }
            if (n >= 3) {
                if (w.compare(n - 2, 2, "'s") == 0 ||
                    w.compare(n - 2, 2, "'m") == 0 ||
                    w.compare(n - 2, 2, "'d") == 0)
                {
                    return true;
                }
            }
            return false;
        }

        LatinWordStats analyzeLatinWords(const std::string& utf8Text) {
            static const std::unordered_set<std::string> kCommonEnglishAndMabi = {
                // Core English function & frequent chat words
                "the","be","to","of","and","in","that","have","it","for","not","on","with","he","as",
                "you","do","at","this","but","his","by","from","they","we","say","her","she","or","an",
                "will","my","one","all","would","there","their","what","so","up","out","if","about","who",
                "get","which","go","me","when","make","can","like","time","no","just","him","know","take",
                "people","into","year","your","good","some","could","them","see","other","than","then",
                "now","look","only","come","its","over","think","also","back","after","use","two","how",
                "our","work","first","well","way","even","new","want","because","any","these","give","day",
                "most","us","is","are","was","were","been","being","has","had","did","does","doing","done",
                "am","im","ive","id","ill","youre","youve","youd","youll","hes","shes","its","were","weve",
                "theyre","theyve","dont","doesnt","didnt","cant","wont","wouldnt","couldnt","shouldnt",
                "isnt","arent","wasnt","werent","havent","hasnt","hadnt","lets","thats","whats","whos",
                "heres","theres","wheres","whens","hows","aint","gonna","wanna","gotta","kinda","sorta",
                "yes","yeah","yep","yup","nah","nope","ok","okay","sure","maybe","please","thanks","thank",
                "sorry","welcome","hello","hi","hey","bye","cya","later","soon","here","where","why",
                "very","much","many","more","less","too","really","actually","pretty","still","already",
                "again","never","always","sometimes","need","needs","needed","help","wait","ready","start",
                "stop","done","go","going","went","got","getting","make","making","made","try","trying",
                "tried","keep","left","right","next","last","same","different","both","each","every",
                "anyone","someone","everyone","nobody","something","anything","nothing","everything",
                "before","during","while","until","since","though","through","around","down","off","away",
                "nice","cool","great","awesome","sweet","bad","sad","mad","glad","fun","funny","hard",
                "easy","fast","slow","long","short","big","small","high","low","full","empty","open",
                "close","free","busy","afk","brb","omw","gtg","g2g","ttyl","nvm","idk","idc","imo",
                "imho","tbh","fyi","btw","rip","oof","bruh","bro","dude","man","guys","folks","ppl",
                "pls","plz","thx","ty","tyvm","tysm","np","yw","sry","mb","gz","gratz","grats","gg",
                "gl","hf","glhf","wp","ez","lol","lmao","lmfao","rofl","omg","omfg","wtf","wth","smh",
                "rn","atm","irl","dm","pm","nm","gn","gm","yo","sup","yup","ya","yea","wat","wut",
                "u","ur","r","k","kk","okie","oki","heya","hiya","bai","bb","dc","dced","lag","lagging",
                "cc","ch","channel","note","send","sent","buy","buying","sell","selling","trade","trading",
                "price","offer","gold","check","checks","bank","shop","house","auction","ah","market",
                "wtb","wts","wtt","pc","lf","lfg","lfm","lf1m","lf2m","lf3m","pt","party","guild",
                "friend","friends","whisper","chat","talk","discord","vc","mic","stream","vid","pic",
                // Mabinogi / MabiPro terms, towns, dungeons, skills & stats
                "mabi","mabipro","erinn","milletian","fomor","elf","giant","human","pet","pets","mount",
                "tir","chonaill","dunby","dunbarton","bangor","emain","macha","tara","talt","taillteann",
                "belfast","qilla","filia","vales","cor","sen","mag","abb","neagh","sidhe","avalon",
                "albi","ciar","math","barri","fiodh","coill","peaca","runda","karu","maiz","longa",
                "par","rabbie","coil","shadow","mission","sm","hm","int","adv","basic","elite","lord",
                "tech","raid","raids","dragon","field","boss","mob","mobs","spawn","room","floor","key",
                "chest","drop","drops","loot","exp","ap","cp","dp","hp","mp","sp","str","dex","luck",
                "crit","def","prot","dmg","damage","dps","aoe","aggro","tank","heal","healer","buff",
                "buffs","debuff","pot","pots","potion","food","cater","catering","camp","campfire",
                "bard","music","bfo","viv","vivace","lull","lullaby","march","enduring","dischord",
                "fh","fs","wm","windmill","smash","counter","defense","defend","assault","charge",
                "fireball","fb","thunder","th","ice","spear","is","hailstorm","hs","blaze","mana",
                "shield","rain","rc","cloud","chain","cylinder","alchemy","alch","puppet","lance","bow",
                "crossbow","xbow","staff","wand","sword","axe","hammer","knuckle","gun","shuriken",
                "erg","reforge","reforges","enchant","enchants","es","burn","upgrade","special","step",
                "ego","spirit","repair","ferghus","dye","dyes","outfit","wings","title","totem","gem",
                "skill","skills","rank","train","training","rebirth","rb","age","level","lvl","ttl",
                "quest","quests","gen","g1","g2","g3","g8","g9","g10","g11","g12","g13","mainstream",
                "event","events","patch","update","server","maint","maintenance","kanan","mod","mods"
            };

            // Unambiguous non-English Latin words (zero overlap with English or MabiPro terms)
            // so even unaccented foreign lines or English+foreign code-switching trigger translation.
            static const std::unordered_set<std::string> kStrongForeignLatin = {
                // Spanish
                "hola","gracias","porfa","porfavor","donde","cuando","quien","porque","como","vamos",
                "estoy","estas","esta","estan","tengo","quiero","puedo","puedes","alguien","bueno",
                "buenas","buenos","tambien","aqui","ahora","nada","todo","todos","muy","pero","para",
                "eso","esto","ayuda","amigo","amigos","espera","dime","sabes","creo","jaja","jajaja",
                "jajajaja","hablas","espanol","mision","mazmorra","calabozo","vendo","compro","quiere",
                "pueden","necesito","tenemos","hacemos","entrar","salir","listo","listos","perdon",
                "disculpa","adios","hasta","manana","noche","tarde","claro","verdad","siempre","nunca",
                // French
                "bonjour","salut","coucou","merci","comment","pourquoi","avec","dans","pour","mais",
                "vous","nous","sont","cest","jai","veux","peux","quoi","oui","tres","bien","rien",
                "quel","quelle","faire","allez","mdr","ptdr","dsl","stp","svp","bonsoir","desole",
                "donjon","guilde","equipe","besoin","aide","quelquun","maintenant","toujours","jamais",
                "aussi","peut","etre","suis","viens","attends","demain","bonne","soiree","vraiment",
                "peux","savez","sais","crois","pense","aller","venir","acheter","vendre","combien",
                // Portuguese
                "ola","obrigado","obrigada","voce","voces","tudo","muito","tambem","agora","alguem",
                "tenho","posso","ajuda","valeu","falou","mano","bora","blz","vlw","flw","tamo","junto",
                "kkkk","kkkkk","rsrs","nao","entao","onde","comigo","contigo","preciso","fazer",
                "vamos","beleza","desculpa","tchau","ate","amanha","noite","verdade","sempre","nunca",
                // German
                "hallo","danke","bitte","wie","warum","wann","wer","nicht","auch","aber","oder","und",
                "ich","dich","mich","wir","ihr","sind","haben","kann","kannst","willst","hilfe","heute",
                "jetzt","schon","noch","immer","sehr","gut","guten","morgen","abend","tschuss","moin",
                "servus","genau","alles","klar","jemand","gruppe","brauche","machen","gehen","komm",
                // Italian
                "ciao","grazie","prego","dove","quando","perche","sono","siamo","voglio","qualcuno",
                "aiuto","anche","tutto","niente","sempre","adesso","molto","bene","allora","andiamo",
                "aspetta","scusa","buongiorno","buonasera","vogliamo","posso","possiamo","fare",
                // Indonesian / Malay
                "terima","kasih","makasih","tolong","tidak","bisa","mau","sudah","belum","dimana",
                "kapan","siapa","kenapa","bagaimana","apa","ini","itu","saya","kamu","kita","mereka",
                "dengan","untuk","dari","yang","juga","lagi","banget","wkwk","wkwkwk","selamat",
                "pagi","malam","ayo","yuk","bentar","tunggu","bantu","ikut","gabung","jual","beli",
                // Tagalog (intentionally excludes "tara" which is a Mabinogi town)
                "salamat","kumusta","kamusta","hindi","pwede","puwede","gusto","saan","kailan","sino",
                "bakit","paano","ano","ako","ikaw","tayo","kami","sila","naman","talaga","sobra",
                "teka","sandali","tulungan","tulong","wala","meron","mayroon","opo","pasensya","oo",
                // Polish / Turkish common chat words
                "czesc","dzieki","prosze","gdzie","kiedy","dlaczego","mozemy","ktos","pomocy","teraz",
                "merhaba","tesekkur","tesekkurler","lutfen","nasil","nerede","neden","yardim","tamam",
                // Romanized Korean / Japanese
                "annyeong","annyeonghaseyo","gamsahamnida","kamsahamnida","gomawo","mianhae",
                "joesonghamnida","saranghae","daebak","aigoo","konnichiwa","konbanwa","ohayou",
                "arigato","arigatou","sumimasen","gomen","gomennasai","yoroshiku","otsukare",
                "sugoi","kawaii","daijoubu","wakarimashita","onegaishimasu","itadakimasu","sayonara"
            };

            LatinWordStats stats{};
            std::string cur;
            bool curHasDigit = false;

            auto flushWord = [&]() {
                if (cur.size() >= 2 && !curHasDigit) {
                    ++stats.wordCount;
                    if (kStrongForeignLatin.find(cur) != kStrongForeignLatin.end()) {
                        ++stats.strongForeignHits;
                    }
                    else if (kCommonEnglishAndMabi.find(cur) != kCommonEnglishAndMabi.end() ||
                        hasEnglishSuffix(cur))
                    {
                        ++stats.englishHits;
                    }
                }
                cur.clear();
                curHasDigit = false;
            };

            for (unsigned char c : utf8Text) {
                if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z')) {
                    cur.push_back(static_cast<char>(std::tolower(c)));
                }
                else if (c == '\'' && !cur.empty()) {
                    cur.push_back('\'');
                }
                else if (c >= '0' && c <= '9') {
                    curHasDigit = true;
                    cur.push_back(static_cast<char>(c));
                }
                else {
                    flushWord();
                }
            }
            flushWord();
            return stats;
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

        void appendUtf8Codepoint(std::string& out, uint32_t cp) {
            if (cp < 0x80) {
                out.push_back(static_cast<char>(cp));
            }
            else if (cp < 0x800) {
                out.push_back(static_cast<char>(0xC0 | (cp >> 6)));
                out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
            }
            else if (cp < 0x10000) {
                out.push_back(static_cast<char>(0xE0 | (cp >> 12)));
                out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
                out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
            }
            else if (cp <= 0x10FFFF) {
                out.push_back(static_cast<char>(0xF0 | (cp >> 18)));
                out.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
                out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
                out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
            }
        }

        // Normalizes smart/typographic punctuation (which renders as '?' in MabiPro's bitmap smallfont)
        // and, for Latin-script target languages, folds accented Latin characters (Latin-1 + Latin Extended-A)
        // to plain ASCII so MabiPro's bitmap chat overlay never displays '?' in ES/FR/DE/PT/IT/PL/TR output.
        std::string foldForMabiChatFont(const std::string& utf8Text, const std::string& targetLang) {
            const bool foldLatin = isLatinScriptLanguage(targetLang);
            const bool isGerman = (targetLang == "de");
            const auto cps = decodeUtf8(utf8Text);

            std::string out;
            out.reserve(utf8Text.size() + 8);

            for (uint32_t cp : cps) {
                if (cp < 0x80) {
                    out.push_back(static_cast<char>(cp));
                    continue;
                }

                // Universal typographic punctuation / invisible char cleanup (prevents '?' in bitmap chat for all languages)
                switch (cp) {
                case 0x00A0: case 0x2000: case 0x2001: case 0x2002: case 0x2003:
                case 0x2004: case 0x2005: case 0x2006: case 0x2007: case 0x2008:
                case 0x2009: case 0x200A: case 0x202F: case 0x205F:
                    out.push_back(' '); continue;
                case 0x200B: case 0x200C: case 0x200D: case 0xFEFF:
                    continue;
                case 0x2018: case 0x2019: case 0x201A: case 0x201B: case 0x2032:
                    out.push_back('\''); continue;
                case 0x201C: case 0x201D: case 0x201E: case 0x201F: case 0x2033:
                case 0x00AB: case 0x00BB:
                    out.push_back('"'); continue;
                case 0x2010: case 0x2011: case 0x2012: case 0x2013: case 0x2014:
                case 0x2015: case 0x2212:
                    out.push_back('-'); continue;
                case 0x2026:
                    out += "..."; continue;
                default:
                    break;
                }

                if (!foldLatin) {
                    appendUtf8Codepoint(out, cp);
                    continue;
                }

                // Drop Spanish inverted punctuation & combining diacritical marks (all become '?' in bitmap mode)
                if (cp == 0x00A1 || cp == 0x00BF || (cp >= 0x0300 && cp <= 0x036F)) {
                    continue;
                }

                // Standard German ASCII transliteration (ä->ae, ö->oe, ü->ue, ß->ss)
                if (isGerman) {
                    switch (cp) {
                    case 0x00C4: out += "Ae"; continue;
                    case 0x00D6: out += "Oe"; continue;
                    case 0x00DC: out += "Ue"; continue;
                    case 0x00E4: out += "ae"; continue;
                    case 0x00F6: out += "oe"; continue;
                    case 0x00FC: out += "ue"; continue;
                    default: break;
                    }
                }

                // Latin-1 Supplement (U+00C0..U+00FF) & Latin Extended-A (U+0100..U+017F)
                switch (cp) {
                case 0x00C0: case 0x00C1: case 0x00C2: case 0x00C3: case 0x00C4: case 0x00C5:
                case 0x0100: case 0x0102: case 0x0104:
                    out.push_back('A'); continue;
                case 0x00E0: case 0x00E1: case 0x00E2: case 0x00E3: case 0x00E4: case 0x00E5:
                case 0x0101: case 0x0103: case 0x0105:
                    out.push_back('a'); continue;
                case 0x00C6: out += "AE"; continue;
                case 0x00E6: out += "ae"; continue;
                case 0x00C7: case 0x0106: case 0x0108: case 0x010A: case 0x010C:
                    out.push_back('C'); continue;
                case 0x00E7: case 0x0107: case 0x0109: case 0x010B: case 0x010D:
                    out.push_back('c'); continue;
                case 0x00D0: case 0x010E: case 0x0110:
                    out.push_back('D'); continue;
                case 0x00F0: case 0x010F: case 0x0111:
                    out.push_back('d'); continue;
                case 0x00C8: case 0x00C9: case 0x00CA: case 0x00CB:
                case 0x0112: case 0x0114: case 0x0116: case 0x0118: case 0x011A:
                    out.push_back('E'); continue;
                case 0x00E8: case 0x00E9: case 0x00EA: case 0x00EB:
                case 0x0113: case 0x0115: case 0x0117: case 0x0119: case 0x011B:
                    out.push_back('e'); continue;
                case 0x011C: case 0x011E: case 0x0120: case 0x0122:
                    out.push_back('G'); continue;
                case 0x011D: case 0x011F: case 0x0121: case 0x0123:
                    out.push_back('g'); continue;
                case 0x0124: case 0x0126:
                    out.push_back('H'); continue;
                case 0x0125: case 0x0127:
                    out.push_back('h'); continue;
                case 0x00CC: case 0x00CD: case 0x00CE: case 0x00CF:
                case 0x0128: case 0x012A: case 0x012C: case 0x012E: case 0x0130:
                    out.push_back('I'); continue;
                case 0x00EC: case 0x00ED: case 0x00EE: case 0x00EF:
                case 0x0129: case 0x012B: case 0x012D: case 0x012F: case 0x0131:
                    out.push_back('i'); continue;
                case 0x0132: out += "IJ"; continue;
                case 0x0133: out += "ij"; continue;
                case 0x0134: out.push_back('J'); continue;
                case 0x0135: out.push_back('j'); continue;
                case 0x0136: out.push_back('K'); continue;
                case 0x0137: case 0x0138: out.push_back('k'); continue;
                case 0x0139: case 0x013B: case 0x013D: case 0x013F: case 0x0141:
                    out.push_back('L'); continue;
                case 0x013A: case 0x013C: case 0x013E: case 0x0140: case 0x0142:
                    out.push_back('l'); continue;
                case 0x00D1: case 0x0143: case 0x0145: case 0x0147:
                    out.push_back('N'); continue;
                case 0x00F1: case 0x0144: case 0x0146: case 0x0148: case 0x0149:
                    out.push_back('n'); continue;
                case 0x00D2: case 0x00D3: case 0x00D4: case 0x00D5: case 0x00D6: case 0x00D8:
                case 0x014C: case 0x014E: case 0x0150:
                    out.push_back('O'); continue;
                case 0x00F2: case 0x00F3: case 0x00F4: case 0x00F5: case 0x00F6: case 0x00F8:
                case 0x014D: case 0x014F: case 0x0151:
                    out.push_back('o'); continue;
                case 0x0152: out += "OE"; continue;
                case 0x0153: out += "oe"; continue;
                case 0x0154: case 0x0156: case 0x0158:
                    out.push_back('R'); continue;
                case 0x0155: case 0x0157: case 0x0159:
                    out.push_back('r'); continue;
                case 0x015A: case 0x015C: case 0x015E: case 0x0160:
                    out.push_back('S'); continue;
                case 0x015B: case 0x015D: case 0x015F: case 0x0161: case 0x017F:
                    out.push_back('s'); continue;
                case 0x00DF: out += "ss"; continue;
                case 0x1E9E: out += "SS"; continue;
                case 0x0162: case 0x0164: case 0x0166:
                    out.push_back('T'); continue;
                case 0x0163: case 0x0165: case 0x0167:
                    out.push_back('t'); continue;
                case 0x00D9: case 0x00DA: case 0x00DB: case 0x00DC:
                case 0x0168: case 0x016A: case 0x016C: case 0x016E: case 0x0170: case 0x0172:
                    out.push_back('U'); continue;
                case 0x00F9: case 0x00FA: case 0x00FB: case 0x00FC:
                case 0x0169: case 0x016B: case 0x016D: case 0x016F: case 0x0171: case 0x0173:
                    out.push_back('u'); continue;
                case 0x0174: out.push_back('W'); continue;
                case 0x0175: out.push_back('w'); continue;
                case 0x00DD: case 0x0176: case 0x0178:
                    out.push_back('Y'); continue;
                case 0x00FD: case 0x00FF: case 0x0177:
                    out.push_back('y'); continue;
                case 0x0179: case 0x017B: case 0x017D:
                    out.push_back('Z'); continue;
                case 0x017A: case 0x017C: case 0x017E:
                    out.push_back('z'); continue;
                default:
                    appendUtf8Codepoint(out, cp);
                    break;
                }
            }

            return trimAscii(out);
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
        resolveRuntimeApis();
        installMessengerHook();
        installOutgoingHooks();

        UserCommands::setTranslateCommandHandler([this](const std::wstring& args) {
            return handleTranslateCommand(args);
        });

        m_workers.reserve(kWorkerThreadCount);
        for (size_t i = 0; i < kWorkerThreadCount; ++i) {
            m_workers.emplace_back(&ChatTranslator::workerLoop, this);
        }
    }

    ChatTranslator::~ChatTranslator() {
        UserCommands::setTranslateCommandHandler({});
        m_gameSendHook.reset();
        m_messengerSendHook.reset();
        m_messengerDtorHook.reset();
        m_messengerRecvHook.reset();

        m_stopping.store(true);
        m_queueCv.notify_all();
        {
            std::lock_guard<std::mutex> lock(m_warmupMutex);
            if (m_warmupRequest) {
                WinHttpCloseHandle(m_warmupRequest);
                m_warmupRequest = nullptr;
            }
        }
        if (m_warmupThread.joinable()) {
            m_warmupThread.join();
        }
        for (auto& w : m_workers) {
            if (w.joinable()) {
                w.join();
            }
        }
        m_workers.clear();
        if (g_chatTranslator == this) {
            g_chatTranslator = nullptr;
        }
    }

    void ChatTranslator::resolveRuntimeApis() {
        HMODULE hEsl = GetModuleHandleA("ESL.dll");
        HMODULE hMint = GetModuleHandleA("Mint.dll");
        HMODULE hPleione = GetModuleHandleA("Pleione.dll");

        if (hEsl != nullptr) {
            g_eslWStrCtor = reinterpret_cast<EslWStrCtorFn>(
                GetProcAddress(hEsl, "??0?$CStringT@_WVunicode_string_trait@esl@@Vunicode_string_implement@2@@esl@@QEAA@PEB_W@Z"));
            g_eslWStrDefaultCtor = reinterpret_cast<EslWStrDefaultCtorFn>(
                GetProcAddress(hEsl, "??0?$CStringT@_WVunicode_string_trait@esl@@Vunicode_string_implement@2@@esl@@QEAA@XZ"));
            g_eslWStrDtor = reinterpret_cast<EslWStrDtorFn>(
                GetProcAddress(hEsl, "??1?$CStringT@_WVunicode_string_trait@esl@@Vunicode_string_implement@2@@esl@@QEAA@XZ"));
            g_eslWStrContent = reinterpret_cast<EslWStrContentFn>(
                GetProcAddress(hEsl, "?GetSafeContent@?$CStringT@_WVunicode_string_trait@esl@@Vunicode_string_implement@2@@esl@@QEBAPEB_WXZ"));
        }

        if (hMint != nullptr) {
            g_cmsgCtorOpRecv = reinterpret_cast<CMsgCtorOpRecvFn>(
                GetProcAddress(hMint, "??0CMessage@mint@@QEAA@K_K@Z"));
            g_cmsgCtorOp = reinterpret_cast<CMsgCtorOpFn>(
                GetProcAddress(hMint, "??0CMessage@mint@@QEAA@K@Z"));
            g_cmsgDtor = reinterpret_cast<CMsgDtorFn>(
                GetProcAddress(hMint, "??1CMessage@mint@@UEAA@XZ"));
            g_cmsgGetOp = reinterpret_cast<CMsgGetOpFn>(
                GetProcAddress(hMint, "?GetMessageClass@CMessage@mint@@QEBAKXZ"));
            g_cmsgGetRecvId = reinterpret_cast<CMsgGetRecvIdFn>(
                GetProcAddress(hMint, "?GetReceiverId@CMessage@mint@@QEBA_KXZ"));
            g_cmsgGetFieldCount = reinterpret_cast<CMsgGetFieldCountFn>(
                GetProcAddress(hMint, "?GetFieldCount@CMessage@mint@@QEBAKXZ"));
            g_cmsgResetRead = reinterpret_cast<CMsgResetReadFn>(
                GetProcAddress(hMint, "?ResetReadingOffset@CMessage@mint@@QEAAAEAV12@XZ"));
            g_cmsgReadU8 = reinterpret_cast<CMsgReadU8Fn>(
                GetProcAddress(hMint, "?ReadU8@CMessage@mint@@QEAAEXZ"));
            g_cmsgReadU64 = reinterpret_cast<CMsgReadU64Fn>(
                GetProcAddress(hMint, "?ReadU64@CMessage@mint@@QEAA_KXZ"));
            g_cmsgReadString = reinterpret_cast<CMsgReadStringFn>(
                GetProcAddress(hMint, "?ReadString@CMessage@mint@@QEAA?BV?$CStringT@_WVunicode_string_trait@esl@@Vunicode_string_implement@2@@esl@@XZ"));
            g_cmsgWriteU8 = reinterpret_cast<CMsgWriteU8Fn>(
                GetProcAddress(hMint, "?WriteU8@CMessage@mint@@QEAAAEAV12@E@Z"));
            g_cmsgWriteU64 = reinterpret_cast<CMsgWriteU64Fn>(
                GetProcAddress(hMint, "?WriteU64@CMessage@mint@@QEAAAEAV12@_K@Z"));
            g_cmsgWriteString = reinterpret_cast<CMsgWriteStringFn>(
                GetProcAddress(hMint, "?WriteString@CMessage@mint@@QEAAAEAV12@AEBV?$CStringT@_WVunicode_string_trait@esl@@Vunicode_string_implement@2@@esl@@@Z"));
        }

        if (hPleione != nullptr) {
            // 700.2 x64: the Pleione export
            //   ?s_pInstanceBlock@?$TSingleton@VCInterfaceMgr@pleione@@@esl@@0PAEA
            // no longer exists (Pleione exports only 48 symbols: only CAccount/CPleione remain).
            // The interface-manager singleton pointer is now the module global at RVA 0xD40178
            // (VA 0x180d300b0): the TSingleton<CInterfaceMgr> allocator (Pleione 0x18002e6c8)
            // operator_new's 0x1b8 bytes and stores the object pointer there; 700.2 code loads
            // its value (e.g. CMessengerClientImpl::OnMessage 0x180144a51 `mov rsi,[0x180d300b0]`,
            // then passes rsi as showChatLine's first arg — showChatLine reads [rcx+0x48] /
            // [rcx+0x60]). Keep the address of the pointer global; printLocalChat dereferences it.
            g_interfaceMgr = reinterpret_cast<void**>(reinterpret_cast<uintptr_t>(hPleione) + 0xD40178);

            // The add-chat-line function (shown lines / command echo): 700.2 x64 Pleione 0x18049c16a
            // (FUN_18049c16a, 307 bytes). Entry pattern; ChatLog hooks the same entry, so if its
            // prologue has been patched, fall back to the body pattern (0x19 past the entry:
            // cmp byte ptr [rcx+0x48],0 / jne ...) and step back.
            if (auto showChatLine = scan("Pleione.dll",
                "55 41 57 41 56 56 57 53 48 83 EC 58 48 8D 6C 24 50 48 C7 45 00 FE FF FF FF 80 79 48 00 0F 85")) {
                g_showChatLine = reinterpret_cast<ShowChatLineFn>(*showChatLine);
            }
            else if (auto body = scan("Pleione.dll",
                "80 79 48 00 0F 85 ? ? ? ? 48 8B 05 ? ? ? ? 80 B8 91 04 00 00 01")) {
                g_showChatLine = reinterpret_cast<ShowChatLineFn>(*body - 0x19);
            }

            if (g_showChatLine == nullptr) {
                log("[ChatTranslator] Couldn't find the chat line function; the translation echo and chat command replies won't show in chat.");
            }
        }

        m_runtimeApisReady = (
            g_eslWStrCtor != nullptr && g_eslWStrDefaultCtor != nullptr &&
            g_eslWStrDtor != nullptr && g_eslWStrContent != nullptr &&
            g_cmsgCtorOpRecv != nullptr && g_cmsgCtorOp != nullptr &&
            g_cmsgDtor != nullptr && g_cmsgGetOp != nullptr &&
            g_cmsgGetRecvId != nullptr && g_cmsgGetFieldCount != nullptr &&
            g_cmsgResetRead != nullptr && g_cmsgReadU8 != nullptr &&
            g_cmsgReadU64 != nullptr && g_cmsgReadString != nullptr &&
            g_cmsgWriteU8 != nullptr && g_cmsgWriteU64 != nullptr &&
            g_cmsgWriteString != nullptr);
    }

    void ChatTranslator::installOutgoingHooks() {
        if (!m_runtimeApisReady) {
            log("[ChatTranslator] Missing ESL/Mint exports; outgoing chat translation unavailable.");
            return;
        }

        // pleione::CGameClient::Send(mint::CMessage msg)
        // Covers outgoing Normal (21100), Whisper (21107), Global (21109), and Party (36520) chat.
        // 700.2 x64: Pleione 0x180147c38 (FUN_180147c38, 184 bytes) — analogue of the old x86
        // FUN_638cc959: checks the disconnected byte at this+0xE0 (x86 this+0x70), serializes the
        // CMessage via mint::CMessage::GetStreamLength / WriteToNetworkBuffer, logs with
        // COptimizationLog::RegisterSendMessage, then sends the packet with FUN_180147bce.
        // Entry pattern verified: 1 hit at 0x180147c38 in Pleione.dll.
        auto gameSend = scan("Pleione.dll",
            "55 56 57 48 83 EC 40 48 8D 6C 24 40 48 C7 45 F8 FE FF FF FF "
            "80 B9 E0 00 00 00 00 74 07 31 F6 E9 ? ? ? ? 48 89 CE 48 89 55 E8 48 89 D1 FF 15 ? ? ? ? 89 C7");
        if (gameSend) {
            const uintptr_t gameSendAddr = *gameSend;
            m_gameSendHook = std::make_unique<FunctionHook>(gameSendAddr, reinterpret_cast<uintptr_t>(&hookedGameClientSend));
            if (!m_gameSendHook->isValid()) {
                log("[ChatTranslator] Failed to hook CGameClient::Send at %p.", (void*)gameSendAddr);
                m_gameSendHook.reset();
            }
            else {
                log("[ChatTranslator] Hooked CGameClient::Send at %p.", (void*)gameSendAddr);
            }
        }
        else {
            log("[ChatTranslator] Failed to find CGameClient::Send; outgoing game chat translation unavailable.");
        }

        // pleione::CMessengerClient::Send(mint::CMessage msg)
        // Covers outgoing Friend Chat (50024), Guild Chat (50030), and Guild Alliance Chat (50064).
        // 700.2 x64: Pleione 0x180850840 (FUN_180850840, 123 bytes) — analogue of the old x86
        // FUN_63cd3920: GetStreamLength -> operator new -> WriteToNetworkBuffer ->
        // FUN_180850740(this, buf, len, 0, 1) (the session send shared by all 26 messenger opcode
        // wrappers, including 0xC368/0xC36E/0xC390 = 50024/50030/50064) -> delete[] -> ~CMessage.
        // Entry pattern verified: 1 hit at 0x180850840 in Pleione.dll.
        auto msgSend = scan("Pleione.dll",
            "55 56 57 53 48 83 EC 38 48 8D 6C 24 30 48 C7 45 00 FE FF FF FF "
            "48 89 CE 48 89 55 F8 48 89 D1 FF 15 ? ? ? ? 89 C3 89 C1 E8 ? ? ? ? 48 89 C7 48 8B 4D F8 48 89 C2 41 89 D8");
        if (msgSend) {
            const uintptr_t msgSendAddr = *msgSend;
            m_messengerSendHook = std::make_unique<FunctionHook>(msgSendAddr, reinterpret_cast<uintptr_t>(&hookedMessengerClientSend));
            if (!m_messengerSendHook->isValid()) {
                log("[ChatTranslator] Failed to hook CMessengerClient::Send at %p.", (void*)msgSendAddr);
                m_messengerSendHook.reset();
            }
            else {
                log("[ChatTranslator] Hooked CMessengerClient::Send at %p.", (void*)msgSendAddr);
            }
        }
        else {
            log("[ChatTranslator] Failed to find CMessengerClient::Send; outgoing Guild/Friend chat translation unavailable.");
        }
    }

    void ChatTranslator::installMessengerHook() {
        // pleione::CMessengerClient::OnReceive(const void* buf, unsigned long size)
        // 700.2 x64: Pleione 0x1801412f6 (FUN_1801412f6, 100 bytes). The pattern starts at the
        // function entry (no prologue offset needed any more).
        auto bodyAddr = scan("Pleione.dll",
            "55 41 56 56 57 53 48 83 EC 40 48 8D 6C 24 40 48 C7 45 F8 FE FF FF FF 44 89 C7 48 89 D3 48 89 CE 4C 8D 75 E0");
        if (!bodyAddr) {
            log("[ChatTranslator] Failed to find CMessengerClient::OnReceive; Friend/Guild chat translation unavailable.");
            return;
        }
        const uintptr_t addr = *bodyAddr;
        m_messengerRecvHook = std::make_unique<FunctionHook>(addr, reinterpret_cast<uintptr_t>(&hookedMessengerReceive));
        if (!m_messengerRecvHook->isValid()) {
            log("[ChatTranslator] Failed to hook CMessengerClient::OnReceive at %p.", (void*)addr);
            m_messengerRecvHook.reset();
        }
        else {
            log("[ChatTranslator] Hooked CMessengerClient::OnReceive at %p.", (void*)addr);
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
            {
                std::lock_guard<std::mutex> lock(m_messengerReplayMutex);
                m_messengerReplayQueue.clear();
            }
            {
                std::lock_guard<std::mutex> lock(m_outgoingReplayMutex);
                m_outgoingReplayQueue.erase(
                    std::remove_if(m_outgoingReplayQueue.begin(), m_outgoingReplayQueue.end(),
                        [clientSelf](const OutgoingReplay& r) {
                            return r.isMessenger && r.clientSelf == clientSelf;
                        }),
                    m_outgoingReplayQueue.end());
            }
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
        std::string targetLangCode = cfg.get("ChatTranslator.TargetLanguageCode").value_or("");
        int codeIdx = findLanguageIndexByCode(targetLangCode);
        if (codeIdx >= 0) {
            m_targetLangIndex = codeIdx;
        }
        else {
            int legacyIdx = cfg.get<int>("ChatTranslator.TargetLanguage").value_or(0);
            // Map legacy pre-trim indices (0..9 unchanged; 12..16 shifted down by 2 after removing vi/th)
            if (legacyIdx >= 0 && legacyIdx <= 9) {
                m_targetLangIndex = legacyIdx;
            }
            else if (legacyIdx == 12) { m_targetLangIndex = findLanguageIndexByCode("id"); }
            else if (legacyIdx == 13) { m_targetLangIndex = findLanguageIndexByCode("it"); }
            else if (legacyIdx == 14) { m_targetLangIndex = findLanguageIndexByCode("tl"); }
            else if (legacyIdx == 15) { m_targetLangIndex = findLanguageIndexByCode("pl"); }
            else if (legacyIdx == 16) { m_targetLangIndex = findLanguageIndexByCode("tr"); }
            else { m_targetLangIndex = 0; }
            if (m_targetLangIndex < 0 || m_targetLangIndex >= kLanguageCount) {
                m_targetLangIndex = 0;
            }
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
        m_srcOtherLanguages = cfg.get<bool>("ChatTranslator.SrcOtherLanguages").value_or(true);
        m_skipOwnMessages = cfg.get<bool>("ChatTranslator.SkipOwn").value_or(true);
        m_showLangTag = cfg.get<bool>("ChatTranslator.ShowLangTag").value_or(true);
        m_keepOriginal = cfg.get<bool>("ChatTranslator.KeepOriginal").value_or(false);

        m_outgoingEnabled = cfg.get<bool>("ChatTranslator.Outgoing.Enabled").value_or(false);
        m_outgoingEcho = cfg.get<bool>("ChatTranslator.Outgoing.Echo").value_or(false);
        std::string outLangCode = cfg.get("ChatTranslator.Outgoing.Language").value_or("");
        int outIdx = findLanguageIndexByCode(outLangCode);
        m_outgoingLangIndex = (outIdx >= 0) ? outIdx : m_targetLangIndex;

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

        if (static_cast<Provider>(m_providerIndex) == Provider::LocalAI &&
            (m_isEnabled || m_outgoingEnabled))
        {
            requestLocalAiWarmup();
        }
    }

    void ChatTranslator::onConfigSave(Config& cfg) {
        cfg.set<bool>("ChatTranslator.Enabled", m_isEnabled);
        cfg.set<int>("ChatTranslator.TargetLanguage", m_targetLangIndex);
        cfg.set("ChatTranslator.TargetLanguageCode", std::string(kLanguages[m_targetLangIndex].code));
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
        cfg.set<bool>("ChatTranslator.SrcOtherLanguages", m_srcOtherLanguages);
        cfg.set<bool>("ChatTranslator.SkipOwn", m_skipOwnMessages);
        cfg.set<bool>("ChatTranslator.ShowLangTag", m_showLangTag);
        cfg.set<bool>("ChatTranslator.KeepOriginal", m_keepOriginal);

        cfg.set<bool>("ChatTranslator.Outgoing.Enabled", m_outgoingEnabled);
        cfg.set("ChatTranslator.Outgoing.Language", std::string(kLanguages[m_outgoingLangIndex].code));
        cfg.set<bool>("ChatTranslator.Outgoing.Echo", m_outgoingEcho);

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
            // Verify CMessengerClient is still connected. 700.2 x64: state dword is at +0x48
            // (CMessengerClientImpl; was +0x24). Verified enum (Pleione): 1 = disconnected/initial
            // (set by 0x180141392; 0x1801400b0 transitions 1 -> 2 on connect), 2 = connecting,
            // 3 = connected-pre-login (0x180141384), 4 = login sent (0x180140128), 5 = in-game
            // logged in (set by 0x1801431e8 on the login reply; required by the guild/friend send
            // wrappers 0x1801403e0/0x180140516), 6 = error. Skip replay while disconnected (1).
            if (*reinterpret_cast<const uint32_t*>(reinterpret_cast<const uint8_t*>(item.clientSelf) + 0x48) == 1) {
                continue;
            }
            m_inMessengerReplay = true;
            orig(item.clientSelf, item.packet.data(), static_cast<unsigned long>(item.packet.size()));
            m_inMessengerReplay = false;
        }
    }

    void ChatTranslator::printLocalChat(const std::wstring& message) const {
        if (g_interfaceMgr == nullptr || g_showChatLine == nullptr ||
            g_eslWStrCtor == nullptr || g_eslWStrDefaultCtor == nullptr || g_eslWStrDtor == nullptr) {
            return;
        }
        // 700.2 x64: g_interfaceMgr holds the address of the Pleione global at 0x180d300b0 that
        // contains the CInterfaceMgr* (see resolveRuntimeApis); showChatLine's callers load its
        // value (e.g. 0x180144a51 `mov rsi,[0x180d300b0]`), so dereference it here.
        void* interfaceMgr = (g_interfaceMgr != nullptr) ? *g_interfaceMgr : nullptr;
        if (interfaceMgr == nullptr) {
            return;
        }

        uintptr_t name[4]{};
        uintptr_t text[4]{};
        uintptr_t extra[4]{};

        g_eslWStrCtor(name, L"<Kanan>");
        g_eslWStrCtor(text, message.c_str());
        g_eslWStrDefaultCtor(extra);
        g_showChatLine(interfaceMgr, name, text, 0, 0, extra, 0);
        g_eslWStrDtor(extra);
        g_eslWStrDtor(text);
        g_eslWStrDtor(name);
    }

    std::wstring ChatTranslator::handleTranslateCommand(const std::wstring& args) {
        std::string trimmed = trimAscii(narrow(args));
        std::string lower = toLowerAscii(trimmed);
        const std::wstring pfx = UserCommands::getWidePrefix();

        if (lower.empty() || lower == "status" || lower == "help" || lower == "?") {
            const auto& cur = kLanguages[m_outgoingLangIndex];
            if (m_outgoingEnabled) {
                return L"Outgoing translation: ON -> " + widen(cur.label) + L" [" + widen(cur.shortTag) +
                    L"]. Usage: " + pfx + L"tr <lang> (en/ko/ja/zh/tw/es/fr/de/pt/ru/id/it/tl/pl/tr), " +
                    pfx + L"tr off, " + pfx + L"tr reset";
            }
            return L"Outgoing translation: OFF (selected: " + widen(cur.label) + L" [" + widen(cur.shortTag) +
                L"]). Usage: " + pfx + L"tr <lang> (en/ko/ja/zh/tw/es/fr/de/pt/ru/id/it/tl/pl/tr), " +
                pfx + L"tr on, " + pfx + L"tr off, " + pfx + L"tr reset";
        }

        if (lower == "on" || lower == "enable") {
            m_outgoingEnabled = true;
            if (static_cast<Provider>(m_providerIndex) == Provider::LocalAI) {
                requestLocalAiWarmup();
            }
            const auto& cur = kLanguages[m_outgoingLangIndex];
            return L"Outgoing translation: ON -> " + widen(cur.label) + L" [" + widen(cur.shortTag) +
                L"]. (Type " + pfx + L"tr off to disable)";
        }

        if (lower == "off" || lower == "stop" || lower == "disable" || lower == "none") {
            m_outgoingEnabled = false;
            return L"Outgoing translation: OFF.";
        }

        if (lower == "reset" || lower == "default" || lower == "sync") {
            m_outgoingLangIndex = m_targetLangIndex;
            m_outgoingEnabled = false;
            const auto& cur = kLanguages[m_outgoingLangIndex];
            return L"Outgoing translation reset to " + widen(cur.label) + L" [" + widen(cur.shortTag) + L"] and turned OFF.";
        }

        // Only inspect the first token in case of trailing text
        size_t sp = lower.find_first_of(" \t");
        std::string token = (sp == std::string::npos) ? lower : lower.substr(0, sp);
        int idx = resolveLanguageAlias(token);
        if (idx >= 0) {
            m_outgoingLangIndex = idx;
            m_outgoingEnabled = true;
            if (static_cast<Provider>(m_providerIndex) == Provider::LocalAI) {
                requestLocalAiWarmup();
            }
            const auto& cur = kLanguages[m_outgoingLangIndex];
            return L"Outgoing translation: ON -> " + widen(cur.label) + L" [" + widen(cur.shortTag) +
                L"]. (Type " + pfx + L"tr off to disable)";
        }

        return L"Unknown language '" + widen(token) +
            L"'. Supported: en, ko (kr), ja (jp), zh (cn), tw, es, fr, de, pt, ru, id, it, tl, pl, tr - or " +
            pfx + L"tr off / " + pfx + L"tr reset";
    }

    bool ChatTranslator::sendRebuiltOutgoingMessage(bool isMessenger, void* clientSelf, int op, uint64_t receiverId,
        uint8_t normalFlag, uint64_t sessionId, const std::wstring& whisperTarget,
        const std::string& utf8Text)
    {
        if (!m_runtimeApisReady || clientSelf == nullptr) {
            return false;
        }
        auto& hook = isMessenger ? m_messengerSendHook : m_gameSendHook;
        if (!hook) {
            return false;
        }
        auto orig = reinterpret_cast<ClientSendFn>(hook->getOriginal());
        if (!orig) {
            return false;
        }

        if (isMessenger) {
            if (clientSelf != m_activeMessengerClient) {
                return false;
            }
            // Verify CMessengerClient is still logged in. 700.2 x64: state dword at +0x48;
            // 5 = in-game logged in (set on the login reply by 0x1801431e8) — the guild/friend
            // send wrappers 0x1801403e0 (50030) and 0x180140516 (50064) gate on `== 5` too.
            if (*reinterpret_cast<const uint32_t*>(reinterpret_cast<const uint8_t*>(clientSelf) + 0x48) != 5) {
                return false;
            }
        }

        std::wstring wideText = widen(truncateUtf8(utf8Text, kMaxChatUtf8Bytes));
        if (wideText.size() > kMaxOutgoingWideChars) {
            wideText.resize(kMaxOutgoingWideChars);
        }

        RawCMessage outMsg{};
        if (isMessenger) {
            g_cmsgCtorOp(&outMsg, static_cast<uint32_t>(op));
        }
        else {
            g_cmsgCtorOpRecv(&outMsg, static_cast<uint32_t>(op), receiverId);
        }

        uintptr_t eslMsgStr[4]{};
        g_eslWStrCtor(eslMsgStr, wideText.c_str());

        if (op == 21100) {
            g_cmsgWriteU8(&outMsg, normalFlag);
            g_cmsgWriteString(&outMsg, eslMsgStr);
        }
        else if (op == 21107) {
            uintptr_t eslTargetStr[4]{};
            g_eslWStrCtor(eslTargetStr, whisperTarget.c_str());
            g_cmsgWriteString(&outMsg, eslTargetStr);
            g_cmsgWriteString(&outMsg, eslMsgStr);
            g_eslWStrDtor(eslTargetStr);
        }
        else if (op == 21109 || op == 36520 || op == 50030 || op == 50064) {
            g_cmsgWriteString(&outMsg, eslMsgStr);
        }
        else if (op == 50024) {
            g_cmsgWriteU64(&outMsg, sessionId);
            g_cmsgWriteString(&outMsg, eslMsgStr);
        }
        else {
            g_eslWStrDtor(eslMsgStr);
            g_cmsgDtor(&outMsg);
            return false;
        }

        g_eslWStrDtor(eslMsgStr);

        // orig is the x64 Send function: it takes the CMessage temp pointer in rdx and destroys
        // it (calls mint::CMessage::~CMessage) before returning, so outMsg must not be destroyed
        // again here.
        t_inOutgoingReplay = true;
        bool ok = orig(clientSelf, &outMsg);
        t_inOutgoingReplay = false;
        return ok;
    }

    void ChatTranslator::drainOutgoingReplayQueue() {
        std::deque<OutgoingReplay> local;
        {
            std::lock_guard<std::mutex> lock(m_outgoingReplayMutex);
            if (m_outgoingReplayQueue.empty()) {
                return;
            }
            local.swap(m_outgoingReplayQueue);
        }

        for (auto& item : local) {
            sendRebuiltOutgoingMessage(
                item.isMessenger, item.clientSelf, item.op, item.receiverId,
                item.normalFlag, item.sessionId, item.whisperTarget, item.finalUtf8);

            if (item.echo) {
                if (item.wasTranslated) {
                    std::wstring msg = L"[TR -> " + widen(tagForLangCode(item.targetLang)) + L"] " +
                        widen(item.finalUtf8) + L" (" + widen(item.originalUtf8) + L")";
                    printLocalChat(msg);
                }
                else if (!item.errorMsg.empty()) {
                    printLocalChat(L"[TR] Outgoing translation failed (" + widen(item.errorMsg) + L"), sent original.");
                }
            }
        }
    }

    bool ChatTranslator::handleGameClientSend(void* clientSelf, RawCMessage* msg) {
        return handleOutgoingSend(false, clientSelf, msg);
    }

    bool ChatTranslator::handleMessengerClientSend(void* clientSelf, RawCMessage* msg) {
        if (clientSelf != nullptr) {
            m_activeMessengerClient = clientSelf;
            ensureMessengerDtorHook(clientSelf);
        }
        return handleOutgoingSend(true, clientSelf, msg);
    }

    bool ChatTranslator::handleOutgoingSend(bool isMessenger, void* clientSelf, RawCMessage* msgPtr) {
        auto& hook = isMessenger ? m_messengerSendHook : m_gameSendHook;
        auto orig = hook ? reinterpret_cast<ClientSendFn>(hook->getOriginal()) : nullptr;
        if (msgPtr == nullptr) {
            return false;
        }
        if (!orig) {
            if (g_cmsgDtor) {
                g_cmsgDtor(msgPtr);
            }
            return false;
        }

        if (t_inOutgoingReplay || !m_runtimeApisReady) {
            // Pass the caller's message straight through; orig destroys it like the original Send.
            return orig(clientSelf, msgPtr);
        }

        RawCMessage& msg = *msgPtr;
        const uint32_t op = g_cmsgGetOp(&msg);
        bool isChatOp = false;
        if (!isMessenger) {
            isChatOp = (op == 21100 || op == 21107 || op == 21109 || op == 36520);
        }
        else {
            isChatOp = (op == 50024 || op == 50030 || op == 50064);
        }

        if (!isChatOp) {
            return orig(clientSelf, msgPtr);
        }

        const uint32_t fieldCount = g_cmsgGetFieldCount(&msg);
        const uint64_t receiverId = g_cmsgGetRecvId(&msg);
        uint8_t normalFlag = 0;
        uint64_t sessionId = 0;
        std::wstring whisperTarget;
        std::wstring wideBody;

        g_cmsgResetRead(&msg);
        if (op == 21100) { // Normal Say: U8 flag, String text (exactly 2 fields)
            if (fieldCount != 2) {
                g_cmsgResetRead(&msg);
                return orig(clientSelf, msgPtr);
            }
            normalFlag = g_cmsgReadU8(&msg);
            wideBody = readCMessageWideString(&msg);
        }
        else if (op == 21107) { // Whisper: String target, String text
            if (fieldCount < 2) {
                g_cmsgResetRead(&msg);
                return orig(clientSelf, msgPtr);
            }
            whisperTarget = readCMessageWideString(&msg);
            wideBody = readCMessageWideString(&msg);
        }
        else if (op == 21109 || op == 36520 || op == 50030 || op == 50064) { // Global / Party / Guild / Guild Alliance: String text
            if (fieldCount < 1) {
                g_cmsgResetRead(&msg);
                return orig(clientSelf, msgPtr);
            }
            wideBody = readCMessageWideString(&msg);
        }
        else if (op == 50024) { // Friend Chat: U64 sessionId, String text
            if (fieldCount < 2) {
                g_cmsgResetRead(&msg);
                return orig(clientSelf, msgPtr);
            }
            sessionId = g_cmsgReadU64(&msg);
            wideBody = readCMessageWideString(&msg);
        }
        g_cmsgResetRead(&msg);

        const std::string rawUtf8 = narrow(wideBody);

        // Always intercept .tr commands cleanly even if UserCommands ("Chat Commands") is disabled,
        // so .tr never leaks to other players.
        std::wstring trArgs;
        if (tryExtractTrCommandArgs(rawUtf8, trArgs)) {
            g_cmsgDtor(&msg);
            std::wstring reply = handleTranslateCommand(trArgs);
            if (!reply.empty()) {
                printLocalChat(reply);
            }
            return true;
        }

        if (!m_outgoingEnabled) {
            return orig(clientSelf, msgPtr);
        }

        // Respect per-channel toggles
        bool channelEnabled = false;
        switch (op) {
        case 21100: channelEnabled = m_translateNormal; break;
        case 21107: channelEnabled = m_translateWhisper; break;
        case 21109: channelEnabled = m_translateGlobal; break;
        case 36520: channelEnabled = m_translateParty; break;
        case 50030:
        case 50064: channelEnabled = m_translateGuild; break;
        case 50024: channelEnabled = m_translateFriend; break;
        default: break;
        }
        if (!channelEnabled) {
            return orig(clientSelf, msgPtr);
        }

        // Global chat typed from main input starts with '!' in Pleione (0x63c9dfb6 -> 0x63ab8e2c);
        // preserve that leading '!' while translating only the message body.
        std::string leadingPrefix;
        std::string bodyUtf8 = rawUtf8;
        if (op == 21109 && !bodyUtf8.empty() && bodyUtf8[0] == '!') {
            leadingPrefix = "!";
            bodyUtf8 = bodyUtf8.substr(1);
        }

        // Skip only commands, emotes, and non-letter text for outgoing chat (do NOT skip short
        // everyday words like "hi", "yes", "no", "ok", "bye", "ready" that the player wants translated).
        auto isOutgoingSkipped = [](const std::string& text) -> bool {
            std::string trimmed = trimAscii(text);
            if (trimmed.empty()) return true;
            char first = trimmed[0];
            if (first == '/' || first == '.' || first == '>') return true;
            const std::string pfx = UserCommands::getPrefix();
            if (!pfx.empty() && trimmed.size() > pfx.size() && trimmed.compare(0, pfx.size(), pfx) == 0 &&
                std::isalpha(static_cast<unsigned char>(trimmed[pfx.size()])))
            {
                return true;
            }
            for (const char* emote : kEmotes) {
                if (trimmed == emote) return true;
            }
            return !hasTranslatableLetters(trimmed);
        };

        if (isOutgoingSkipped(bodyUtf8)) {
            return orig(clientSelf, msgPtr);
        }

        const std::string targetLang = kLanguages[m_outgoingLangIndex].code;
        const std::string detected = detectSourceLanguage(bodyUtf8, targetLang);

        // If the target language is CJK and the player already typed in that exact CJK script, skip with 0ms delay!
        if (isCjkTargetCode(targetLang) && detected == targetLang) {
            return orig(clientSelf, msgPtr);
        }

        // Use exact CJK source when detected, otherwise "auto" so any Latin/Cyrillic/etc. input translates cleanly.
        const std::string sourceLang = (!detected.empty() && isCjkTargetCode(detected)) ? detected : std::string("auto");
        const std::string cacheKey = sourceLang + ">" + targetLang + "\n" + bodyUtf8;

        // Synchronous LRU cache hit -> rewrite and send immediately with 0ms delay!
        CacheEntry cached{};
        if (lookupCache(cacheKey, cached)) {
            if (cached.unchanged || cached.translatedText.empty()) {
                return orig(clientSelf, msgPtr);
            }
            const std::string folded = foldForMabiChatFont(cached.translatedText, targetLang);
            if (folded.empty()) {
                return orig(clientSelf, msgPtr);
            }
            const std::string finalUtf8 = leadingPrefix + folded;
            recordRecentOutgoingTranslation(finalUtf8, folded);
            g_cmsgDtor(&msg);
            bool sent = sendRebuiltOutgoingMessage(
                isMessenger, clientSelf, static_cast<int>(op), receiverId,
                normalFlag, sessionId, whisperTarget, finalUtf8);
            m_outgoingTranslatedCount.fetch_add(1);
            if (m_outgoingEcho) {
                std::wstring preview = L"[TR -> " + widen(tagForLangCode(targetLang)) + L"] " +
                    widen(finalUtf8) + L" (" + widen(bodyUtf8) + L")";
                printLocalChat(preview);
            }
            return sent;
        }

        // Priority-enqueue outgoing chat ahead of queued incoming chat so your own typed
        // messages never wait behind a burst of global/party messages.
        {
            std::lock_guard<std::mutex> lock(m_queueMutex);
            if (m_jobs.size() >= kMaxPendingJobs) {
                return orig(clientSelf, msgPtr);
            }

            PendingJob job{};
            job.isOutgoing = true;
            job.isMessenger = isMessenger;
            job.outgoingClient = clientSelf;
            job.op = static_cast<int>(op);
            job.outgoingReceiverId = receiverId;
            job.outgoingNormalFlag = normalFlag;
            job.outgoingSessionId = sessionId;
            job.outgoingWhisperTarget = std::move(whisperTarget);
            job.outgoingLeadingPrefix = std::move(leadingPrefix);
            job.outgoingEcho = m_outgoingEcho;
            job.originalText = bodyUtf8;
            job.sourceLang = sourceLang;
            job.targetLang = targetLang;
            job.provider = static_cast<Provider>(m_providerIndex);
            job.deeplKey = m_deeplKeyBuf;
            job.localAiUrl = m_localAiUrlBuf;
            job.localAiModel = m_localAiModelBuf;
            job.localAiKey = m_localAiKeyBuf;
            job.libreUrl = m_libreUrlBuf;
            job.libreKey = m_libreKeyBuf;
            enqueuePriorityJob(std::move(job));
        }

        // Consume original CMessage so nothing untranslated goes over the wire; worker ALWAYS replays.
        g_cmsgDtor(&msg);
        m_queueCv.notify_one();
        return true;
    }

    void ChatTranslator::recordRecentOutgoingTranslation(const std::string& fullSentUtf8, const std::string& bodyUtf8) {
        if (fullSentUtf8.empty() && bodyUtf8.empty()) {
            return;
        }
        const auto now = std::chrono::steady_clock::now();
        std::lock_guard<std::mutex> lock(m_recentOutgoingMutex);
        while (!m_recentOutgoingSent.empty() &&
            (m_recentOutgoingSent.size() >= 32 ||
             now - m_recentOutgoingSent.front().sentAt > std::chrono::seconds(15)))
        {
            m_recentOutgoingSent.pop_front();
        }
        m_recentOutgoingSent.push_back(RecentOutgoingEntry{ fullSentUtf8, bodyUtf8, now });
    }

    bool ChatTranslator::consumeRecentOutgoingEcho(const std::string& incomingUtf8, bool isOwnSender, bool hasSenderIdentity) {
        if (incomingUtf8.empty()) {
            return false;
        }
        // If we know the sender is definitively another player, never swallow their message.
        if (hasSenderIdentity && !isOwnSender) {
            return false;
        }
        const auto now = std::chrono::steady_clock::now();
        std::lock_guard<std::mutex> lock(m_recentOutgoingMutex);
        while (!m_recentOutgoingSent.empty() &&
            now - m_recentOutgoingSent.front().sentAt > std::chrono::seconds(15))
        {
            m_recentOutgoingSent.pop_front();
        }
        for (auto it = m_recentOutgoingSent.begin(); it != m_recentOutgoingSent.end(); ++it) {
            if (incomingUtf8 == it->fullText || (!it->bodyText.empty() && incomingUtf8 == it->bodyText)) {
                m_recentOutgoingSent.erase(it);
                return true;
            }
        }
        return false;
    }

    bool ChatTranslator::onWindow() {
        // No floating overlay UI - drain Messenger & Outgoing replays & keep local char name fresh on the main thread.
        drainMessengerReplayQueue();
        drainOutgoingReplayQueue();
        if (m_isEnabled || m_outgoingEnabled) {
            refreshLocalCharacterName();
        }
        return false;
    }

    void ChatTranslator::onUI() {
        if (!ImGui::TreeNode(getName().c_str())) {
            return;
        }

        ImGui::TextWrapped(
            "Automatically translates incoming and outgoing player messages across languages (including mixed-language "
            "and unaccented chat) before MabiPro displays or sends them. Messages already in your target language "
            "are skipped locally with 0ms delay and 0 network requests.");
        ImGui::Spacing();

        if (ImGui::Checkbox("Enable Chat Translator", &m_isEnabled)) {
            if (m_isEnabled && static_cast<Provider>(m_providerIndex) == Provider::LocalAI) {
                requestLocalAiWarmup();
            }
        }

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
                    if (static_cast<Provider>(m_providerIndex) == Provider::LocalAI &&
                        (m_isEnabled || m_outgoingEnabled))
                    {
                        requestLocalAiWarmup();
                    }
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
                            const std::string prevModel = curModel;
                            m_localAiCustomModel = false;
                            copyToBuf(m_localAiModelBuf, sizeof(m_localAiModelBuf), mi.name);
                            if (m_isEnabled || m_outgoingEnabled) {
                                const bool switched = (!prevModel.empty() && prevModel != mi.name);
                                requestLocalAiWarmup(switched, switched ? prevModel : std::string{});
                            }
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

            if (ImGui::TreeNode("Ollama Speed Tips###OllamaSpeedTips")) {
                ImGui::PushStyleColor(ImGuiCol_Text, ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled));
                ImGui::TextWrapped(
                    "Fastest models: qwen3.5:4b or translategemma:4b (~90-140ms, ~3GB VRAM). "
                    "Best accuracy: qwen3.5:9b (~200-280ms, ~5.5GB VRAM).");
                ImGui::Spacing();
                ImGui::TextWrapped(
                    "Recommended Windows env vars (restart Ollama from tray after setting):\n"
                    "  OLLAMA_KEEP_ALIVE=1h         Keep model in VRAM while playing\n"
                    "  OLLAMA_MAX_LOADED_MODELS=1   Keep only 1 model in VRAM at a time\n"
                    "  OLLAMA_FLASH_ATTENTION=1     Faster prompt eval, less VRAM\n"
                    "  OLLAMA_KV_CACHE_TYPE=q8_0    Smaller KV cache, no quality loss\n"
                    "  OLLAMA_NUM_PARALLEL=2        Batch 2 burst messages at once");
                ImGui::PopStyleColor();
                if (ImGui::Button("Copy PowerShell Setup Commands")) {
                    static constexpr const char* kOllamaSetupCmds =
                        "setx OLLAMA_KEEP_ALIVE 1h\r\n"
                        "setx OLLAMA_MAX_LOADED_MODELS 1\r\n"
                        "setx OLLAMA_FLASH_ATTENTION 1\r\n"
                        "setx OLLAMA_KV_CACHE_TYPE q8_0\r\n"
                        "setx OLLAMA_NUM_PARALLEL 2\r\n";
                    ImGui::SetClipboardText(kOllamaSetupCmds);
                    m_ollamaTipsCopiedUntil = std::chrono::steady_clock::now() + std::chrono::seconds(4);
                }
                if (std::chrono::steady_clock::now() < m_ollamaTipsCopiedUntil) {
                    ImGui::SameLine();
                    ImGui::TextColored(ImVec4(0.35f, 0.90f, 0.45f, 1.0f),
                        "Copied! Paste in PowerShell & restart Ollama.");
                }
                ImGui::TreePop();
            }
        }
        else if (prov == Provider::LibreTranslate) {
            ImGui::InputText("LibreTranslate URL", m_libreUrlBuf, sizeof(m_libreUrlBuf));
            ImGui::InputText("API Key (optional)", m_libreKeyBuf, sizeof(m_libreKeyBuf), ImGuiInputTextFlags_Password);
        }

        ImGui::Spacing();
        ImGui::Separator();
        ImGui::Spacing();
        ImGui::TextUnformatted("Outgoing Translation (What You Type):");
        if (!m_gameSendHook && !m_messengerSendHook) {
            ImGui::TextColored(ImVec4(0.95f, 0.40f, 0.35f, 1.0f),
                "Outgoing hooks unavailable (check kananLog.txt)");
        }
        else if (m_outgoingEnabled) {
            const auto& outOpt = kLanguages[m_outgoingLangIndex];
            ImGui::TextColored(ImVec4(0.35f, 0.90f, 0.45f, 1.0f),
                "ACTIVE: Speaking in %s [%s]", outOpt.label, outOpt.shortTag);
        }
        else {
            ImGui::TextDisabled("OFF (messages are sent as typed)");
        }

        if (ImGui::Checkbox("Enable Outgoing Translation", &m_outgoingEnabled)) {
            if (m_outgoingEnabled && static_cast<Provider>(m_providerIndex) == Provider::LocalAI) {
                requestLocalAiWarmup();
            }
        }

        if (ImGui::BeginCombo("Outgoing Language", kLanguages[m_outgoingLangIndex].label)) {
            for (int i = 0; i < kLanguageCount; ++i) {
                bool selected = (i == m_outgoingLangIndex);
                if (ImGui::Selectable(kLanguages[i].label, selected)) {
                    m_outgoingLangIndex = i;
                }
                if (selected) {
                    ImGui::SetItemDefaultFocus();
                }
            }
            ImGui::EndCombo();
        }

        if (ImGui::Button("Sync to Incoming Lang")) {
            m_outgoingLangIndex = m_targetLangIndex;
        }
        ImGui::SameLine();
        if (ImGui::Button("Reset & Turn Off")) {
            m_outgoingLangIndex = m_targetLangIndex;
            m_outgoingEnabled = false;
        }

        ImGui::Checkbox("Echo sent translation in local chat", &m_outgoingEcho);
        const std::string cmdPfx = UserCommands::getPrefix();
        ImGui::PushStyleColor(ImGuiCol_Text, ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled));
        ImGui::TextWrapped("Chat commands: %str <lang> (e.g. %str ko, %str ja, %str en, %str es) | %str reset | %str off (change prefix in Chat Commands)",
            cmdPfx.c_str(), cmdPfx.c_str(), cmdPfx.c_str(), cmdPfx.c_str(), cmdPfx.c_str(), cmdPfx.c_str(), cmdPfx.c_str());
        ImGui::PopStyleColor();

        ImGui::Spacing();
        ImGui::Separator();
        ImGui::Spacing();
        ImGui::TextUnformatted("Channels (Incoming & Outgoing):");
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
        ImGui::TextUnformatted("Options:");
        ImGui::Checkbox("Show language tag (e.g. [KR], [JP], [CN], [TW])", &m_showLangTag);
        ImGui::Checkbox("Keep original text in parentheses", &m_keepOriginal);
        ImGui::Checkbox("Skip my own messages", &m_skipOwnMessages);

        ImGui::Spacing();
        {
            const std::string curTargetCode = kLanguages[m_targetLangIndex].code;
            struct SrcFilterItem {
                const char* code;
                const char* label;
                bool* value;
            };
            const SrcFilterItem items[] = {
                { "ko",    "Korean (KR)",                 &m_srcKorean },
                { "ja",    "Japanese (JP)",               &m_srcJapanese },
                { "zh-CN", "Chinese Simplified (CN)",     &m_srcChineseSimp },
                { "zh-TW", "Chinese Traditional (TW/HK)", &m_srcChineseTrad },
                { "en",    "English (NA/EU)",             &m_srcEnglish },
            };

            bool anyFiltered = !m_srcOtherLanguages;
            for (const auto& item : items) {
                if (curTargetCode != item.code && !(*item.value)) {
                    anyFiltered = true;
                }
            }

            const char* filterHeader = anyFiltered
                ? "Source Language Filter (custom)###SrcLangFilter"
                : "Source Language Filter###SrcLangFilter";
            if (ImGui::TreeNode(filterHeader)) {
                ImGui::PushStyleColor(ImGuiCol_Text, ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled));
                ImGui::TextWrapped("All incoming languages are translated by default. Uncheck any language you already read.");
                ImGui::PopStyleColor();

                int shown = 0;
                for (const auto& item : items) {
                    if (curTargetCode == item.code) {
                        continue;
                    }
                    if ((shown % 2) == 1) {
                        ImGui::SameLine();
                    }
                    ImGui::Checkbox(item.label, item.value);
                    ++shown;
                }
                ImGui::Checkbox("All Other Languages (ES, FR, DE, PT, RU, IT, ID, PL, TR, etc.)", &m_srcOtherLanguages);
                ImGui::TreePop();
            }
        }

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
                enqueuePriorityJob(std::move(job));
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

        ImGui::TextDisabled("Status: %s | In: %u | Out: %u | Cached: %u | Errors: %u",
            statusCopy.c_str(), m_translatedCount.load(), m_outgoingTranslatedCount.load(),
            static_cast<unsigned>(cacheSize), m_errorCount.load());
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
        int cyrillic = 0;
        int thai = 0;
        int otherNonLatin = 0;
        int latinDiacritic = 0;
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
            else if (isCyrillic(cp)) {
                ++cyrillic;
            }
            else if (isThai(cp)) {
                ++thai;
            }
            else if (isOtherNonLatinLetter(cp)) {
                ++otherNonLatin;
            }
            else if (isLatinDiacritic(cp)) {
                ++latinDiacritic;
            }
            else if ((cp >= 'A' && cp <= 'Z') || (cp >= 'a' && cp <= 'z')) {
                ++latin;
            }
        }

        const std::string hanCode = (tradHits > simpHits) ? "zh-TW" : "zh-CN";
        const int nonLatinTotal = hangul + kana + han + cyrillic + thai + otherNonLatin;

        // 1. Any non-Latin script present: pick a non-target foreign script when mixed so
        //    mixed-language lines (e.g. Korean+Chinese when target=Korean, or EN+KO+ZH) always translate.
        if (nonLatinTotal > 0) {
            struct ScriptCand {
                std::string code;
                int count;
            };
            std::vector<ScriptCand> cands;
            if (hangul > 0) cands.push_back({ "ko", hangul });
            if (kana > 0) cands.push_back({ "ja", kana + han }); // Japanese naturally mixes Kana + Kanji
            else if (han > 0) cands.push_back({ hanCode, han });
            if (cyrillic > 0) cands.push_back({ "ru", cyrillic });
            if (thai > 0) cands.push_back({ "th", thai });
            if (otherNonLatin > 0) cands.push_back({ "auto", otherNonLatin });

            // Prefer the strongest enabled script that does NOT match targetLang.
            std::string bestForeign;
            int bestForeignCount = -1;
            for (const auto& c : cands) {
                if (c.code != targetLang && isSourceLanguageEnabled(c.code) && c.count > bestForeignCount) {
                    bestForeign = c.code;
                    bestForeignCount = c.count;
                }
            }
            if (!bestForeign.empty()) {
                return bestForeign;
            }

            // If the non-Latin script matches targetLang (e.g. target=Korean, message="thanks for run ㅎㅎ"
            // or "gracias ㅎㅎ"), still translate the Latin portion when substantial or accented.
            if (!isLatinScriptLanguage(targetLang)) {
                if (latinDiacritic > 0 && m_srcOtherLanguages) {
                    return "auto";
                }
                if (latin >= 6 && latin > nonLatinTotal * 2) {
                    return "en";
                }
            }

            // Otherwise return the dominant non-Latin script (matches targetLang -> cleanly skipped).
            std::string dom = cands[0].code;
            int domCount = cands[0].count;
            for (size_t i = 1; i < cands.size(); ++i) {
                if (cands[i].count > domCount) {
                    dom = cands[i].code;
                    domCount = cands[i].count;
                }
            }
            return dom;
        }

        // 2. Pure Latin / accented Latin script.
        if (latin == 0 && latinDiacritic == 0) {
            return {};
        }

        if (targetLang == "en") {
            if (!m_srcOtherLanguages) {
                return "en";
            }
            if (latinDiacritic > 0) {
                return "auto";
            }
            const auto ws = analyzeLatinWords(utf8Text);
            if (ws.strongForeignHits > 0) {
                return "auto";
            }
            if (ws.wordCount >= 3 && ws.englishHits == 0) {
                return "auto";
            }
            return "en";
        }

        if (isLatinScriptLanguage(targetLang)) {
            const auto ws = analyzeLatinWords(utf8Text);
            // Clearly English line when user targets ES/FR/DE/PT/VI/ID/IT/TL/PL/TR.
            if (latinDiacritic == 0 && ws.englishHits > 0 && ws.strongForeignHits == 0) {
                return "en";
            }
            // Otherwise let auto-detect handle non-target Latin languages (the model returns
            // same-language messages unchanged and caches them at 0ms).
            return m_srcOtherLanguages ? std::string("auto") : std::string("en");
        }

        // Target is non-Latin (KO / JA / ZH / RU / TH): any Latin message is foreign.
        if (m_srcOtherLanguages && (latinDiacritic > 0 || analyzeLatinWords(utf8Text).strongForeignHits > 0)) {
            return "auto";
        }
        return "en";
    }

    bool ChatTranslator::isSourceLanguageEnabled(const std::string& langCode) const {
        if (langCode == "ko") return m_srcKorean;
        if (langCode == "ja") return m_srcJapanese;
        if (langCode == "zh-CN") return m_srcChineseSimp;
        if (langCode == "zh-TW") return m_srcChineseTrad;
        if (langCode == "en") return m_srcEnglish;
        return m_srcOtherLanguages;
    }

    bool ChatTranslator::shouldSkipText(const std::string& utf8Text) const {
        auto trimmed = trimAscii(utf8Text);
        if (trimmed.empty()) return true;
        char first = trimmed[0];
        if (first == '/' || first == '.' || first == '>') return true;
        const std::string pfx = UserCommands::getPrefix();
        if (!pfx.empty() && trimmed.size() > pfx.size() && trimmed.compare(0, pfx.size(), pfx) == 0 &&
            std::isalpha(static_cast<unsigned char>(trimmed[pfx.size()])))
        {
            return true;
        }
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
        std::lock_guard<std::mutex> saveLock(m_cacheSaveMutex);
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

        bool isOwnSender = false;
        bool hasSenderIdentity = false;
        if (g_kanan && g_kanan->characterId != 0 && senderId != 0) {
            hasSenderIdentity = true;
            if (senderId == static_cast<uint64_t>(g_kanan->characterId)) {
                isOwnSender = true;
            }
        }
        if (!isOwnSender && !senderName.empty()) {
            std::lock_guard<std::mutex> lock(m_localNameMutex);
            if (!m_localCharName.empty()) {
                hasSenderIdentity = true;
                if (_stricmp(senderName.c_str(), m_localCharName.c_str()) == 0) {
                    isOwnSender = true;
                }
            }
        }

        if (m_skipOwnMessages && isOwnSender) {
            return;
        }

        const std::string originalText = pkt.GetElement(textIndex)->str;
        // Never double-call the translator on the server echo of a message we just translated on send.
        if (consumeRecentOutgoingEcho(originalText, isOwnSender, hasSenderIdentity)) {
            return;
        }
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
        bool isOwnSender = false;
        bool hasSenderIdentity = false;

        if (op == 50026) { // 0xc36a: Friend Chat Window (elem[0]=U64 sessionId, elem[1]=U32 senderId, elem[2]=String text)
            if (!m_translateFriend || elemCount < 3) {
                return orig(clientSelf, buf, size);
            }
            const auto* eSenderId = pkt.GetElement(1);
            const auto* eMsg = pkt.GetElement(2);
            if (!eSenderId || !eMsg || eSenderId->type != T_INT || eMsg->type != T_STRING || !eMsg->str) {
                return orig(clientSelf, buf, size);
            }
            if (clientSelf != nullptr) {
                // 700.2 x64: CMessengerClientImpl+0x50 holds a pointer to the self-user object
                // whose first dword is the local user id (x86 was +0x28). Evidence: the 700.2
                // friend-chat handler FUN_18014494a (case 0xc36a / 50026) compares the packet's
                // sender id against `mov rax,[r12+0x50]; cmp r15d,[rax]`, and the login handler
                // FUN_1801431e8 constructs that object via FUN_18013c65c(obj, userId, ...) which
                // stores the u32 id at offset 0.
                const auto* selfUserPtr = *reinterpret_cast<const uint32_t* const*>(
                    reinterpret_cast<const uint8_t*>(clientSelf) + 0x50);
                if (selfUserPtr != nullptr) {
                    hasSenderIdentity = true;
                    isOwnSender = (*selfUserPtr == eSenderId->int32);
                }
            }
            if (m_skipOwnMessages && isOwnSender) {
                return orig(clientSelf, buf, size);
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
            if (!senderName.empty()) {
                std::lock_guard<std::mutex> lock(m_localNameMutex);
                if (!m_localCharName.empty()) {
                    hasSenderIdentity = true;
                    isOwnSender = (_stricmp(senderName.c_str(), m_localCharName.c_str()) == 0);
                }
            }
            if (m_skipOwnMessages && isOwnSender) {
                return orig(clientSelf, buf, size);
            }
            textIndex = 1;
        }

        const std::string originalText = pkt.GetElement(textIndex)->str;
        if (consumeRecentOutgoingEcho(originalText, isOwnSender, hasSenderIdentity)) {
            return orig(clientSelf, buf, size);
        }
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

    void ChatTranslator::enqueuePriorityJob(PendingJob&& job) {
        // Caller holds m_queueMutex. Place priority jobs (model refresh / test / outgoing)
        // ahead of incoming chat while preserving FIFO order among outgoing messages.
        auto it = m_jobs.begin();
        while (it != m_jobs.end() && (it->isModelRefresh || it->isTest || it->isOutgoing)) {
            ++it;
        }
        m_jobs.insert(it, std::move(job));
    }

    void ChatTranslator::closeHttpHandles(WorkerHttpState& http) {
        if (http.hLocalAiConnect) { WinHttpCloseHandle(http.hLocalAiConnect); http.hLocalAiConnect = nullptr; }
        http.localAiConnectHost.clear();
        http.localAiConnectPort = 0;
        if (http.hDeepLConnect) { WinHttpCloseHandle(http.hDeepLConnect); http.hDeepLConnect = nullptr; }
        if (http.hMyMemoryConnect) { WinHttpCloseHandle(http.hMyMemoryConnect); http.hMyMemoryConnect = nullptr; }
        if (http.hClients5Connect) { WinHttpCloseHandle(http.hClients5Connect); http.hClients5Connect = nullptr; }
        if (http.hGoogleConnect) { WinHttpCloseHandle(http.hGoogleConnect); http.hGoogleConnect = nullptr; }
        if (http.hSession) { WinHttpCloseHandle(http.hSession); http.hSession = nullptr; }
    }

    bool ChatTranslator::ensureHttpSession(WorkerHttpState& http) {
        if (!http.hSession) {
            http.hSession = WinHttpOpen(
                L"Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36",
                WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY, WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
            if (!http.hSession) {
                http.hSession = WinHttpOpen(
                    L"Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36",
                    WINHTTP_ACCESS_TYPE_DEFAULT_PROXY, WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
            }
            if (!http.hSession) return false;
            WinHttpSetTimeouts(http.hSession,
                kHttpResolveTimeoutMs, kHttpConnectTimeoutMs,
                kHttpSendTimeoutMs, kHttpReceiveTimeoutMs);
        }
        return true;
    }

    void ChatTranslator::paceGoogleRequest() {
        std::chrono::steady_clock::time_point targetTime;
        {
            std::lock_guard<std::mutex> lock(m_healthMutex);
            auto now = std::chrono::steady_clock::now();
            auto minGap = std::chrono::milliseconds(kGoogleMinSpacingMs);
            if (m_nextGoogleReqTime.time_since_epoch().count() == 0 || now >= m_nextGoogleReqTime) {
                targetTime = now;
                m_nextGoogleReqTime = now + minGap;
            }
            else {
                targetTime = m_nextGoogleReqTime;
                m_nextGoogleReqTime = targetTime + minGap;
            }
        }
        auto now = std::chrono::steady_clock::now();
        if (targetTime > now) {
            std::unique_lock<std::mutex> lock(m_queueMutex);
            m_queueCv.wait_until(lock, targetTime, [this]() { return m_stopping.load(); });
        }
    }

    ChatTranslator::TranslationResult ChatTranslator::translateGoogleGtx(
        WorkerHttpState& http, const std::string& utf8Text, const std::string& srcLang, const std::string& targetLang)
    {
        TranslationResult res{};
        {
            std::lock_guard<std::mutex> lock(m_healthMutex);
            if (m_googleHealth.isCoolingDown(std::chrono::steady_clock::now())) {
                res.rateLimited = true;
                res.errorMsg = "Google gtx circuit breaker cooling down";
                return res;
            }
        }
        if (!ensureHttpSession(http)) {
            res.errorMsg = "WinHTTP init failed";
            return res;
        }
        paceGoogleRequest();
        if (m_stopping.load()) return res;

        if (!http.hGoogleConnect) {
            http.hGoogleConnect = WinHttpConnect(http.hSession, L"translate.googleapis.com", INTERNET_DEFAULT_HTTPS_PORT, 0);
            if (!http.hGoogleConnect) {
                std::lock_guard<std::mutex> lock(m_healthMutex);
                m_googleHealth.recordError(std::chrono::steady_clock::now());
                res.errorMsg = "Google connect failed";
                return res;
            }
        }

        std::string pathUtf8 = "/translate_a/single?client=gtx&sl=" + urlEncodeUtf8(srcLang) +
            "&tl=" + urlEncodeUtf8(targetLang) + "&dt=t&q=" + urlEncodeUtf8(utf8Text);
        std::wstring pathWide = widen(pathUtf8);

        HINTERNET hRequest = WinHttpOpenRequest(http.hGoogleConnect, L"GET", pathWide.c_str(),
            nullptr, WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, WINHTTP_FLAG_SECURE);
        if (!hRequest) {
            WinHttpCloseHandle(http.hGoogleConnect);
            http.hGoogleConnect = nullptr;
            std::lock_guard<std::mutex> lock(m_healthMutex);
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
            int mins = 0;
            {
                std::lock_guard<std::mutex> lock(m_healthMutex);
                mins = m_googleHealth.recordRateLimit(std::chrono::steady_clock::now());
            }
            res.rateLimited = true;
            res.errorMsg = "Google rate-limited (HTTP " + std::to_string(statusCode) + "), backing off " + std::to_string(mins) + "m";
            return res;
        }
        if (!ok || statusCode != 200 || body.empty()) {
            if (!ok) { WinHttpCloseHandle(http.hGoogleConnect); http.hGoogleConnect = nullptr; }
            std::lock_guard<std::mutex> lock(m_healthMutex);
            m_googleHealth.recordError(std::chrono::steady_clock::now());
            res.errorMsg = "Google HTTP " + std::to_string(statusCode);
            return res;
        }

        try {
            json root = json::parse(body);
            if (!root.is_array() || root.empty() || !root[0].is_array()) {
                std::lock_guard<std::mutex> lock(m_healthMutex);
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
                {
                    std::lock_guard<std::mutex> lock(m_healthMutex);
                    m_googleHealth.recordSuccess();
                }
                res.ok = true;
                res.translatedText = combined;
                res.providerUsed = "Google";
            }
        }
        catch (...) {
            std::lock_guard<std::mutex> lock(m_healthMutex);
            m_googleHealth.recordError(std::chrono::steady_clock::now());
            res.errorMsg = "Failed parsing Google JSON";
        }
        return res;
    }

    ChatTranslator::TranslationResult ChatTranslator::translateGoogleClients5(
        WorkerHttpState& http, const std::string& utf8Text, const std::string& srcLang, const std::string& targetLang)
    {
        TranslationResult res{};
        {
            std::lock_guard<std::mutex> lock(m_healthMutex);
            if (m_clients5Health.isCoolingDown(std::chrono::steady_clock::now())) {
                res.rateLimited = true;
                res.errorMsg = "Google backup circuit breaker cooling down";
                return res;
            }
        }
        if (!ensureHttpSession(http)) return res;
        paceGoogleRequest();
        if (m_stopping.load()) return res;

        if (!http.hClients5Connect) {
            http.hClients5Connect = WinHttpConnect(http.hSession, L"clients5.google.com", INTERNET_DEFAULT_HTTPS_PORT, 0);
            if (!http.hClients5Connect) {
                std::lock_guard<std::mutex> lock(m_healthMutex);
                m_clients5Health.recordError(std::chrono::steady_clock::now());
                return res;
            }
        }

        std::string pathUtf8 = "/translate_a/t?client=dict-chrome-ex&sl=" + urlEncodeUtf8(srcLang) +
            "&tl=" + urlEncodeUtf8(targetLang) + "&q=" + urlEncodeUtf8(utf8Text);
        std::wstring pathWide = widen(pathUtf8);

        HINTERNET hRequest = WinHttpOpenRequest(http.hClients5Connect, L"GET", pathWide.c_str(),
            nullptr, WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, WINHTTP_FLAG_SECURE);
        if (!hRequest) {
            WinHttpCloseHandle(http.hClients5Connect);
            http.hClients5Connect = nullptr;
            std::lock_guard<std::mutex> lock(m_healthMutex);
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
            int mins = 0;
            {
                std::lock_guard<std::mutex> lock(m_healthMutex);
                mins = m_clients5Health.recordRateLimit(std::chrono::steady_clock::now());
            }
            res.rateLimited = true;
            res.errorMsg = "Google backup rate-limited (HTTP " + std::to_string(statusCode) + "), backing off " + std::to_string(mins) + "m";
            return res;
        }
        if (!ok || statusCode != 200 || body.empty()) {
            if (!ok) { WinHttpCloseHandle(http.hClients5Connect); http.hClients5Connect = nullptr; }
            std::lock_guard<std::mutex> lock(m_healthMutex);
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
                    {
                        std::lock_guard<std::mutex> lock(m_healthMutex);
                        m_clients5Health.recordSuccess();
                    }
                    res.ok = true;
                    res.providerUsed = "Google";
                }
            }
        }
        catch (...) {
            std::lock_guard<std::mutex> lock(m_healthMutex);
            m_clients5Health.recordError(std::chrono::steady_clock::now());
        }
        return res;
    }

    ChatTranslator::TranslationResult ChatTranslator::translateMyMemory(
        WorkerHttpState& http, const std::string& utf8Text, const std::string& srcLang, const std::string& targetLang)
    {
        TranslationResult res{};
        {
            std::lock_guard<std::mutex> lock(m_healthMutex);
            if (m_myMemoryHealth.isCoolingDown(std::chrono::steady_clock::now())) {
                res.rateLimited = true;
                res.errorMsg = "MyMemory cooling down";
                return res;
            }
        }
        if (!ensureHttpSession(http)) return res;

        if (!http.hMyMemoryConnect) {
            http.hMyMemoryConnect = WinHttpConnect(http.hSession, L"api.mymemory.translated.net", INTERNET_DEFAULT_HTTPS_PORT, 0);
            if (!http.hMyMemoryConnect) {
                std::lock_guard<std::mutex> lock(m_healthMutex);
                m_myMemoryHealth.recordError(std::chrono::steady_clock::now());
                return res;
            }
        }

        std::string effectiveSrc = (srcLang.empty() || srcLang == "auto")
            ? ((targetLang == "en") ? std::string("ko") : std::string("en"))
            : srcLang;
        std::string pathUtf8 = "/get?q=" + urlEncodeUtf8(utf8Text) +
            "&langpair=" + urlEncodeUtf8(effectiveSrc) + "|" + urlEncodeUtf8(targetLang);
        std::wstring pathWide = widen(pathUtf8);

        HINTERNET hRequest = WinHttpOpenRequest(http.hMyMemoryConnect, L"GET", pathWide.c_str(),
            nullptr, WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, WINHTTP_FLAG_SECURE);
        if (!hRequest) {
            WinHttpCloseHandle(http.hMyMemoryConnect);
            http.hMyMemoryConnect = nullptr;
            std::lock_guard<std::mutex> lock(m_healthMutex);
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
            int mins = 0;
            {
                std::lock_guard<std::mutex> lock(m_healthMutex);
                mins = m_myMemoryHealth.recordRateLimit(std::chrono::steady_clock::now());
            }
            res.rateLimited = true;
            res.errorMsg = "MyMemory rate-limited, backing off " + std::to_string(mins) + "m";
            return res;
        }
        if (!ok || statusCode != 200 || body.empty()) {
            if (!ok) { WinHttpCloseHandle(http.hMyMemoryConnect); http.hMyMemoryConnect = nullptr; }
            std::lock_guard<std::mutex> lock(m_healthMutex);
            m_myMemoryHealth.recordError(std::chrono::steady_clock::now());
            res.errorMsg = "MyMemory HTTP " + std::to_string(statusCode);
            return res;
        }

        try {
            json root = json::parse(body);
            if (!root.is_object()) return res;
            if (root.count("quotaFinished") != 0 && root["quotaFinished"].is_boolean() &&
                root["quotaFinished"].get<bool>()) {
                {
                    std::lock_guard<std::mutex> lock(m_healthMutex);
                    m_myMemoryHealth.cooldownUntil = std::chrono::steady_clock::now() + std::chrono::minutes(60);
                }
                res.rateLimited = true;
                res.errorMsg = "MyMemory daily quota finished";
                return res;
            }
            if (root.count("responseData") != 0 && root["responseData"].is_object() &&
                root["responseData"].count("translatedText") != 0 &&
                root["responseData"]["translatedText"].is_string()) {
                std::string tr = root["responseData"]["translatedText"].get<std::string>();
                if (!tr.empty() && toUpperAscii(tr).find("MYMEMORY WARNING") == std::string::npos) {
                    {
                        std::lock_guard<std::mutex> lock(m_healthMutex);
                        m_myMemoryHealth.recordSuccess();
                    }
                    res.ok = true;
                    res.translatedText = tr;
                    res.providerUsed = "MyMemory";
                }
            }
        }
        catch (...) {
            std::lock_guard<std::mutex> lock(m_healthMutex);
            m_myMemoryHealth.recordError(std::chrono::steady_clock::now());
        }
        return res;
    }

    ChatTranslator::TranslationResult ChatTranslator::translateDeepL(
        WorkerHttpState& http, const std::string& utf8Text, const std::string& srcLang, const std::string& targetLang,
        const std::string& apiKey)
    {
        TranslationResult res{};
        std::string key = trimAscii(apiKey);
        if (key.empty()) {
            res.errorMsg = "Enter a DeepL API key in Chat Translator settings";
            return res;
        }

        const auto* dstOpt = findLanguageOption(targetLang);
        if (dstOpt != nullptr && (dstOpt->deeplCode == nullptr || dstOpt->deeplCode[0] == '\0')) {
            res.errorMsg = "DeepL does not support target language " + targetLang;
            return res;
        }

        if (!ensureHttpSession(http)) return res;

        const bool isFree = key.size() >= 3 && key.compare(key.size() - 3, 3, ":fx") == 0;
        const wchar_t* host = isFree ? L"api-free.deepl.com" : L"api.deepl.com";

        // Reuse persistent HTTPS connection for DeepL to avoid per-message TLS handshake latency
        if (!http.hDeepLConnect || http.deepLIsFree != isFree) {
            if (http.hDeepLConnect) {
                WinHttpCloseHandle(http.hDeepLConnect);
                http.hDeepLConnect = nullptr;
            }
            http.hDeepLConnect = WinHttpConnect(http.hSession, host, INTERNET_DEFAULT_HTTPS_PORT, 0);
            if (!http.hDeepLConnect) {
                res.errorMsg = "DeepL connect failed";
                return res;
            }
            http.deepLIsFree = isFree;
        }

        HINTERNET hRequest = WinHttpOpenRequest(http.hDeepLConnect, L"POST", L"/v2/translate",
            nullptr, WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, WINHTTP_FLAG_SECURE);
        if (!hRequest) {
            WinHttpCloseHandle(http.hDeepLConnect);
            http.hDeepLConnect = nullptr;
            return res;
        }

        std::string targetCode = dstOpt ? dstOpt->deeplCode : "EN-US";
        std::string srcCode;
        if (srcLang == "ko") srcCode = "KO";
        else if (srcLang == "ja") srcCode = "JA";
        else if (srcLang == "zh-CN" || srcLang == "zh-TW") srcCode = "ZH";
        else if (srcLang == "en") srcCode = "EN";
        else if (srcLang == "es") srcCode = "ES";
        else if (srcLang == "fr") srcCode = "FR";
        else if (srcLang == "de") srcCode = "DE";
        else if (srcLang == "pt") srcCode = "PT";
        else if (srcLang == "ru") srcCode = "RU";
        else if (srcLang == "id") srcCode = "ID";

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

        if (!ok) {
            if (http.hDeepLConnect) {
                WinHttpCloseHandle(http.hDeepLConnect);
                http.hDeepLConnect = nullptr;
            }
            res.errorMsg = "DeepL HTTP " + std::to_string(statusCode);
            return res;
        }
        if (statusCode != 200) {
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
        WorkerHttpState& http, const std::string& utf8Text, const std::string& srcLang, const std::string& targetLang,
        const std::string& url, const std::string& model, const std::string& apiKey)
    {
        TranslationResult res{};
        ParsedUrl parsed{};
        if (!parseHttpUrl(url, parsed)) {
            res.errorMsg = "Invalid Local AI URL";
            return res;
        }
        if (!ensureHttpSession(http)) return res;

        if (!http.hLocalAiConnect || http.localAiConnectHost != parsed.host || http.localAiConnectPort != parsed.port) {
            if (http.hLocalAiConnect) {
                WinHttpCloseHandle(http.hLocalAiConnect);
                http.hLocalAiConnect = nullptr;
            }
            http.hLocalAiConnect = WinHttpConnect(http.hSession, parsed.host.c_str(), parsed.port, 0);
            if (!http.hLocalAiConnect) {
                http.localAiConnectHost.clear();
                http.localAiConnectPort = 0;
                res.errorMsg = "Cannot connect to Local AI server";
                return res;
            }
            http.localAiConnectHost = parsed.host;
            http.localAiConnectPort = parsed.port;
        }
        DWORD flags = parsed.isHttps ? WINHTTP_FLAG_SECURE : 0;
        HINTERNET hRequest = WinHttpOpenRequest(http.hLocalAiConnect, L"POST", parsed.path.c_str(),
            nullptr, WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, flags);
        if (!hRequest) {
            WinHttpCloseHandle(http.hLocalAiConnect);
            http.hLocalAiConnect = nullptr;
            http.localAiConnectHost.clear();
            http.localAiConnectPort = 0;
            return res;
        }
        // Local LLM cold-loads / CPU inference can take up to ~30s; offline servers still fail connect quickly.
        WinHttpSetTimeouts(hRequest, 2000, 2500, 3000, 30000);

        const auto* dstOpt = findLanguageOption(targetLang);
        std::string dstName = dstOpt ? dstOpt->englishName : targetLang;

        // Compact, unified, language-agnostic system prompt (shorter prompt = faster prefill,
        // identical prefix across incoming languages so Ollama/llama.cpp reuses its KV cache).
        (void)srcLang;
        const std::string sysPrompt =
            "Translate game chat into " + dstName +
            " (handles mixed languages/missing accents; unchanged if already " + dstName +
            "). Neutral tone, match original punctuation, keep gaming slang. Output ONLY the translation.";

        // Scale max_tokens to message length (min 64, max 1024) so short chat lines can't ramble
        // while still supporting full 1,000-character MabiPro messages.
        const size_t dynamicMaxTokens = (std::max)(static_cast<size_t>(64),
            (std::min)(static_cast<size_t>(1024), utf8Text.size() * 2 + 48));

        std::string trimmedModel = trimAscii(model);
        json payload = {
            {"model", trimmedModel},
            {"temperature", 0.0},
            {"max_tokens", dynamicMaxTokens},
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
            if (http.hLocalAiConnect) {
                WinHttpCloseHandle(http.hLocalAiConnect);
                http.hLocalAiConnect = nullptr;
                http.localAiConnectHost.clear();
                http.localAiConnectPort = 0;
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
        WorkerHttpState& http, const std::string& utf8Text, const std::string& srcLang, const std::string& targetLang,
        const std::string& url, const std::string& apiKey)
    {
        TranslationResult res{};
        ParsedUrl parsed{};
        if (!parseHttpUrl(url, parsed)) {
            res.errorMsg = "Invalid LibreTranslate URL";
            return res;
        }
        if (!ensureHttpSession(http)) return res;

        HINTERNET hConnect = WinHttpConnect(http.hSession, parsed.host.c_str(), parsed.port, 0);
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

    void ChatTranslator::fetchLocalAiModels(WorkerHttpState& http, const std::string& url, const std::string& apiKey) {
        std::vector<LocalAiModelInfo> found;
        std::string statusMsg;

        ParsedUrl parsed{};
        if (!parseHttpUrl(url, parsed)) {
            statusMsg = "Invalid Endpoint URL";
        }
        else if (!ensureHttpSession(http)) {
            statusMsg = "WinHTTP init failed";
        }
        else {
            HINTERNET hConnect = WinHttpConnect(http.hSession, parsed.host.c_str(), parsed.port, 0);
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

    void ChatTranslator::requestLocalAiWarmup(bool force, const std::string& unloadPrevModel) {
        if (m_stopping.load()) {
            return;
        }
        std::string url = trimAscii(m_localAiUrlBuf);
        std::string model = trimAscii(m_localAiModelBuf);
        std::string apiKey = trimAscii(m_localAiKeyBuf);
        if (url.empty() || model.empty()) {
            return;
        }
        ParsedUrl parsed{};
        if (!parseHttpUrl(url, parsed)) {
            return;
        }
        const bool isLocalHost =
            (parsed.host == L"127.0.0.1" || _wcsicmp(parsed.host.c_str(), L"localhost") == 0);
        if (!isLocalHost) {
            return;
        }

        const std::string key = url + "\n" + model;
        std::lock_guard<std::mutex> lock(m_warmupMutex);
        if (m_stopping.load() || m_warmupInProgress.load()) {
            return;
        }
        if (!force && key == m_lastWarmedKey) {
            return;
        }
        if (m_warmupThread.joinable()) {
            m_warmupThread.join();
        }
        m_lastWarmedKey = key;
        m_warmupInProgress.store(true);
        m_warmupThread = std::thread(&ChatTranslator::runLocalAiWarmup, this,
            std::move(url), std::move(model), std::move(apiKey), unloadPrevModel);
    }

    void ChatTranslator::runLocalAiWarmup(std::string url, std::string model, std::string apiKey, std::string unloadPrevModel) {
        struct ScopeReset {
            std::atomic<bool>& flag;
            ~ScopeReset() { flag.store(false); }
        } resetGuard{ m_warmupInProgress };

        ParsedUrl parsed{};
        if (!parseHttpUrl(url, parsed)) {
            return;
        }

        HINTERNET hSession = WinHttpOpen(L"KananChatTranslatorWarmup/1.0",
            WINHTTP_ACCESS_TYPE_DEFAULT_PROXY, WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
        if (!hSession) {
            return;
        }
        HINTERNET hConnect = WinHttpConnect(hSession, parsed.host.c_str(), parsed.port, 0);
        if (!hConnect) {
            WinHttpCloseHandle(hSession);
            return;
        }

        const DWORD flags = parsed.isHttps ? WINHTTP_FLAG_SECURE : 0;
        std::wstring authHeader;
        if (!apiKey.empty()) {
            authHeader = L"Authorization: Bearer " + widen(apiKey) + L"\r\n";
        }

        auto openReq = [&](const wchar_t* verb, const wchar_t* path) -> HINTERNET {
            std::lock_guard<std::mutex> lock(m_warmupMutex);
            if (m_stopping.load()) {
                return nullptr;
            }
            HINTERNET hReq = WinHttpOpenRequest(hConnect, verb, path,
                nullptr, WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, flags);
            m_warmupRequest = hReq;
            return hReq;
        };
        auto closeReq = [&]() {
            HINTERNET hReq = nullptr;
            {
                std::lock_guard<std::mutex> lock(m_warmupMutex);
                hReq = m_warmupRequest;
                m_warmupRequest = nullptr;
            }
            if (hReq) {
                WinHttpCloseHandle(hReq);
            }
        };

        auto setModelLoadedState = [&](const std::string& targetName, bool loaded) {
            std::lock_guard<std::mutex> lock(m_modelsMutex);
            for (auto& mi : m_localAiModels) {
                if (mi.name == targetName) {
                    mi.loaded = loaded;
                }
            }
        };

        // 1. Check Ollama /api/ps first: confirms this is Ollama, sees what is currently in VRAM,
        //    and skips preload if the newly selected model is already loaded.
        bool isOllama = false;
        bool alreadyLoaded = false;
        std::string prevLoadedExactName;
        if (HINTERNET hPs = openReq(L"GET", L"/api/ps")) {
            WinHttpSetTimeouts(hPs, 1000, 1200, 1200, 2000);
            LPCWSTR hdrPtr = authHeader.empty() ? WINHTTP_NO_ADDITIONAL_HEADERS : authHeader.c_str();
            DWORD hdrLen = authHeader.empty() ? 0 : static_cast<DWORD>(authHeader.size());
            DWORD status = 0;
            std::string body;
            bool ok = WinHttpSendRequest(hPs, hdrPtr, hdrLen, WINHTTP_NO_REQUEST_DATA, 0, 0, 0) &&
                WinHttpReceiveResponse(hPs, nullptr) &&
                readHttpResponse(hPs, status, body);
            closeReq();
            if (ok && status == 200 && !body.empty()) {
                try {
                    json psRoot = json::parse(body);
                    if (psRoot.is_object() && psRoot.count("models") != 0 && psRoot["models"].is_array()) {
                        isOllama = true;
                        const std::string modelWithLatest =
                            (model.find(':') == std::string::npos) ? (model + ":latest") : model;
                        const std::string prevWithLatest =
                            (!unloadPrevModel.empty() && unloadPrevModel.find(':') == std::string::npos)
                            ? (unloadPrevModel + ":latest") : unloadPrevModel;
                        for (const auto& m : psRoot["models"]) {
                            if (m.is_object() && m.count("name") != 0 && m["name"].is_string()) {
                                const std::string n = m["name"].get<std::string>();
                                if (n == model || n == modelWithLatest) {
                                    alreadyLoaded = true;
                                    setModelLoadedState(n, true);
                                }
                                else if (!unloadPrevModel.empty() && unloadPrevModel != model &&
                                    (n == unloadPrevModel || n == prevWithLatest))
                                {
                                    prevLoadedExactName = n;
                                }
                            }
                        }
                    }
                }
                catch (...) {}
            }
        }

        // 1b. If the user switched models in Kanan and the previous model is still in VRAM,
        //     unload it first (keep_alive: 0) so multiple models never stack in VRAM.
        if (isOllama && !prevLoadedExactName.empty() && !m_stopping.load()) {
            if (HINTERNET hUnload = openReq(L"POST", L"/api/generate")) {
                WinHttpSetTimeouts(hUnload, 1000, 1500, 2000, 5000);
                std::string reqBody = json({ {"model", prevLoadedExactName}, {"keep_alive", 0} }).dump();
                std::wstring headers = L"Content-Type: application/json\r\n" + authHeader;
                DWORD status = 0;
                std::string respBody;
                bool ok = WinHttpSendRequest(hUnload, headers.c_str(), static_cast<DWORD>(headers.size()),
                        const_cast<char*>(reqBody.data()), static_cast<DWORD>(reqBody.size()),
                        static_cast<DWORD>(reqBody.size()), 0) &&
                    WinHttpReceiveResponse(hUnload, nullptr) &&
                    readHttpResponse(hUnload, status, respBody);
                closeReq();
                if (ok && status == 200) {
                    setModelLoadedState(prevLoadedExactName, false);
                    setModelLoadedState(unloadPrevModel, false);
                }
            }
        }

        // 2. If Ollama is running and the configured model isn't loaded yet, preload it via /api/generate
        //    with an empty prompt (0 tokens generated, preserves user's OLLAMA_KEEP_ALIVE).
        if (isOllama && !alreadyLoaded && !m_stopping.load()) {
            {
                std::lock_guard<std::mutex> lock(m_statusMutex);
                m_lastStatus = "LocalAI: Preloading " + model + "...";
            }
            if (HINTERNET hGen = openReq(L"POST", L"/api/generate")) {
                WinHttpSetTimeouts(hGen, 2000, 3000, 3000, 90000);
                std::string reqBody = json({ {"model", model} }).dump();
                std::wstring headers = L"Content-Type: application/json\r\n" + authHeader;
                DWORD status = 0;
                std::string respBody;
                auto t0 = std::chrono::steady_clock::now();
                bool ok = WinHttpSendRequest(hGen, headers.c_str(), static_cast<DWORD>(headers.size()),
                        const_cast<char*>(reqBody.data()), static_cast<DWORD>(reqBody.size()),
                        static_cast<DWORD>(reqBody.size()), 0) &&
                    WinHttpReceiveResponse(hGen, nullptr) &&
                    readHttpResponse(hGen, status, respBody);
                closeReq();

                if (ok && status == 200 && !m_stopping.load()) {
                    auto elapsedMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                        std::chrono::steady_clock::now() - t0).count();
                    setModelLoadedState(model, true);
                    std::lock_guard<std::mutex> lock(m_statusMutex);
                    m_lastStatus = "LocalAI: " + model + " ready (" + std::to_string(elapsedMs) + "ms)";
                }
            }
        }

        WinHttpCloseHandle(hConnect);
        WinHttpCloseHandle(hSession);
    }

    ChatTranslator::TranslationResult ChatTranslator::translateJob(WorkerHttpState& http, const PendingJob& job) {
        switch (job.provider) {
        case Provider::Google: {
            auto r = translateGoogleGtx(http, job.originalText, job.sourceLang, job.targetLang);
            return r.ok ? r : translateGoogleClients5(http, job.originalText, job.sourceLang, job.targetLang);
        }
        case Provider::MyMemory:
            return translateMyMemory(http, job.originalText, job.sourceLang, job.targetLang);
        case Provider::DeepL:
            return translateDeepL(http, job.originalText, job.sourceLang, job.targetLang, job.deeplKey);
        case Provider::LocalAI:
            return translateLocalAI(http, job.originalText, job.sourceLang, job.targetLang,
                job.localAiUrl, job.localAiModel, job.localAiKey);
        case Provider::LibreTranslate:
            return translateLibreTranslate(http, job.originalText, job.sourceLang, job.targetLang,
                job.libreUrl, job.libreKey);
        case Provider::Auto:
        default: {
            auto r = translateGoogleGtx(http, job.originalText, job.sourceLang, job.targetLang);
            if (r.ok) return r;
            auto r2 = translateGoogleClients5(http, job.originalText, job.sourceLang, job.targetLang);
            if (r2.ok) return r2;
            auto r3 = translateMyMemory(http, job.originalText, job.sourceLang, job.targetLang);
            if (r3.ok) return r3;
            return !r.errorMsg.empty() ? r : r3;
        }
        }
    }

    void ChatTranslator::workerLoop() {
        WorkerHttpState http{};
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
                        if (!rem.isTest && !rem.isModelRefresh && !rem.isOutgoing) {
                            enqueueOriginalReplay(rem.rawPacket, rem.isMessenger, rem.messengerClient);
                        }
                    }
                    break;
                }

                job = std::move(m_jobs.front());
                m_jobs.pop_front();
            }

            if (job.isModelRefresh) {
                fetchLocalAiModels(http, job.localAiUrl, job.localAiKey);
                continue;
            }

            const std::string cacheKey = job.sourceLang + ">" + job.targetLang + "\n" + job.originalText;
            CacheEntry cached{};
            TranslationResult res{};
            bool cachedUnchanged = false;

            auto t0 = std::chrono::steady_clock::now();
            if (!job.isTest && lookupCache(cacheKey, cached)) {
                res.ok = true;
                res.translatedText = cached.translatedText.empty()
                    ? std::string{}
                    : foldForMabiChatFont(cached.translatedText, job.targetLang);
                res.providerUsed = "Cache";
                cachedUnchanged = cached.unchanged;
            }
            else {
                res = translateJob(http, job);
                if (res.ok && !res.translatedText.empty()) {
                    res.translatedText = foldForMabiChatFont(res.translatedText, job.targetLang);
                }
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

            if (job.isOutgoing) {
                OutgoingReplay replay{};
                replay.isMessenger = job.isMessenger;
                replay.clientSelf = job.outgoingClient;
                replay.op = job.op;
                replay.receiverId = job.outgoingReceiverId;
                replay.normalFlag = job.outgoingNormalFlag;
                replay.sessionId = job.outgoingSessionId;
                replay.whisperTarget = job.outgoingWhisperTarget;
                replay.originalUtf8 = job.originalText;
                replay.targetLang = job.targetLang;
                replay.echo = job.outgoingEcho;

                if (res.ok && !cachedUnchanged && !res.translatedText.empty()) {
                    replay.finalUtf8 = job.outgoingLeadingPrefix + res.translatedText;
                    replay.wasTranslated = true;
                    recordRecentOutgoingTranslation(replay.finalUtf8, res.translatedText);
                    m_outgoingTranslatedCount.fetch_add(1);
                    std::lock_guard<std::mutex> lock(m_statusMutex);
                    m_lastStatus = res.providerUsed + " (OUT -> " + std::string(tagForLangCode(job.targetLang)) +
                        ", " + std::to_string(elapsedMs) + "ms)";
                }
                else {
                    replay.finalUtf8 = job.outgoingLeadingPrefix + job.originalText;
                    replay.wasTranslated = false;
                    if (!res.ok) {
                        m_errorCount.fetch_add(1);
                        replay.errorMsg = res.errorMsg.empty() ? "Translation error" : res.errorMsg;
                        std::lock_guard<std::mutex> lock(m_statusMutex);
                        m_lastStatus = res.errorMsg.empty() ? "Outgoing error (sent original)" : res.errorMsg;
                    }
                }

                {
                    std::lock_guard<std::mutex> lock(m_outgoingReplayMutex);
                    m_outgoingReplayQueue.push_back(std::move(replay));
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
        closeHttpHandles(http);
    }
}

#include "MusicBuffTracker.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include <Windows.h>

#include "GroundDrawing.hpp"
#include "Kanan.hpp"
#include "Log.hpp"
#include "MabiPacket.h"

using namespace std;

namespace kanan {
    namespace {
        struct EslString {
            void* data;
        };

        using StringFromTextFn = EslString*(__thiscall*)(EslString* self, const wchar_t* text);
        using StringFreeFn = void(__thiscall*)(EslString* self);
        using StringContentFn = const wchar_t*(__thiscall*)(const void* self);
        using DecompressStrFn = EslString*(__cdecl*)(EslString* out, const EslString* in);
        using GetPsgLenIdFn = uint32_t(__cdecl*)(uint32_t scoreId);
        // x64: the CStringT by-value parameter is passed as a pointer to the caller's copy (the callee
        // copies and destroys it). Passing the 8-byte EslString by value would put its data pointer in
        // rcx instead of its address.
        using GetPsgLenStrFn = uint32_t(__cdecl*)(EslString* decompressed);
        using GetDisplayNameFn = EslString*(__thiscall*)(const void* character, EslString* out, bool unknown1, bool unknown2);
        using GetPointerFn = void*(__thiscall*)(void* object);
        using ConditionGetFlagFn = uint64_t(__thiscall*)(void* condMgr, uint32_t wordIndex);
        using ConditionGetMetaFn = bool(__thiscall*)(void* condMgr, uint32_t condId, EslString* out);

        // 700.2 x64: ICharacter vtable byte offset of the IConditionMgr getter (slot 36 -> `mov rax,[rcx+0xE0]; ret`).
        // (The CCharacter field itself is +0xE0; old x86 was a vtable slot byte offset 0xA8/0x90.)
        constexpr uintptr_t characterConditionMgrSlot = 0x120;

        struct MusicApis {
            bool loaded{ false };
            StringFromTextFn stringFromText{ nullptr };
            StringFreeFn stringFree{ nullptr };
            StringContentFn stringContent{ nullptr };
            DecompressStrFn decompressString{ nullptr };
            GetPsgLenIdFn getPsgLenId{ nullptr };
            GetPsgLenStrFn getPsgLenStr{ nullptr };
            GetDisplayNameFn getDisplayName{ nullptr };
            ConditionGetFlagFn conditionGetFlag{ nullptr };
        };

        MusicApis g_apis{};
        MusicBuffTracker* g_musicTrackerInstance{ nullptr };

        const PacketData* safeEl(const CMabiPacket& pkt, int idx) {
            if (idx < 0 || idx >= pkt.GetElementNum()) {
                return nullptr;
            }
            return pkt.GetElement(static_cast<unsigned int>(idx));
        }

        string trimCopy(const string& s) {
            size_t b = 0;
            while (b < s.size() && (s[b] == ' ' || s[b] == '\t' || s[b] == '\r' || s[b] == '\n')) {
                ++b;
            }
            size_t e = s.size();
            while (e > b && (s[e - 1] == ' ' || s[e - 1] == '\t' || s[e - 1] == '\r' || s[e - 1] == '\n')) {
                --e;
            }
            return s.substr(b, e - b);
        }

        string lowerCopy(string s) {
            for (auto& ch : s) {
                ch = static_cast<char>(tolower(static_cast<unsigned char>(ch)));
            }
            return s;
        }

        bool equalsIgnoreCase(const string& a, const string& b) {
            if (a.size() != b.size()) {
                return false;
            }
            for (size_t i = 0; i < a.size(); ++i) {
                if (tolower(static_cast<unsigned char>(a[i])) != tolower(static_cast<unsigned char>(b[i]))) {
                    return false;
                }
            }
            return true;
        }

        bool containsIgnoreCase(const string& hay, const char* needle) {
            if (needle == nullptr || needle[0] == '\0') {
                return false;
            }
            const size_t nlen = strlen(needle);
            if (hay.size() < nlen) {
                return false;
            }
            for (size_t i = 0; i + nlen <= hay.size(); ++i) {
                bool eq = true;
                for (size_t j = 0; j < nlen; ++j) {
                    if (tolower(static_cast<unsigned char>(hay[i + j])) != tolower(static_cast<unsigned char>(needle[j]))) {
                        eq = false;
                        break;
                    }
                }
                if (eq) {
                    return true;
                }
            }
            return false;
        }

        string wideToUtf8(const wchar_t* wstr) {
            if (wstr == nullptr || wstr[0] == L'\0') {
                return {};
            }
            int needed = WideCharToMultiByte(CP_UTF8, 0, wstr, -1, nullptr, 0, nullptr, nullptr);
            if (needed <= 1) {
                return {};
            }
            string out(needed - 1, '\0');
            WideCharToMultiByte(CP_UTF8, 0, wstr, -1, out.data(), needed, nullptr, nullptr);
            return out;
        }

        wstring utf8ToWide(const string& str) {
            if (str.empty()) {
                return {};
            }
            int needed = MultiByteToWideChar(CP_UTF8, 0, str.c_str(), -1, nullptr, 0);
            if (needed <= 1) {
                return {};
            }
            wstring out(needed - 1, L'\0');
            MultiByteToWideChar(CP_UTF8, 0, str.c_str(), -1, out.data(), needed);
            return out;
        }

        // Split caption text into trimmed non-empty lines.
        vector<string> splitLines(const string& text) {
            vector<string> out;
            size_t start = 0;
            while (start <= text.size()) {
                size_t nl = text.find('\n', start);
                string piece = (nl == string::npos) ? text.substr(start) : text.substr(start, nl - start);
                string t = trimCopy(piece);
                if (!t.empty()) {
                    out.push_back(move(t));
                }
                if (nl == string::npos) {
                    break;
                }
                start = nl + 1;
            }
            return out;
        }

        // Strip trailing punctuation like '.' or '!' from a parsed numeric token (e.g. "25%." -> "25%").
        string cleanNumberToken(string tok) {
            tok = trimCopy(tok);
            while (!tok.empty() && (tok.back() == '.' || tok.back() == '!' || tok.back() == ',')) {
                tok.pop_back();
            }
            return tok;
        }

        string normalizeStatDisplayName(const string& rawStat) {
            string lo = lowerCopy(trimCopy(rawStat));
            if (lo == "max atk" || lo == "max damage")  return "Max Damage";
            if (lo == "min atk" || lo == "min damage")  return "Min Damage";
            if (lo == "str" || lo == "strength")        return "Strength";
            if (lo == "int" || lo == "intelligence")    return "Intelligence";
            if (lo == "dex" || lo == "dexterity")       return "Dexterity";
            if (lo == "wil" || lo == "will")            return "Will";
            if (lo == "luk" || lo == "luck")            return "Luck";
            if (lo == "def" || lo == "defense" || lo == "defence") return "Defense";
            if (lo == "prot" || lo == "protection")     return "Protection";
            if (lo == "max hp" || lo == "lifemax")      return "Max HP";
            if (lo == "max mp" || lo == "manamax")      return "Max MP";
            if (lo == "max stamina")                    return "Max Stamina";
            if (lo == "life" || lo == "hp")             return "HP";
            if (lo == "mana" || lo == "mp")             return "MP";
            if (lo == "sta" || lo == "stamina")         return "Stamina";
            if (lo == "critical" || lo == "crit")       return "Critical";
            return trimCopy(rawStat);
        }

        // Parse a V2 per-effect caption line from local/xml/bardsong.japan.txt into a clean
        // blue (Buff) or red (Debuff) stat line with exact server-computed values.
        bool parseV2EffectLine(const string& line, MusicBuffTracker::EffectLine& out) {
            // Pattern A: "Your <stat> increased by <val>."
            {
                const string prefix = "Your ";
                const string mid = " increased by ";
                if (line.rfind(prefix, 0) == 0) {
                    size_t pos = line.find(mid, prefix.size());
                    if (pos != string::npos) {
                        string stat = normalizeStatDisplayName(line.substr(prefix.size(), pos - prefix.size()));
                        string val = cleanNumberToken(line.substr(pos + mid.size()));
                        if (!stat.empty() && !val.empty()) {
                            out.text = stat + " +" + val;
                            out.tone = MusicBuffTracker::EffectTone::Buff;
                            return true;
                        }
                    }
                }
            }

            // Pattern B: "Your <stat> decreased by <val>."
            {
                const string prefix = "Your ";
                const string mid = " decreased by ";
                if (line.rfind(prefix, 0) == 0) {
                    size_t pos = line.find(mid, prefix.size());
                    if (pos != string::npos) {
                        string stat = normalizeStatDisplayName(line.substr(prefix.size(), pos - prefix.size()));
                        string val = cleanNumberToken(line.substr(pos + mid.size()));
                        if (!stat.empty() && !val.empty()) {
                            if (!val.empty() && val[0] == '-') {
                                val.erase(val.begin());
                            }
                            out.text = stat + " -" + val;
                            out.tone = MusicBuffTracker::EffectTone::Debuff;
                            return true;
                        }
                    }
                }
            }

            // Pattern C: "Your <stat> has been drained by <val> points." (Leucosia's Song)
            {
                const string prefix = "Your ";
                const string mid = " has been drained by ";
                if (line.rfind(prefix, 0) == 0) {
                    size_t pos = line.find(mid, prefix.size());
                    if (pos != string::npos) {
                        string stat = normalizeStatDisplayName(line.substr(prefix.size(), pos - prefix.size()));
                        string rest = line.substr(pos + mid.size());
                        size_t sp = rest.find(' ');
                        string val = cleanNumberToken(sp == string::npos ? rest : rest.substr(0, sp));
                        if (!val.empty() && val[0] == '-') {
                            val.erase(val.begin());
                        }
                        if (!stat.empty() && !val.empty()) {
                            out.text = stat + " -" + val;
                            out.tone = MusicBuffTracker::EffectTone::Debuff;
                            return true;
                        }
                    }
                }
            }

            // Pattern D: "Your <Life/Mana/Stamina> has been restored by <val> points." (Nao's Smile / Leucosia's Song)
            {
                const string prefix = "Your ";
                const string mid = " has been restored by ";
                if (line.rfind(prefix, 0) == 0) {
                    size_t pos = line.find(mid, prefix.size());
                    if (pos != string::npos) {
                        string rawStat = line.substr(prefix.size(), pos - prefix.size());
                        if (equalsIgnoreCase(rawStat, "lifeife")) {
                            rawStat = "Life"; // Typo in local/xml/bardsong.japan.txt #248
                        }
                        string stat = normalizeStatDisplayName(rawStat);
                        string rest = line.substr(pos + mid.size());
                        size_t sp = rest.find(' ');
                        string val = cleanNumberToken(sp == string::npos ? rest : rest.substr(0, sp));
                        if (!stat.empty() && !val.empty()) {
                            out.text = stat + " Regen +" + val + " / pulse";
                            out.tone = MusicBuffTracker::EffectTone::Buff;
                            return true;
                        }
                    }
                }
            }

            // Pattern E: "You are recovering <val> wound point(s) each second." (Aura of Restoration)
            {
                const string prefix = "You are recovering ";
                if (line.rfind(prefix, 0) == 0 && containsIgnoreCase(line, "wound")) {
                    string rest = line.substr(prefix.size());
                    size_t sp = rest.find(' ');
                    string val = cleanNumberToken(sp == string::npos ? rest : rest.substr(0, sp));
                    if (!val.empty()) {
                        out.text = "Wound Recovery +" + val + " / sec";
                        out.tone = MusicBuffTracker::EffectTone::Buff;
                        return true;
                    }
                }
            }

            // Pattern F: "Allies and enemies chance to critically strike increased by <val>." (Critical Moment)
            {
                const string mid = "critically strike increased by ";
                size_t pos = line.find(mid);
                if (pos != string::npos) {
                    string val = cleanNumberToken(line.substr(pos + mid.size()));
                    if (!val.empty()) {
                        out.text = "Critical +" + val + "% (Allies & Enemies)";
                        out.tone = MusicBuffTracker::EffectTone::Buff;
                        return true;
                    }
                }
            }

            // Pattern G: "<val> MP restored." (Full Moon's Blessings / Rocky Magic)
            {
                const string suf = " MP restored.";
                if (line.size() > suf.size() && line.compare(line.size() - suf.size(), suf.size(), suf) == 0) {
                    string val = cleanNumberToken(line.substr(0, line.size() - suf.size()));
                    if (!val.empty()) {
                        out.text = "MP Restore +" + val + " / pulse";
                        out.tone = MusicBuffTracker::EffectTone::Buff;
                        return true;
                    }
                }
            }

            // Pattern H: Fallback for any unrecognized non-empty effect line in custom songs.
            if (!line.empty()) {
                out.text = line;
                out.tone = (containsIgnoreCase(line, "decreas") || containsIgnoreCase(line, "drain"))
                    ? MusicBuffTracker::EffectTone::Debuff
                    : MusicBuffTracker::EffectTone::Buff;
                return true;
            }

            return false;
        }

        // Known V2 song metadata from MabiPro's data/db/bardssong.xml.
        struct V2SongMeta {
            uint32_t songId;
            const char* displayName;
            const char* badge;
            float maintainSec;
            bool isHealOnly;
        };

        bool lookupV2SongMeta(const string& songTitle, const vector<MusicBuffTracker::EffectLine>& effects,
            V2SongMeta& out)
        {
            string lo = lowerCopy(songTitle);
            if (lo == "roar of the battleground") {
                out = { 201, "Roar of the Battleground", "ATK", 10.0f, false };
                return true;
            }
            if (lo == "passions of youth") {
                out = { 202, "Passions of Youth", "STAT", 10.0f, false };
                return true;
            }
            if (lo == "full moon's blessings") {
                out = { 203, "Full Moon's Blessings", "MP", 0.0f, true };
                return true;
            }
            if (lo == "days of abundance") {
                out = { 204, "Days of Abundance", "HP", 10.0f, false };
                return true;
            }
            if (lo == "seal of time") {
                out = { 205, "Seal of Time", "DEF-", 15.0f, false };
                return true;
            }
            if (lo == "aura of restoration") {
                out = { 206, "Aura of Restoration", "WND", 10.0f, false };
                return true;
            }
            if (lo == "war cry of the defender") {
                out = { 207, "War Cry of the Defender", "DEF", 30.0f, false };
                return true;
            }
            if (lo == "nao's smile") {
                // Songs 208 (Nao's Smile) and 213 (Leucosia's Song) share friend_msg #247.
                // Leucosia's Song also drains Defense (-10 buff, maintain_time=30).
                bool hasDefDrain = false;
                for (const auto& ef : effects) {
                    if (ef.tone == MusicBuffTracker::EffectTone::Debuff && containsIgnoreCase(ef.text, "defense")) {
                        hasDefDrain = true;
                        break;
                    }
                }
                if (hasDefDrain) {
                    out = { 213, "Leucosia's Song", "LEUC", 30.0f, false };
                }
                else {
                    out = { 208, "Nao's Smile", "HEAL", 10.0f, true };
                }
                return true;
            }
            if (lo == "critical moment") {
                out = { 209, "Critical Moment", "CRIT", 20.0f, false };
                return true;
            }
            if (lo == "rocky shield") {
                out = { 210, "Rocky Shield", "DEF", 15.0f, false };
                return true;
            }
            if (lo == "rocky power") {
                out = { 211, "Rocky Power", "STAT", 15.0f, false };
                return true;
            }
            if (lo == "rocky magic") {
                out = { 212, "Rocky Magic", "HEAL", 0.0f, true };
                return true;
            }
            if (lo == "test music") {
                out = { 291, "Test Music", "RATE", 60.0f, false };
                return true;
            }
            return false;
        }

        // ---- SEH-protected main-thread Standard.dll / ESL.dll wrappers ----

        static uint32_t callPsgLenByIdSEH(uint32_t scoreId) {
            if (g_apis.getPsgLenId == nullptr) {
                return 0;
            }
            __try {
                return g_apis.getPsgLenId(scoreId);
            }
            __except (EXCEPTION_EXECUTE_HANDLER) {
                return 0;
            }
        }

        static uint32_t callPsgLenByMmlSEH(const wchar_t* wmml) {
            if (wmml == nullptr || wmml[0] == L'\0' ||
                g_apis.stringFromText == nullptr || g_apis.stringFree == nullptr ||
                g_apis.decompressString == nullptr || g_apis.getPsgLenStr == nullptr)
            {
                return 0;
            }

            EslString compressed{ nullptr };
            EslString decompressed{ nullptr };
            uint32_t result = 0;

            __try {
                g_apis.stringFromText(&compressed, wmml);
                g_apis.decompressString(&decompressed, &compressed);
                // Verified in Standard.dll @ 0x1017150B: stdapi_GetPSGLength(CStringT) takes ownership
                // of its by-value parameter and calls ~CStringT before returning.
                result = g_apis.getPsgLenStr(&decompressed);
                g_apis.stringFree(&compressed);
            }
            __except (EXCEPTION_EXECUTE_HANDLER) {
                return 0;
            }

            return result;
        }

        static bool readCharacterNameSEH(void* character, wchar_t* outBuf, size_t outCap) {
            if (character == nullptr || outBuf == nullptr || outCap == 0 ||
                g_apis.getDisplayName == nullptr || g_apis.stringContent == nullptr || g_apis.stringFree == nullptr)
            {
                return false;
            }

            outBuf[0] = L'\0';
            EslString nameStr{ nullptr };

            __try {
                g_apis.getDisplayName(character, &nameStr, false, true);
                const wchar_t* content = g_apis.stringContent(&nameStr);
                bool ok = false;
                if (content != nullptr && content[0] != L'\0') {
                    wcsncpy_s(outBuf, outCap, content, _TRUNCATE);
                    ok = true;
                }
                g_apis.stringFree(&nameStr);
                return ok;
            }
            __except (EXCEPTION_EXECUTE_HANDLER) {
                outBuf[0] = L'\0';
                return false;
            }
        }

        static float readBardDurationBonusSEH(void* character) {
            if (character == nullptr || g_apis.conditionGetFlag == nullptr ||
                g_apis.stringFromText == nullptr ||
                g_apis.stringContent == nullptr || g_apis.stringFree == nullptr)
            {
                return 0.0f;
            }

            __try {
                auto vtable = *reinterpret_cast<uintptr_t**>(character);
                auto getCondMgr = reinterpret_cast<GetPointerFn>(vtable[characterConditionMgrSlot / sizeof(uintptr_t)]);
                void* condMgr = getCondMgr(character);
                if (condMgr == nullptr) {
                    return 0.0f;
                }

                // CC 114 (0x72 = BardSongUp) is bit (114 - 64) = 50 in flag word 1.
                uint64_t word1 = g_apis.conditionGetFlag(condMgr, 1);
                if ((word1 & (1ull << (MusicBuffTracker::bardSongUpConditionId - 64u))) == 0) {
                    return 0.0f;
                }

                // 700.2 x64: the condition manager at CCharacter+0xE0 is pleione::CConditionMgr
                // (Pleione.dll, vtable 0x180894658). Standard.dll's exported GetMeta overloads
                // (0x1801e9582 = `xor eax,eax; ret`, 0x1801e9568 = empty CString) are base-class
                // stubs and the actual manager OVERRIDES both: vtable slot 12 (byte +0x60) =
                // Pleione 0x18015a238 -> reads the metadata map at condMgr+0x40 (filled by
                // CConditionMgr::SetMeta 0x18015a36c) and copies the entry into the out string.
                // Resolve GetMeta through the object's vtable instead of GetProcAddress(Standard).
                auto condVtable = *reinterpret_cast<uintptr_t**>(condMgr);
                auto getMeta = reinterpret_cast<ConditionGetMetaFn>(condVtable[12]);

                EslString metaStr{ nullptr };
                g_apis.stringFromText(&metaStr, L"");
                bool ok = getMeta(condMgr, MusicBuffTracker::bardSongUpConditionId, &metaStr);
                float bonus = 0.0f;
                if (ok) {
                    const wchar_t* content = g_apis.stringContent(&metaStr);
                    if (content != nullptr && content[0] != L'\0') {
                        double val = wcstod(content, nullptr);
                        if (val > 1e-6 && val < 10.0) {
                            bonus = static_cast<float>(val);
                        }
                    }
                }
                g_apis.stringFree(&metaStr);
                return bonus;
            }
            __except (EXCEPTION_EXECUTE_HANDLER) {
                return 0.0f;
            }
        }
    }

    MusicBuffTracker::MusicBuffTracker() {
        m_hasSend = false;
        m_hasRecv = true;
        m_isEnabled = true;

        m_op.push_back(0x526D); // Notice (stdapi_ShowCaption)
        m_op.push_back(0x9090); // Effect (PlayEffect)
        m_op.push_back(0x9091); // Effect (alternate)

        g_musicTrackerInstance = this;
        log("[MusicBuffTracker] Initialized.");
    }

    MusicBuffTracker::~MusicBuffTracker() {
        if (g_musicTrackerInstance == this) {
            g_musicTrackerInstance = nullptr;
        }
    }

    MusicBuffTracker* MusicBuffTracker::instance() {
        return g_musicTrackerInstance;
    }

    void MusicBuffTracker::ensureGameApis() {
        if (g_apis.loaded) {
            return;
        }

        auto esl = GetModuleHandleA("ESL.dll");
        auto stdMod = GetModuleHandleA("Standard.dll");
        if (esl == nullptr || stdMod == nullptr) {
            return;
        }

        constexpr auto eslStrTmpl = "?$CStringT@_WVunicode_string_trait@esl@@Vunicode_string_implement@2@";

        string fromTextName = string("??0") + eslStrTmpl + "@esl@@QEAA@PEB_W@Z";
        string freeName = string("??1") + eslStrTmpl + "@esl@@QEAA@XZ";
        string contentName = string("?GetSafeContent@") + eslStrTmpl + "@esl@@QEBAPEB_WXZ";
        string decompName = string("?stdapi_DecompressString@core@@YA?AV") + eslStrTmpl + "@esl@@AEBV23@@Z";
        string psgStrName = string("?stdapi_GetPSGLength@core@@YAKV") + eslStrTmpl + "@esl@@@Z";
        string dispName = string("?GetDisplayName@ICharacter@core@@QEBA?AV") + eslStrTmpl + "@esl@@_N0@Z";
        // 700.2 x64: Standard.dll's exported IConditionMgr::GetMeta overloads
        // (?GetMeta@IConditionMgr@core@@UEBA_N...   = 0x1801e9582  `xor eax,eax; ret`
        //  ?GetMeta@IConditionMgr@core@@UEBA?AV...  = 0x1801e9568  builds an empty CStringT)
        // are base-class stubs. The manager the game actually uses (CCharacter+0xE0) is
        // pleione::CConditionMgr (vtable 0x180894658), which overrides both (slot 12 -> 0x18015a238
        // reads the metadata map at this+0x40; slot 13 -> 0x18015a2b2), so GetMeta is resolved
        // through the object's vtable in readBardDurationBonusSEH instead of GetProcAddress here.

        g_apis.stringFromText = reinterpret_cast<StringFromTextFn>(GetProcAddress(esl, fromTextName.c_str()));
        g_apis.stringFree = reinterpret_cast<StringFreeFn>(GetProcAddress(esl, freeName.c_str()));
        g_apis.stringContent = reinterpret_cast<StringContentFn>(GetProcAddress(esl, contentName.c_str()));

        g_apis.decompressString = reinterpret_cast<DecompressStrFn>(GetProcAddress(stdMod, decompName.c_str()));
        g_apis.getPsgLenId = reinterpret_cast<GetPsgLenIdFn>(GetProcAddress(stdMod, "?stdapi_GetPSGLength@core@@YAKK@Z"));
        g_apis.getPsgLenStr = reinterpret_cast<GetPsgLenStrFn>(GetProcAddress(stdMod, psgStrName.c_str()));
        g_apis.getDisplayName = reinterpret_cast<GetDisplayNameFn>(GetProcAddress(stdMod, dispName.c_str()));
        // 605.0 changed GetFlag's parameter from long to unsigned long (_KJ -> _KK) and renamed
        // GetMetaString to the virtual GetMeta (?...QBE_N... -> ?...UBE_N...).
        g_apis.conditionGetFlag = reinterpret_cast<ConditionGetFlagFn>(
            GetProcAddress(stdMod, "?GetFlag@IConditionMgr@core@@QEBA_KK@Z"));

        g_apis.loaded = true;

        if (g_apis.stringFromText == nullptr || g_apis.stringFree == nullptr || g_apis.stringContent == nullptr ||
            g_apis.decompressString == nullptr || g_apis.getPsgLenId == nullptr || g_apis.getPsgLenStr == nullptr ||
            g_apis.getDisplayName == nullptr || g_apis.conditionGetFlag == nullptr)
        {
            log("[MusicBuffTracker] Some game functions weren't found (name %d/%d/%d, mml %d/%d, display %d, condition flag %d)",
                g_apis.stringFromText != nullptr, g_apis.stringFree != nullptr, g_apis.stringContent != nullptr,
                g_apis.decompressString != nullptr, g_apis.getPsgLenId != nullptr && g_apis.getPsgLenStr != nullptr,
                g_apis.getDisplayName != nullptr, g_apis.conditionGetFlag != nullptr);
        }
    }

    uint32_t MusicBuffTracker::queryPsgLengthByIdSafe(uint32_t scoreId) {
        ensureGameApis();
        return callPsgLenByIdSEH(scoreId);
    }

    uint32_t MusicBuffTracker::queryPsgLengthByCompressedMmlSafe(const string& compressedUtf8) {
        ensureGameApis();
        if (compressedUtf8.empty()) {
            return 0;
        }
        wstring wmml = utf8ToWide(compressedUtf8);
        return callPsgLenByMmlSEH(wmml.c_str());
    }

    string MusicBuffTracker::queryCharacterNameSafe(void* character) {
        ensureGameApis();
        wchar_t buf[128]{};
        if (readCharacterNameSEH(character, buf, 128)) {
            return wideToUtf8(buf);
        }
        return {};
    }

    float MusicBuffTracker::queryBardDurationBonusSafe(void* character) {
        ensureGameApis();
        return readBardDurationBonusSEH(character);
    }

    void MusicBuffTracker::onRecv(MabiMessage mabiMessage) {
        if (mabiMessage.buffer == nullptr || mabiMessage.size <= 0) {
            return;
        }

        const unsigned long op = GetOP(mabiMessage.buffer);
        if (op != 0x526D && op != 0x9090 && op != 0x9091) {
            return;
        }

        CMabiPacket packet;
        packet.SetSource(mabiMessage.buffer, mabiMessage.size);

        if (op == 0x526D) {
            handleNotice(packet);
        }
        else {
            handleEffect(packet);
        }
    }

    void MusicBuffTracker::handleNotice(CMabiPacket& packet) {
        // 0x526D (stdapi_ShowCaption): el[0] = T_BYTE captionType (4 = MiddleSystem), el[1] = T_STRING message.
        const auto* eMsg = safeEl(packet, 1);
        if (eMsg == nullptr || eMsg->type != T_STRING || eMsg->str == nullptr || eMsg->str[0] == '\0') {
            return;
        }

        const string text = eMsg->str;
        const auto now = Clock::now();

        lock_guard<mutex> lock(m_mutex);
        handleCaptionTextLocked(text, now);
    }

    void MusicBuffTracker::handleEffect(CMabiPacket& packet) {
        const int op = packet.GetOP();
        const int base = (op == 0x9091) ? 1 : 0;
        const auto* eType = safeEl(packet, base);
        if (eType == nullptr || eType->type != T_INT) {
            return;
        }

        const uint32_t effectType = eType->int32;
        if (effectType != 0x11 && effectType != 0x12 && effectType != 0x15) {
            return;
        }

        const uint64_t bardId = static_cast<uint64_t>(packet.GetReciverId());
        if (bardId == 0) {
            return;
        }

        const auto now = Clock::now();
        lock_guard<mutex> lock(m_mutex);

        // 0x11: Playing Instrument started (CSkillPlay::OnProcessing).
        if (effectType == 0x11) {
            const auto* eCustom = safeEl(packet, base + 1);
            const auto* eScore = safeEl(packet, base + 2);
            if (eCustom == nullptr || eCustom->type != T_BYTE || eScore == nullptr) {
                return;
            }

            if (m_sessions.size() > 32) {
                pruneSessionsLocked(now);
            }

            PlayingSession& s = m_sessions[bardId];
            s.bardId = bardId;
            s.playing = true;
            s.hasLength = false;
            s.lengthPending = false;
            s.isCustomScore = (eCustom->byte8 != 0);
            s.scoreId = 0;
            s.compressedMml.clear();
            s.playLenMs = 0;
            s.totalPulses = 0;
            s.pulseCount = 0;
            s.startedAt = now;
            s.lastSeenAt = now;
            s.lastBonusCheckAt = Clock::time_point{};

            if (!s.isCustomScore && eScore->type == T_INT) {
                s.scoreId = eScore->int32;
                s.lengthPending = true;
            }
            else if (s.isCustomScore && eScore->type == T_STRING && eScore->str != nullptr) {
                s.compressedMml = eScore->str;
                s.lengthPending = !s.compressedMml.empty();
            }

            const auto* eRepeat = safeEl(packet, base + 10);
            s.repeatCount = (eRepeat != nullptr && eRepeat->type == T_BYTE && eRepeat->byte8 > 0)
                ? eRepeat->byte8
                : static_cast<uint8_t>(1);

            m_dirty.store(true, memory_order_release);
            return;
        }

        // 0x12: Playing Instrument ended (CSkillPlay::OnLeaveProcessing).
        if (effectType == 0x12) {
            if (auto it = m_sessions.find(bardId); it != m_sessions.end()) {
                it->second.playing = false;
                it->second.lastSeenAt = now;
            }
            if (m_activeStatBuff.active && m_activeStatBuff.bardId == bardId) {
                m_activeStatBuff.bardStillPlaying = false;
                m_dirty.store(true, memory_order_release);
            }
            for (auto& [cid, cb] : m_activeCondBuffs) {
                if (cb.active && cb.bardId == bardId) {
                    cb.bardStillPlaying = false;
                    m_dirty.store(true, memory_order_release);
                }
            }
            return;
        }

        // 0x15: Bard's Song control zone pulse or destroy.
        if (effectType == 0x15) {
            const auto* eSub = safeEl(packet, base + 1);
            if (eSub == nullptr || eSub->type != T_BYTE) {
                return;
            }
            const uint8_t sub = eSub->byte8;

            if (sub == 0) {
                if (auto it = m_sessions.find(bardId); it != m_sessions.end()) {
                    it->second.playing = false;
                    it->second.lastSeenAt = now;
                }
                if (m_activeStatBuff.active && m_activeStatBuff.bardId == bardId) {
                    m_activeStatBuff.bardStillPlaying = false;
                    m_dirty.store(true, memory_order_release);
                }
                for (auto& [cid, cb] : m_activeCondBuffs) {
                    if (cb.active && cb.bardId == bardId) {
                        cb.bardStillPlaying = false;
                        m_dirty.store(true, memory_order_release);
                    }
                }
                return;
            }

            // Music condition pulses: 4 = Sharp Aiming (CC 29), 5 = Fast Casting (CC 30),
            // 6 = Berserk/Outraged (CC 7) or Weakness (CC 17).
            // Verified in SkillD/_unnamed_000.cpp (FUN_1002d900 & FUN_10033e70): unlike sub=7/1,
            // these packets contain ONLY (U32 0x15, U8 sub) with ZERO target IDs, and the server
            // only sends the 0x526D caption on the first pulse (!IsIn(target, cond)).
            // Queue for main-thread range (2000u) + live condition flag verification in syncWithLocal().
            if (sub == 4 || sub == 5 || sub == 6) {
                if (m_sessions.size() > 32) {
                    pruneSessionsLocked(now);
                }
                PlayingSession& sess = m_sessions[bardId];
                sess.bardId = bardId;
                sess.playing = true;
                sess.lastSeenAt = now;

                m_lastCondPulse = { bardId, sub, now };
                if (m_pendingCondPulses.size() < 16) {
                    m_pendingCondPulses.push_back({ bardId, sub, now });
                }
                m_dirty.store(true, memory_order_release);
                return;
            }

            // Check whether our local character is among the affected target IDs (base+2 .. end).
            uint64_t myId = m_localId;
            if (myId == 0 && g_kanan != nullptr) {
                myId = static_cast<uint64_t>(g_kanan->characterId);
            }
            if (myId == 0) {
                return;
            }

            bool hitLocal = false;
            const int totalEls = packet.GetElementNum();
            vector<uint64_t> otherTargets;
            if (sub == 7) {
                otherTargets.reserve(static_cast<size_t>(max(0, totalEls - (base + 2))));
            }
            for (int i = base + 2; i < totalEls; ++i) {
                const auto* el = safeEl(packet, i);
                if (el != nullptr && el->type == T_LONG) {
                    const uint64_t tid = static_cast<uint64_t>(el->ID);
                    if (tid == myId) {
                        hitLocal = true;
                    }
                    else if (sub == 7 && tid != 0) {
                        otherTargets.push_back(tid);
                    }
                }
            }

            if (sub == 7 && !otherTargets.empty()) {
                PlayingSession& sessRef = m_sessions[bardId];
                sessRef.bardId = bardId;
                sessRef.playing = true;
                sessRef.lastSeenAt = now;

                float allyDurSec = sessRef.lastKnownBuffDurSec;
                if (m_activeStatBuff.active && m_activeStatBuff.bardId == bardId && m_activeStatBuff.durationSec > 0.0f) {
                    allyDurSec = m_activeStatBuff.durationSec;
                    sessRef.lastKnownBuffDurSec = allyDurSec;
                }
                else if (allyDurSec < 12.5f) {
                    allyDurSec = 12.5f;
                }
                const auto allyExp = now + chrono::milliseconds(static_cast<int64_t>(roundf(allyDurSec * 1000.0f)));
                constexpr size_t kMaxOtherOverhead = 64;
                for (uint64_t tid : otherTargets) {
                    if (m_otherOverheadExpires.size() >= kMaxOtherOverhead &&
                        m_otherOverheadExpires.find(tid) == m_otherOverheadExpires.end())
                    {
                        break;
                    }
                    m_otherOverheadExpires[tid] = allyExp;
                }
                m_dirty.store(true, memory_order_release);
            }

            if (!hitLocal) {
                return;
            }

            PlayingSession& sess = m_sessions[bardId];
            sess.bardId = bardId;
            sess.playing = true;
            sess.lastSeenAt = now;

            if (sub == 7) {
                // Stat buff pulse (both V1 and V2 Bard's Songs).
                // On every 10s pulse, Skill.dll!FUN_100319f0 calls IBufferMgr::RemoveBuffer(5)
                // (which sends the "disappeared" caption) right before re-adding slot 5 and
                // emitting this 0x15(7) pulse, without re-sending the song start caption.
                ++sess.pulseCount;
                m_lastStatPulse = { bardId, sub, now };
                m_lastStatPulseAppliedAt = now;

                // Cancel any pending expiry caused by slot-5 replacement on this pulse.
                if (m_pendingExpiry) {
                    m_pendingExpiry = false;
                }

                // If a laggy expiry briefly cleared m_activeStatBuff within the last 3s and the
                // same bard just pulsed us again, restore it cleanly.
                if (!m_activeStatBuff.active && m_lastExpiredStatBuff.active && !m_lastExpiredStatBuff.isHealOnly) {
                    const float sinceExp = chrono::duration<float>(now - m_lastExpiredAt).count();
                    const bool sameArchivedBard = (m_lastExpiredStatBuff.bardId == bardId) ||
                        (m_lastExpiredStatBuff.bardId == 0 &&
                         (sess.bardName.empty() || equalsIgnoreCase(sess.bardName, m_lastExpiredStatBuff.bardName)));
                    if (sinceExp >= 0.0f && sinceExp <= 3.0f && sameArchivedBard) {
                        m_activeStatBuff = m_lastExpiredStatBuff;
                        if (m_activeStatBuff.bardId == 0) {
                            m_activeStatBuff.bardId = bardId;
                        }
                    }
                }

                if (m_activeStatBuff.active && !m_activeStatBuff.isHealOnly) {
                    bool sameBard = (m_activeStatBuff.bardId == bardId);
                    if (!sameBard && m_activeStatBuff.bardId == 0 &&
                        (sess.bardName.empty() || equalsIgnoreCase(sess.bardName, m_activeStatBuff.bardName)))
                    {
                        m_activeStatBuff.bardId = bardId;
                        sameBard = true;
                    }

                    if (sameBard) {
                        m_activeStatBuff.bardStillPlaying = true;
                        recomputeActiveStatDurationLocked(now, true);
                        sess.lastKnownBuffDurSec = m_activeStatBuff.durationSec;
                        m_dirty.store(true, memory_order_release);
                    }
                }
            }
            else if (sub == 1) {
                // Heal pulse (e.g., Nao's Smile / Full Moon's Blessings).
                m_lastHealPulse = { bardId, sub, now };
                if (m_pendingExpiry && m_activeStatBuff.active && m_activeStatBuff.isHealOnly) {
                    m_pendingExpiry = false;
                }

                if (m_activeStatBuff.active && m_activeStatBuff.isHealOnly) {
                    bool sameBard = (m_activeStatBuff.bardId == bardId);
                    if (!sameBard && m_activeStatBuff.bardId == 0) {
                        auto ageMs = chrono::duration_cast<chrono::milliseconds>(now - m_activeStatBuff.startedAt).count();
                        if (ageMs >= -500 && ageMs <= 2000) {
                            m_activeStatBuff.bardId = bardId;
                            sameBard = true;
                        }
                    }
                    if (sameBard) {
                        m_activeStatBuff.bardStillPlaying = true;
                        m_activeStatBuff.durationSec = 10.5f;
                        m_activeStatBuff.startedAt = now;
                        m_activeStatBuff.expiresAt = now + chrono::milliseconds(10500);
                        m_dirty.store(true, memory_order_release);
                    }
                }
            }
        }
    }

    void MusicBuffTracker::handleCaptionTextLocked(const string& rawText, Clock::time_point now) {
        const string trimmed = trimCopy(rawText);
        if (trimmed.empty()) {
            return;
        }

        // 1. Exact music buff expiry notices (from db/bardssong.xml & code/skill.japan.txt).
        // Note: MabiPro's playinginstrumentuse.7 literally spells "peformance" without the 'r'.
        // Verified in Skill.dll!FUN_100319f0: on every 10s pulse while a bard keeps playing, the
        // server calls IBufferMgr::RemoveBuffer(5) (sending this notice) right before re-adding
        // slot 5 and broadcasting 0x15(7), WITHOUT re-sending the song start caption.
        // Defer clearing by 600ms so an immediate 0x15(7) refresh cancels the expiry seamlessly.
        if (equalsIgnoreCase(trimmed, "The effects of the music have disappeared.") ||
            equalsIgnoreCase(trimmed, "The effect of the peformance has disappeared.") ||
            equalsIgnoreCase(trimmed, "The effect of the performance has disappeared."))
        {
            if (m_activeStatBuff.active) {
                const auto sincePulseMs = chrono::duration_cast<chrono::milliseconds>(now - m_lastStatPulseAppliedAt).count();
                if (m_lastStatPulseAppliedAt != Clock::time_point{} && sincePulseMs >= 0 && sincePulseMs <= 350) {
                    // Stale RemoveBuffer(5) notice from the refresh pulse we just processed.
                    return;
                }
                m_pendingExpiry = true;
                m_pendingExpiryAt = now;
            }
            return;
        }

        const auto lines = splitLines(trimmed);
        if (lines.empty()) {
            return;
        }
        const string& first = lines[0];

        // 2. V1 Stat Buffs (Songs 1..7): "<Bard>'s playing has boosted <stat> by <val>."
        {
            const string mid = "'s playing has boosted ";
            size_t pos = first.find(mid);
            if (pos != string::npos && pos > 0) {
                string bardName = first.substr(0, pos);
                string rest = first.substr(pos + mid.size());
                const string byTok = " by ";
                size_t byPos = rest.find(byTok);
                if (byPos != string::npos) {
                    string statKey = lowerCopy(trimCopy(rest.substr(0, byPos)));
                    string valStr = cleanNumberToken(rest.substr(byPos + byTok.size()));
                    if (!statKey.empty() && !valStr.empty()) {
                        applyV1StatBuffLocked(bardName, statKey, valStr, now);
                        return;
                    }
                }
            }
        }

        // 3. V1 Condition Music Buffs (Songs 101, 102, 104).
        {
            const string tagAcc = "'s playing has increased my max. accuracy.";
            if (first.size() > tagAcc.size() &&
                first.compare(first.size() - tagAcc.size(), tagAcc.size(), tagAcc) == 0)
            {
                applyMusicCondLocked(29, first.substr(0, first.size() - tagAcc.size()), "+ Max. Accuracy", now);
                return;
            }

            const string tagCast = "'s playing has quickened my magic summon speed.";
            if (first.size() > tagCast.size() &&
                first.compare(first.size() - tagCast.size(), tagCast.size(), tagCast) == 0)
            {
                applyMusicCondLocked(30, first.substr(0, first.size() - tagCast.size()), "+ Magic Summoning Speed", now);
                return;
            }

            const string tagBzk = "'s playing has provided mysterious boosts to my body.";
            if (first.size() > tagBzk.size() &&
                first.compare(first.size() - tagBzk.size(), tagBzk.size(), tagBzk) == 0)
            {
                applyMusicCondLocked(7, first.substr(0, first.size() - tagBzk.size()), "Berserker Music", now);
                return;
            }

            const string tagWeak = "'s playing has sapped my strength.";
            if (first.size() > tagWeak.size() &&
                first.compare(first.size() - tagWeak.size(), tagWeak.size(), tagWeak) == 0)
            {
                applyMusicCondLocked(17, first.substr(0, first.size() - tagWeak.size()), "Berserker Music (Failed)", now);
                return;
            }
        }

        // 4. V2 Songs with quoted title: "<Bard>'s song, \"<SongTitle>\" rings through the land..."
        {
            const string mid = "'s song, \"";
            size_t pos = first.find(mid);
            if (pos != string::npos && pos > 0) {
                size_t titleStart = pos + mid.size();
                size_t titleEnd = first.find('"', titleStart);
                if (titleEnd != string::npos && titleEnd > titleStart) {
                    string bardName = first.substr(0, pos);
                    string songTitle = first.substr(titleStart, titleEnd - titleStart);
                    bool isEnemyMsg = containsIgnoreCase(first, "discouraging enemies");
                    applyV2SongBuffLocked(bardName, songTitle, lines, isEnemyMsg, now);
                    return;
                }
            }
        }

        // 5. V2 Songs without quoted title:
        //    - Song 208 / 213: "You feel Nao watching over you through <Bard>'s song. You are slowly regenerating."
        {
            const string pfx = "You feel Nao watching over you through ";
            const string sfx = "'s song.";
            if (first.rfind(pfx, 0) == 0) {
                size_t endPos = first.find(sfx, pfx.size());
                if (endPos != string::npos && endPos > pfx.size()) {
                    string bardName = first.substr(pfx.size(), endPos - pfx.size());
                    applyV2SongBuffLocked(bardName, "Nao's Smile", lines, false, now);
                    return;
                }
            }
        }

        //    - Song 210: "<Bard>'s song of protection rings through the land, encouraging allies."
        {
            const string mid = "'s song of protection rings through the land";
            size_t pos = first.find(mid);
            if (pos != string::npos && pos > 0) {
                applyV2SongBuffLocked(first.substr(0, pos), "Rocky Shield", lines, false, now);
                return;
            }
        }

        //    - Song 211: "<Bard>'s rock song rings through the land, encouraging allies."
        {
            const string mid = "'s rock song rings through the land";
            size_t pos = first.find(mid);
            if (pos != string::npos && pos > 0) {
                applyV2SongBuffLocked(first.substr(0, pos), "Rocky Power", lines, false, now);
                return;
            }
        }

        //    - Song 212: "<Bard>'s energetic song rings through the land, encouraging allies."
        {
            const string mid = "'s energetic song rings through the land";
            size_t pos = first.find(mid);
            if (pos != string::npos && pos > 0) {
                applyV2SongBuffLocked(first.substr(0, pos), "Rocky Magic", lines, false, now);
                return;
            }
        }
    }

    uint64_t MusicBuffTracker::matchBardIdLocked(const string& bardName, uint8_t preferredSubType,
        Clock::time_point now) const
    {
        // 1. Prefer an exact matching recent 0x15 pulse targeting us within +/- 1.5s.
        const RecentPulse* rp = (preferredSubType == 7) ? &m_lastStatPulse
            : (preferredSubType == 1) ? &m_lastHealPulse
            : &m_lastCondPulse;

        if (rp->bardId != 0) {
            auto ageMs = chrono::duration_cast<chrono::milliseconds>(now - rp->at).count();
            if (ageMs >= -500 && ageMs <= 1500) {
                return rp->bardId;
            }
        }

        // 2. Match by resolved character name among active/recent playing sessions.
        if (!bardName.empty()) {
            uint64_t bestId = 0;
            int64_t bestAge = 90000;
            for (const auto& [bid, sess] : m_sessions) {
                if (!sess.bardName.empty() && equalsIgnoreCase(sess.bardName, bardName)) {
                    auto ageMs = chrono::duration_cast<chrono::milliseconds>(now - sess.lastSeenAt).count();
                    if (ageMs >= 0 && ageMs < bestAge) {
                        bestAge = ageMs;
                        bestId = bid;
                    }
                }
            }
            if (bestId != 0) {
                return bestId;
            }
        }

        return 0;
    }

    void MusicBuffTracker::recomputeActiveStatDurationLocked(Clock::time_point now, bool resetTimer) {
        if (!m_activeStatBuff.active || m_activeStatBuff.isHealOnly) {
            return;
        }

        const PlayingSession* sess = nullptr;
        if (m_activeStatBuff.bardId != 0) {
            auto it = m_sessions.find(m_activeStatBuff.bardId);
            if (it != m_sessions.end()) {
                sess = &it->second;
            }
        }

        float durSec = 12.0f;
        bool isEst = false;

        if (m_activeStatBuff.isV2) {
            // Verified in SkillD/_unnamed_000.cpp (FUN_10030ae0 & FUN_100338e0):
            //   effMaintain = maintain_time + round(maintain_time * cc114Bonus)
            //   durationMs  = (effMaintain == 0) ? 12000 : (effMaintain + 10) * 1000
            float maint = m_activeStatBuff.baseMaintainSec;
            if (maint <= 0.0f) {
                durSec = 12.0f;
            }
            else {
                if (sess != nullptr && sess->bardDurBonus > 1e-6f) {
                    maint += roundf(maint * sess->bardDurBonus);
                }
                durSec = maint + 10.0f;
            }
            isEst = (m_activeStatBuff.songId == 0);
        }
        else {
            // Verified in SkillD/_unnamed_000.cpp (FUN_10034540):
            //   ticksRemaining == 0 (final pulse): durationMs = playLenMs * 3
            //   otherwise (intermediate pulse):    durationMs = 12000 ms
            if (sess != nullptr && sess->hasLength && sess->playLenMs > 0) {
                uint32_t total = sess->totalPulses;
                uint32_t count = max<uint32_t>(1u, sess->pulseCount);
                if (total == 0 || count >= total) {
                    durSec = static_cast<float>(sess->playLenMs * 3u) / 1000.0f;
                }
                else {
                    durSec = 12.0f;
                }
                isEst = false;
            }
            else {
                durSec = 12.0f;
                isEst = true;
            }
        }

        if (resetTimer) {
            m_activeStatBuff.durationSec = durSec;
            m_activeStatBuff.isEstimate = isEst;
            m_activeStatBuff.startedAt = now;
            m_activeStatBuff.expiresAt = now + chrono::milliseconds(static_cast<int64_t>(roundf(durSec * 1000.0f)));
        }
        else {
            // Adjust duration in place when async PSG length / CC 114 finishes resolving right after start.
            float elapsed = chrono::duration<float>(now - m_activeStatBuff.startedAt).count();
            m_activeStatBuff.durationSec = durSec;
            m_activeStatBuff.isEstimate = isEst;
            float rem = max(0.0f, durSec - elapsed);
            m_activeStatBuff.expiresAt = now + chrono::milliseconds(static_cast<int64_t>(roundf(rem * 1000.0f)));
        }
    }

    void MusicBuffTracker::applyV1StatBuffLocked(const string& bardName, const string& statKey,
        const string& valStr, Clock::time_point now)
    {
        uint32_t songId = 0;
        const char* songName = "Music Buff";
        const char* badge = "MUS";
        string statLabel = normalizeStatDisplayName(statKey);

        if (statKey == "strength")          { songId = 1; songName = "+ Strength";     badge = "STR"; }
        else if (statKey == "dexterity")    { songId = 2; songName = "+ Dexterity";    badge = "DEX"; }
        else if (statKey == "intelligence") { songId = 3; songName = "+ Intelligence"; badge = "INT"; }
        else if (statKey == "luck")         { songId = 4; songName = "+ Luck";         badge = "LUK"; }
        else if (statKey == "will")         { songId = 5; songName = "+ Will";         badge = "WIL"; }
        else if (statKey == "defense")      { songId = 6; songName = "+ Defense";      badge = "DEF"; }
        else if (statKey == "protection")   { songId = 7; songName = "+ Protection";   badge = "PROT"; }

        uint64_t bardId = matchBardIdLocked(bardName, 7, now);

        ActiveMusicStatBuff b{};
        b.active = true;
        b.isV2 = false;
        b.isHealOnly = false;
        b.isDebuffOnly = false;
        b.songId = songId;
        b.bardId = bardId;
        b.bardName = bardName;
        b.songName = songName;
        b.badgeText = badge;
        b.effects.push_back({ statLabel + " +" + valStr, EffectTone::Buff });

        if (bardId != 0) {
            if (auto it = m_sessions.find(bardId); it != m_sessions.end()) {
                b.bardStillPlaying = it->second.playing;
                if (it->second.bardName.empty()) {
                    it->second.bardName = bardName;
                }
            }
        }

        m_pendingExpiry = false;
        m_activeStatBuff = move(b);
        recomputeActiveStatDurationLocked(now, true);
        if (m_activeStatBuff.bardId != 0) {
            if (auto it = m_sessions.find(m_activeStatBuff.bardId); it != m_sessions.end()) {
                it->second.lastKnownBuffDurSec = m_activeStatBuff.durationSec;
            }
        }
        m_dirty.store(true, memory_order_release);
    }

    void MusicBuffTracker::applyV2SongBuffLocked(const string& bardName, const string& songTitle,
        const vector<string>& lines, bool isEnemyMsg, Clock::time_point now)
    {
        vector<EffectLine> effects;
        bool anyBuff = false;
        bool anyDebuff = false;

        for (size_t i = 1; i < lines.size(); ++i) {
            EffectLine ef{};
            if (parseV2EffectLine(lines[i], ef)) {
                if (ef.tone == EffectTone::Buff) anyBuff = true;
                else if (ef.tone == EffectTone::Debuff) anyDebuff = true;
                effects.push_back(move(ef));
            }
        }

        V2SongMeta meta{};
        bool known = lookupV2SongMeta(songTitle, effects, meta);

        // Pure instant heal songs (Full Moon's Blessings, Rocky Magic) with maintain_time == 0
        // do not place a lasting buff in IBufferMgr; skip creating a persistent tile for those.
        if (known && meta.isHealOnly && meta.maintainSec <= 0.0f) {
            return;
        }

        // If enemy_msg for Seal of Time ("discouraging enemies") has no buff lines targeting us
        // (i.e. we're an ally receiving friend_msg when Seal of Time targets enemy only), don't show a debuff on allies!
        if (known && meta.songId == 205 && !isEnemyMsg && effects.empty()) {
            return;
        }

        const bool isHealOnly = known && meta.isHealOnly;
        uint64_t bardId = matchBardIdLocked(bardName, isHealOnly ? 1 : 7, now);

        ActiveMusicStatBuff b{};
        b.active = true;
        b.isV2 = true;
        b.isHealOnly = isHealOnly;
        b.isDebuffOnly = (!anyBuff && anyDebuff);
        b.songId = known ? meta.songId : 0u;
        b.bardId = bardId;
        b.bardName = bardName;
        b.songName = known ? meta.displayName : songTitle;
        b.badgeText = known ? meta.badge : "MUS";
        b.effects = move(effects);
        b.baseMaintainSec = known ? meta.maintainSec : 10.0f;

        if (bardId != 0) {
            if (auto it = m_sessions.find(bardId); it != m_sessions.end()) {
                b.bardStillPlaying = it->second.playing;
                if (it->second.bardName.empty()) {
                    it->second.bardName = bardName;
                }
            }
        }

        m_pendingExpiry = false;
        if (isHealOnly) {
            // Heal-over-time song (e.g. Nao's Smile): lasts per 10s pulse while bard plays.
            b.durationSec = 10.5f;
            b.isEstimate = false;
            b.startedAt = now;
            b.expiresAt = now + chrono::milliseconds(10500);
            m_activeStatBuff = move(b);
        }
        else {
            m_activeStatBuff = move(b);
            recomputeActiveStatDurationLocked(now, true);
            if (m_activeStatBuff.bardId != 0) {
                if (auto it = m_sessions.find(m_activeStatBuff.bardId); it != m_sessions.end()) {
                    it->second.lastKnownBuffDurSec = m_activeStatBuff.durationSec;
                }
            }
        }

        m_dirty.store(true, memory_order_release);
    }

    void MusicBuffTracker::applyMusicCondLocked(uint32_t condId, const string& bardName,
        const string& songName, Clock::time_point now)
    {
        uint8_t sub = (condId == 29) ? 4 : (condId == 30 ? 5 : 6);
        uint64_t bardId = matchBardIdLocked(bardName, sub, now);

        float durBonus = 0.0f;
        uint32_t playLenMs = 0;
        bool hasLen = false;

        if (bardId != 0) {
            if (auto it = m_sessions.find(bardId); it != m_sessions.end()) {
                durBonus = it->second.bardDurBonus;
                playLenMs = it->second.playLenMs;
                hasLen = it->second.hasLength;
                if (it->second.bardName.empty()) {
                    it->second.bardName = bardName;
                }
            }
        }

        float durSec = 12.0f * (1.0f + durBonus);
        bool isEst = false;
        if (condId == 17) {
            // Weakness lasts playLenMs * (1 + durBonus) (verified in SkillD FUN_1002d900).
            if (hasLen && playLenMs > 0) {
                durSec = (static_cast<float>(playLenMs) / 1000.0f) * (1.0f + durBonus);
            }
            else {
                isEst = true;
            }
        }

        auto& cb = m_activeCondBuffs[condId];
        cb.active = true;
        cb.isEstimate = isEst;
        cb.bardStillPlaying = (condId != 17);
        cb.condId = condId;
        cb.bardId = bardId;
        cb.bardName = bardName;
        cb.songName = songName;
        cb.durationSec = durSec;
        cb.startedAt = now;
        cb.expiresAt = now + chrono::milliseconds(static_cast<int64_t>(roundf(durSec * 1000.0f)));

        m_dirty.store(true, memory_order_release);
    }

    void MusicBuffTracker::syncWithLocal(uint64_t localId, bool isDead, uint64_t activeCondWord0, bool hasCondWord0) {
        const auto now = Clock::now();

        // Collect main-thread resolution work while holding the mutex, then call Standard/ESL
        // APIs outside the lock so packet receive never stalls on game API calls.
        struct PendingResolve {
            uint64_t bardId;
            bool needLength;
            bool isCustomScore;
            uint32_t scoreId;
            string compressedMml;
            uint8_t repeatCount;
            bool needName;
        };

        vector<PendingResolve> work;
        vector<PendingCondPulse> condPulses;
        {
            lock_guard<mutex> lock(m_mutex);

            if (localId == 0 || (m_localId != 0 && m_localId != localId)) {
                m_localId = localId;
                m_activeStatBuff = {};
                m_lastExpiredStatBuff = {};
                m_pendingExpiry = false;
                m_activeCondBuffs.clear();
                m_pendingCondPulses.clear();
                m_otherOverheadExpires.clear();
                m_sessions.clear();
                m_lastStatPulse = {};
                m_lastHealPulse = {};
                m_lastCondPulse = {};
                return;
            }
            m_localId = localId;

            if (isDead) {
                if (m_activeStatBuff.active || !m_activeCondBuffs.empty() || m_pendingExpiry) {
                    m_activeStatBuff = {};
                    m_lastExpiredStatBuff = {};
                    m_pendingExpiry = false;
                    m_activeCondBuffs.clear();
                    m_pendingCondPulses.clear();
                    m_dirty.store(true, memory_order_release);
                }
            }

            if (!m_pendingCondPulses.empty()) {
                condPulses.swap(m_pendingCondPulses);
            }

            // Finalize deferred expiry once 600ms have elapsed with no replacement 0x15(7) pulse.
            if (m_pendingExpiry &&
                chrono::duration_cast<chrono::milliseconds>(now - m_pendingExpiryAt).count() >= 600)
            {
                m_pendingExpiry = false;
                if (m_activeStatBuff.active) {
                    m_lastExpiredStatBuff = m_activeStatBuff;
                    m_lastExpiredAt = now;
                    m_activeStatBuff = {};
                    m_dirty.store(true, memory_order_release);
                }
            }

            // Prune expired stat buff (small 0.35s grace to avoid flicker on 10s pulse boundaries).
            if (m_activeStatBuff.active &&
                chrono::duration<float>(now - m_activeStatBuff.expiresAt).count() >= 0.35f)
            {
                m_lastExpiredStatBuff = m_activeStatBuff;
                m_lastExpiredAt = now;
                m_pendingExpiry = false;
                m_activeStatBuff = {};
                m_dirty.store(true, memory_order_release);
            }

            // Prune expired nearby ally music overhead timers.
            for (auto it = m_otherOverheadExpires.begin(); it != m_otherOverheadExpires.end(); ) {
                if (chrono::duration<float>(now - it->second).count() >= 0.35f) {
                    it = m_otherOverheadExpires.erase(it);
                }
                else {
                    ++it;
                }
            }

            // Prune condition music buffs once the server actually removes the condition, or past grace.
            for (auto it = m_activeCondBuffs.begin(); it != m_activeCondBuffs.end(); ) {
                const uint32_t cid = it->first;
                const bool serverHasCond = hasCondWord0 && cid < 64u && ((activeCondWord0 & (1ull << cid)) != 0);
                const float ageSec = chrono::duration<float>(now - it->second.startedAt).count();
                const float pastExpSec = chrono::duration<float>(now - it->second.expiresAt).count();
                const float graceSec = (serverHasCond && it->second.bardStillPlaying) ? 1.5f : 0.35f;

                if (!it->second.active ||
                    (hasCondWord0 && !serverHasCond && ageSec > 1.5f) ||
                    pastExpSec >= graceSec)
                {
                    it = m_activeCondBuffs.erase(it);
                }
                else {
                    ++it;
                }
            }

            // Prune stale sessions (even if stuck playing=true after bard leaves range) and collect
            // sessions needing main-thread queries (throttling CC 114 bonus checks to 0.5 Hz).
            pruneSessionsLocked(now);

            for (auto& [bid, s] : m_sessions) {
                const bool needBonus = s.playing &&
                    (s.lastBonusCheckAt == Clock::time_point{} ||
                     chrono::duration<float>(now - s.lastBonusCheckAt).count() >= 2.0f);

                if (s.lengthPending || s.bardName.empty() || needBonus) {
                    if (needBonus) {
                        s.lastBonusCheckAt = now;
                    }
                    work.push_back({
                        s.bardId,
                        s.lengthPending,
                        s.isCustomScore,
                        s.scoreId,
                        s.lengthPending ? s.compressedMml : string{},
                        s.repeatCount,
                        s.bardName.empty()
                    });
                }
            }
        }

        if (work.empty() && condPulses.empty()) {
            return;
        }

        // Check range (exact 2000-unit Bard Song radius from SkillD!FUN_1002cfd0 + 50u slack)
        // for any target-less 0x15(4/5/6) music condition pulses on the main thread.
        struct VerifiedCondPulse {
            uint64_t bardId;
            uint8_t subType;
            Clock::time_point at;
            bool inRange;
            string bardName;
            bool gotBonus;
            float durBonus;
        };

        vector<VerifiedCondPulse> verifiedPulses;
        if (!condPulses.empty()) {
            void* localChar = ground::localCharacter();
            float lx = 0.0f, ly = 0.0f, lz = 0.0f;
            const bool haveLocalPos = (localChar != nullptr) && ground::feetPosition(localChar, lx, ly, lz);

            verifiedPulses.reserve(condPulses.size());
            for (const auto& p : condPulses) {
                VerifiedCondPulse vp{};
                vp.bardId = p.bardId;
                vp.subType = p.subType;
                vp.at = p.at;
                vp.inRange = (p.bardId == localId);

                void* bardChar = (p.bardId == localId) ? localChar : ground::findCharacter(p.bardId);
                if (bardChar != nullptr) {
                    if (!vp.inRange && haveLocalPos) {
                        float bx = 0.0f, by = 0.0f, bz = 0.0f;
                        if (ground::feetPosition(bardChar, bx, by, bz)) {
                            const float dx = bx - lx;
                            const float dy = by - ly;
                            const float dz = bz - lz;
                            vp.inRange = (dx * dx + dy * dy + dz * dz) <= (2050.0f * 2050.0f);
                        }
                        else {
                            vp.inRange = true;
                        }
                    }
                    else if (!vp.inRange) {
                        vp.inRange = true;
                    }
                    vp.bardName = queryCharacterNameSafe(bardChar);
                    vp.durBonus = queryBardDurationBonusSafe(bardChar);
                    vp.gotBonus = true;
                }
                verifiedPulses.push_back(move(vp));
            }
        }

        struct ResolvedResult {
            uint64_t bardId;
            bool gotLength;
            uint32_t playLenMs;
            string bardName;
            bool gotBonus;
            float durBonus;
        };

        vector<ResolvedResult> results;
        results.reserve(work.size());

        for (const auto& item : work) {
            ResolvedResult r{};
            r.bardId = item.bardId;

            if (item.needLength) {
                uint32_t len = item.isCustomScore
                    ? queryPsgLengthByCompressedMmlSafe(item.compressedMml)
                    : queryPsgLengthByIdSafe(item.scoreId);
                if (len > 0) {
                    if (item.repeatCount > 1) {
                        len *= item.repeatCount;
                    }
                    if (len < 5000u) {
                        len = 5000u;
                    }
                    r.gotLength = true;
                    r.playLenMs = len;
                }
            }

            void* bardChar = ground::findCharacter(item.bardId);
            if (bardChar != nullptr) {
                if (item.needName) {
                    r.bardName = queryCharacterNameSafe(bardChar);
                }
                r.durBonus = queryBardDurationBonusSafe(bardChar);
                r.gotBonus = true;
            }

            results.push_back(move(r));
        }

        lock_guard<mutex> lock(m_mutex);
        bool activeNeedsRecompute = false;

        for (const auto& r : results) {
            auto it = m_sessions.find(r.bardId);
            if (it == m_sessions.end()) {
                continue;
            }
            auto& s = it->second;

            if (s.lengthPending) {
                s.lengthPending = false;
                s.compressedMml.clear();
                if (r.gotLength) {
                    s.hasLength = true;
                    s.playLenMs = r.playLenMs;
                    s.totalPulses = r.playLenMs / 10000u;
                    if (m_activeStatBuff.active && m_activeStatBuff.bardId == r.bardId) {
                        activeNeedsRecompute = true;
                    }
                }
            }

            if (!r.bardName.empty() && s.bardName.empty()) {
                s.bardName = r.bardName;
                if (m_activeStatBuff.active && m_activeStatBuff.bardId == 0 &&
                    equalsIgnoreCase(m_activeStatBuff.bardName, r.bardName))
                {
                    m_activeStatBuff.bardId = r.bardId;
                    m_activeStatBuff.bardStillPlaying = s.playing;
                    activeNeedsRecompute = true;
                }
            }

            if (r.gotBonus && fabsf(r.durBonus - s.bardDurBonus) > 1e-4f) {
                s.bardDurBonus = r.durBonus;
                if (m_activeStatBuff.active && m_activeStatBuff.bardId == r.bardId) {
                    activeNeedsRecompute = true;
                }
            }
        }

        // Apply verified target-less 0x15(4/5/6) music condition pulses (CC 29, 30, 7, 17).
        for (const auto& vp : verifiedPulses) {
            if (!vp.inRange || isDead) {
                continue;
            }

            float durBonus = vp.gotBonus ? vp.durBonus : 0.0f;
            uint32_t playLenMs = 0;
            bool hasLen = false;
            string sessName = vp.bardName;

            if (auto sit = m_sessions.find(vp.bardId); sit != m_sessions.end()) {
                if (vp.gotBonus) {
                    sit->second.bardDurBonus = vp.durBonus;
                }
                else {
                    durBonus = sit->second.bardDurBonus;
                }
                if (!vp.bardName.empty() && sit->second.bardName.empty()) {
                    sit->second.bardName = vp.bardName;
                }
                else if (sessName.empty()) {
                    sessName = sit->second.bardName;
                }
                playLenMs = sit->second.playLenMs;
                hasLen = sit->second.hasLength;
            }

            const float durSec = 12.0f * (1.0f + durBonus);
            auto isServerCondOn = [&](uint32_t cid) -> bool {
                return hasCondWord0 && cid < 64u && ((activeCondWord0 & (1ull << cid)) != 0);
            };

            auto refreshCond = [&](uint32_t cid, const char* fallbackSong, float sec, bool stillPlaying) {
                auto it = m_activeCondBuffs.find(cid);
                const bool hadEntry = (it != m_activeCondBuffs.end() && it->second.active);
                if (!hadEntry && !isServerCondOn(cid)) {
                    return;
                }
                auto& cb = m_activeCondBuffs[cid];
                cb.active = true;
                cb.isEstimate = false;
                cb.bardStillPlaying = stillPlaying;
                cb.condId = cid;
                if (cb.bardId == 0 || cb.bardId == vp.bardId || !hadEntry) {
                    cb.bardId = vp.bardId;
                }
                if (cb.bardName.empty() && !sessName.empty()) {
                    cb.bardName = sessName;
                }
                if (cb.songName.empty()) {
                    cb.songName = fallbackSong;
                }
                cb.durationSec = sec;
                cb.startedAt = vp.at;
                cb.expiresAt = vp.at + chrono::milliseconds(static_cast<int64_t>(roundf(sec * 1000.0f)));
                m_dirty.store(true, memory_order_release);
            };

            if (vp.subType == 4) {
                refreshCond(29, "+ Max. Accuracy", durSec, true);
            }
            else if (vp.subType == 5) {
                refreshCond(30, "+ Magic Summoning Speed", durSec, true);
            }
            else if (vp.subType == 6) {
                const bool weakOn = isServerCondOn(17);
                const bool berserkOn = isServerCondOn(7);
                auto wit = m_activeCondBuffs.find(17);
                if (weakOn || (!berserkOn && wit != m_activeCondBuffs.end() && wit->second.active &&
                    chrono::duration<float>(now - wit->second.startedAt).count() < 2.0f))
                {
                    // Weakness only pulses once per song (playLenMs * (1 + durBonus)).
                    if (wit == m_activeCondBuffs.end() || !wit->second.active || wit->second.isEstimate) {
                        float weakSec = (hasLen && playLenMs > 0)
                            ? (static_cast<float>(playLenMs) / 1000.0f) * (1.0f + durBonus)
                            : durSec;
                        refreshCond(17, "Berserker Music (Failed)", weakSec, false);
                        if (auto it17 = m_activeCondBuffs.find(17); it17 != m_activeCondBuffs.end()) {
                            it17->second.isEstimate = !hasLen;
                        }
                    }
                }
                else {
                    refreshCond(7, "Berserker Music", durSec, true);
                }
            }
        }

        if (activeNeedsRecompute) {
            recomputeActiveStatDurationLocked(now, false);
            m_dirty.store(true, memory_order_release);
        }
    }

    void MusicBuffTracker::pruneSessionsLocked(Clock::time_point now) {
        constexpr size_t kMaxSessions = 64;

        for (auto it = m_sessions.begin(); it != m_sessions.end(); ) {
            const float idleSec = chrono::duration<float>(now - it->second.lastSeenAt).count();
            // Active bards emit 0x15 pulses every 10s (and V2 caps at 60s), so > 90s with no packets
            // means the bard stopped, moved out of range, or logged off.
            if (idleSec > 90.0f) {
                if (m_activeStatBuff.active && m_activeStatBuff.bardId == it->first) {
                    m_activeStatBuff.bardStillPlaying = false;
                }
                it = m_sessions.erase(it);
            }
            else {
                ++it;
            }
        }

        // Hard bound so even crowded-town burst traffic can never grow m_sessions unboundedly.
        while (m_sessions.size() > kMaxSessions) {
            auto oldest = m_sessions.begin();
            for (auto it = next(m_sessions.begin()); it != m_sessions.end(); ++it) {
                if (it->second.lastSeenAt < oldest->second.lastSeenAt) {
                    oldest = it;
                }
            }
            m_sessions.erase(oldest);
        }
    }

    bool MusicBuffTracker::consumeDirty() {
        return m_dirty.exchange(false, memory_order_acq_rel);
    }

    bool MusicBuffTracker::getActiveStatBuff(ActiveMusicStatBuff& out) const {
        lock_guard<mutex> lock(m_mutex);
        if (!m_activeStatBuff.active) {
            return false;
        }
        out = m_activeStatBuff;
        return true;
    }

    bool MusicBuffTracker::getActiveCondBuff(uint32_t condId, ActiveMusicCondBuff& out) const {
        lock_guard<mutex> lock(m_mutex);
        auto it = m_activeCondBuffs.find(condId);
        if (it == m_activeCondBuffs.end() || !it->second.active) {
            return false;
        }
        out = it->second;
        return true;
    }

    void MusicBuffTracker::copyActiveOverheadTargets(vector<uint64_t>& outTargetIds) const {
        outTargetIds.clear();
        lock_guard<mutex> lock(m_mutex);
        const auto now = Clock::now();
        if (m_activeStatBuff.active && m_localId != 0) {
            outTargetIds.push_back(m_localId);
        }
        for (const auto& [tid, exp] : m_otherOverheadExpires) {
            if (tid != 0 && tid != m_localId && chrono::duration<float>(now - exp).count() < 0.35f) {
                outTargetIds.push_back(tid);
            }
        }
    }

    void MusicBuffTracker::markTargetDead(uint64_t targetId) {
        if (targetId == 0) {
            return;
        }
        lock_guard<mutex> lock(m_mutex);
        if (targetId == m_localId) {
            if (m_activeStatBuff.active || m_pendingExpiry) {
                m_activeStatBuff = {};
                m_lastExpiredStatBuff = {};
                m_pendingExpiry = false;
                m_dirty.store(true, memory_order_release);
            }
        }
        else {
            m_otherOverheadExpires.erase(targetId);
        }
    }
}

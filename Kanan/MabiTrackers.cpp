#include <algorithm>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <set>
#include <sstream>
#include <vector>

#include <Windows.h>
#include <shellapi.h>

#include <imgui.h>
#include <json.hpp>
#include <String.hpp>

#include "Log.hpp"
#include "MabiTrackers.hpp"

#pragma comment(lib, "shell32.lib")

using namespace std;
using nlohmann::json;

namespace kanan {
    static MabiTrackers* g_mabiTrackers{ nullptr };

    // esl::CStringT<wchar_t> functions (ESL.dll). A CStringT is a single pointer.
    using StringCtorFn = void*(__thiscall*)(void* str, const wchar_t* text);
    using StringDtorFn = void(__thiscall*)(void* str);
    using StringContentFn = const wchar_t*(__thiscall*)(const void* str);
    // core::CWeatherMgr::FindWeatherTable(const CStringT& name) -> SWeatherTable*
    using FindTableFn = const uint8_t*(__thiscall*)(void* mgr, const void* name);
    using GetGlobalTimeFn = uint64_t(__cdecl*)();
    // core::ITerrain::GetRegionGroupID(region id): the region's group, 0 for an unknown region.
    using GetRegionGroupIdFn = uint32_t(__thiscall*)(void* terrain, uint32_t region);

    static bool g_triedExports{ false };
    static uintptr_t* g_worldBlock{ nullptr };      // TSingleton<pleione::CWorld>::s_pInstanceBlock
    static void* g_weatherMgrVtable{ nullptr };     // core::CWeatherMgr's vtable
    static FindTableFn g_findTable{ nullptr };
    static GetGlobalTimeFn g_getGlobalTime{ nullptr };
    static GetRegionGroupIdFn g_getRegionGroupId{ nullptr };
    static StringCtorFn g_stringCtor{ nullptr };
    static StringDtorFn g_stringDtor{ nullptr };
    static StringContentFn g_stringContent{ nullptr };
    // core::CGateMgr (core::g_cGateMgrBlock is the object) and its GetMoongateSequence(): the moon
    // gate rotation from db/gate.xml, a vector of gate names ("_moongate_tirchonaill").
    using GetMoongateSequenceFn = const uintptr_t*(__thiscall*)(const void* mgr);
    static void* g_gateMgr{ nullptr };
    static GetMoongateSequenceFn g_getMoongateSequence{ nullptr };

    // Region groups with weather and their weather tables, from the server's weatherserver.xml. The
    // names are the game's own for the regions in each group (MabiPro's region files and minimap
    // names, db/minimapinfo.xml); minor places are shown on a card's "also" line.
    struct KnownGroup {
        uint32_t group;
        const char* table;
        const char* names;      // separated by '|'
        bool minor;
    };

    static const KnownGroup KNOWN_GROUPS[] = {
        { 1, "type1", "Tir Chonaill", false },
        { 50, "type1", "Dugald Aisle", false },
        { 2000, "type1", "Dugald Aisle Residential Area", true },
        { 2001, "type1", "Dugald Aisle Castle", true },
        { 100, "type2", "Dunbarton", false },
        { 150, "type2", "Gairech", false },
        { 10400, "type2", "Fiodh Dungeon Lobby", true },
        { 200, "type3", "Bangor", false },
        { 400, "type4", "Emain Macha", false },
        { 450, "type5", "Sen Mag Plains", false },
        { 2002, "type5", "Sen Mag Residential Area", true },
        { 2003, "type5", "Sen Mag Castle", true },
        { 64, "type6", "Morva Aisle", false },
        { 65, "type6", "Port Ceann", false },
        { 2, "type7", "Rano|Port Qilla", false },
        { 4, "type8", "Connous", false },
        { 21, "type9", "Courcle", false },
        { 23, "type10", "Zardine", false },
        { 28, "type12", "Taillteann", false },
        { 29, "type12", "Sliab Cuilin|Abb Neagh", false },
        { 31, "type12", "Corrib Valley|Blago Prairie", false },
        { 32, "type12", "Tara", false },
    };

    static vector<string> splitNames(const char* names) {
        vector<string> out;
        stringstream ss{ names };
        string name;

        while (getline(ss, name, '|')) {
            out.push_back(name);
        }

        return out;
    }

    // How far .weather looks ahead for the next change, in 20-minute slots.
    static const int SLOTS_AFTER = 14 * 24 * 3;

    // The page, built into Kanan.asi from MabiTrackers.html (MabiTrackers.rc).
    static const char* PAGE_PLACEHOLDER = "/*MABI_TRACKERS_DATA*/null";

    static void resolveExports() {
        if (g_triedExports) {
            return;
        }

        g_triedExports = true;

        auto pleione = GetModuleHandleA("Pleione.dll");
        auto standard = GetModuleHandleA("Standard.dll");
        auto esl = GetModuleHandleA("ESL.dll");

        if (pleione == nullptr || standard == nullptr || esl == nullptr) {
            return;
        }

        // 700.2: TSingleton<pleione::CWorld>::s_pInstanceBlock is no longer exported; it is the 8-byte
        // pointer variable at Pleione+0xD300B8 (same slot GroundDrawing uses).
        g_worldBlock = (uintptr_t*)((uintptr_t)pleione + 0xD300B8);
        g_weatherMgrVtable = (void*)GetProcAddress(standard, "??_7CWeatherMgr@core@@6B@");
        g_findTable = (FindTableFn)GetProcAddress(standard,
            "?FindWeatherTable@CWeatherMgr@core@@QEAAPEBUSWeatherTable@2@AEBV?$CStringT@_WVunicode_string_trait@esl@@Vunicode_string_implement@2@@esl@@@Z");
        g_getGlobalTime = (GetGlobalTimeFn)GetProcAddress(standard, "?stdapi_GetGlobalTime@core@@YA_KXZ");
        g_getRegionGroupId = (GetRegionGroupIdFn)GetProcAddress(standard, "?GetRegionGroupID@ITerrain@core@@QEBAKK@Z");
        g_stringCtor = (StringCtorFn)GetProcAddress(esl, "??0?$CStringT@_WVunicode_string_trait@esl@@Vunicode_string_implement@2@@esl@@QEAA@PEB_W@Z");
        g_stringDtor = (StringDtorFn)GetProcAddress(esl, "??1?$CStringT@_WVunicode_string_trait@esl@@Vunicode_string_implement@2@@esl@@QEAA@XZ");
        g_stringContent = (StringContentFn)GetProcAddress(esl, "?GetSafeContent@?$CStringT@_WVunicode_string_trait@esl@@Vunicode_string_implement@2@@esl@@QEBAPEB_WXZ");
        g_gateMgr = (void*)GetProcAddress(standard, "?g_cGateMgrBlock@core@@3PAEA");
        g_getMoongateSequence = (GetMoongateSequenceFn)GetProcAddress(standard,
            "?GetMoongateSequence@CGateMgr@core@@QEBAPEAV?$vector@V?$CStringT@_WVunicode_string_trait@esl@@Vunicode_string_implement@2@@esl@@V?$allocator@V?$CStringT@_WVunicode_string_trait@esl@@Vunicode_string_implement@2@@esl@@@stlpx_std@@@stlpx_std@@XZ");

        log("[MabiTrackers] World %p, weather manager vtable %p, FindWeatherTable %p, GetGlobalTime %p, gate manager %p, "
            "RegionGroupID %p, MoongateSequence %p, strings %p/%p/%p",
            g_worldBlock, g_weatherMgrVtable, g_findTable, g_getGlobalTime, g_gateMgr,
            g_getRegionGroupId, g_getMoongateSequence,
            g_stringCtor, g_stringDtor, g_stringContent);
    }

    static bool hasExports() {
        resolveExports();

        return g_worldBlock != nullptr && g_weatherMgrVtable != nullptr && g_findTable != nullptr &&
            g_getGlobalTime != nullptr && g_stringCtor != nullptr && g_stringDtor != nullptr && g_stringContent != nullptr;
    }

    // 700.2 x64: pleione::CWorld + 0x40 -> CClientWeatherMgr (16 bytes; its +8 points at a 0x90-byte
    // block whose +8 IS core::CWeatherMgr, vtable at +0). Verified in Pleione: CWorld ctor
    // FUN_180019xxx allocates it at [CWorld+0x40] (ctor 0x18017552c); the wrapper's methods
    // (0x180175f30) read [X+8]+8 and call CWeatherMgr via the Standard export slots. 0 when the game
    // hasn't set it up (or the layout isn't the expected one).
    static uintptr_t findWeatherManagerUnsafe() {
        auto world = *g_worldBlock;
        auto clientWeather = world ? *(uintptr_t*)(world + 0x40) : 0;
        auto inner = clientWeather ? *(uintptr_t*)(clientWeather + 8) : 0;
        auto mgr = inner ? inner + 8 : 0;

        return (mgr != 0 && *(void**)mgr == g_weatherMgrVtable) ? mgr : 0;
    }

    static uintptr_t findWeatherManager() {
        if (!hasExports()) {
            return 0;
        }

        __try {
            return findWeatherManagerUnsafe();
        }
        __except (EXCEPTION_EXECUTE_HANDLER) {
            return 0;
        }
    }

    // An RTTI class name ("?AVCWeatherDescTable@@"), or "" when there is none.
    // 700.2 x64 RTTI: the complete object locator is the qword before the vtable; its +12 is an RVA
    // to the type descriptor (relative to Standard.dll's image base); the name is at td+0x10
    // (two pointers before it, not one as on x86).
    static const char* className(uintptr_t object) {
        auto base = (uintptr_t)GetModuleHandleA("Standard.dll");
        auto vtable = *(uintptr_t*)object;
        auto locator = vtable ? *(uintptr_t*)(vtable - 8) : 0;
        auto typeRva = locator ? *(uint32_t*)(locator + 12) : 0;

        return (base != 0 && typeRva != 0) ? (const char*)(base + typeRva + 0x10) : "";
    }

    // The server's weather for a region group: which weather table, or "-" for other weather
    // (constant weather, no table).
    struct Assignment {
        uint32_t group;
        char table[32];
    };

    // core::CWeatherMgr's region group map (x64 STLport map<unsigned long, channels*>: nodes have
    // parent +8, left +10h, right +18h, key +20h, value +28h; map header at impl+0x48, root at
    // [impl+0x50], end sentinel = impl+0x48). The value points at a struct whose first field is the
    // 16-byte entry array ({IWeatherDesc*, start time}); entry 0 is what the server sent. The
    // desc's CStringT name is at +0x10 (CWeatherDescTable layout in 700.2).
    static void collectGroups(uintptr_t node, uintptr_t end, Assignment* out, int& count, int max, int depth) {
        if (node == 0 || node == end || count >= max || depth > 64) {
            return;
        }

        collectGroups(*(uintptr_t*)(node + 0x10), end, out, count, max, depth + 1);

        auto value = *(uintptr_t*)(node + 0x28);
        auto entries = value ? *(uintptr_t*)value : 0;
        auto desc = entries ? *(uintptr_t*)entries : 0;

        if (desc != 0 && count < max) {
            auto& a = out[count++];

            a.group = *(uint32_t*)(node + 0x20);
            strcpy_s(a.table, "-");

            if (strstr(className(desc), "CWeatherDescTable") != nullptr) {
                auto name = g_stringContent((const void*)(desc + 0x10));

                if (name != nullptr) {
                    if (WideCharToMultiByte(CP_UTF8, 0, name, -1, a.table, (int)sizeof(a.table), nullptr, nullptr) <= 0) {
                        strcpy_s(a.table, "-");
                    }
                    a.table[sizeof(a.table) - 1] = '\0';
                }
            }
        }

        collectGroups(*(uintptr_t*)(node + 0x18), end, out, count, max, depth + 1);
    }

    static int readAssignments(uintptr_t mgr, Assignment* out, int max) {
        int count = 0;

        __try {
            auto impl = *(uintptr_t*)(mgr + 8);

            if (impl != 0) {
                collectGroups(*(uintptr_t*)(impl + 0x50), impl + 0x48, out, count, max, 0);
            }
        }
        __except (EXCEPTION_EXECUTE_HANDLER) {
            log("[MabiTrackers] Reading the weather assignments failed");
        }

        return count;
    }

    // The region group a region belongs to, from the terrain the weather manager was started with
    // (700.2: impl = CWeatherMgr+8, terrain at impl+0x10; old x86 was impl+8 and impl+4). 0 when it isn't known.
    static uint32_t regionGroupOf(uintptr_t mgr, uint32_t region) {
        if (g_getRegionGroupId == nullptr) {
            return 0;
        }

        __try {
            auto impl = *(uintptr_t*)(mgr + 8);
            auto terrain = impl ? *(void**)(impl + 0x10) : nullptr;

            return terrain ? g_getRegionGroupId(terrain, region) : 0;
        }
        __except (EXCEPTION_EXECUTE_HANDLER) {
            return 0;
        }
    }

    // The region the player is in now: 700.2 chain [[[world + 0x18] + 0x248] + 0x7C]
    // (verified in Pleione: e.g. FUN_180018fb3, and used at many sites; old x86 was
    // [[[world + 0xC] + 0x140] + 0x6C]). 0 when it isn't available.
    static uint32_t currentRegion() {
        __try {
            auto world = *g_worldBlock;
            auto a = world ? *(uintptr_t*)(world + 0x18) : 0;
            auto b = a ? *(uintptr_t*)(a + 0x248) : 0;

            return b ? *(uint32_t*)(b + 0x7C) : 0;
        }
        __except (EXCEPTION_EXECUTE_HANDLER) {
            return 0;
        }
    }

    // The moon gate rotation the game loaded (moongate_sequences in db/gate.xml): the server opens
    // the gate at Erinn 18:00 and closes it at 6:00, and each night leads to sequence[Erinn day %
    // size], the day being the one the night started on. Names are copied into `out`; returns how
    // many, or 0 when the game has no rotation.
    static const int MAX_MOONGATES = 64;
    static const int MOONGATE_NAME = 64;

    static int readMoongates(wchar_t (*out)[MOONGATE_NAME]) {
        __try {
            auto sequence = g_getMoongateSequence(g_gateMgr);

            if (sequence == nullptr) {
                return 0;
            }

            // An STLport vector of esl::CStringT: begin, end.
            auto begin = (const uintptr_t*)sequence[0];
            auto end = (const uintptr_t*)sequence[1];
            auto count = (int)(end - begin);

            if (begin == nullptr || count <= 0 || count > MAX_MOONGATES) {
                return 0;
            }

            for (int i = 0; i < count; ++i) {
                auto name = g_stringContent(&begin[i]);

                if (name == nullptr || wcsncmp(name, L"_moongate_", 10) != 0) {
                    return 0;
                }

                wcsncpy_s(out[i], MOONGATE_NAME, name, _TRUNCATE);
            }

            return count;
        }
        __except (EXCEPTION_EXECUTE_HANDLER) {
            return 0;
        }
    }

    // core::SWeatherTable: slot length (ms, +0), start (+8), vector<float> of slot weather (+10h:
    // begin +10h, end +18h, cap +20h -- x64 8-byte pointers; old x86 end was +14h).
    struct WeatherTable {
        uint64_t slot;
        uint64_t base;
        const float* values;
        uint32_t count;
    };

    static bool copyTable(const uint8_t* table, WeatherTable& out) {
        __try {
            out.slot = *(const uint64_t*)table;
            out.base = *(const uint64_t*)(table + 8);
            out.values = *(const float* const*)(table + 0x10);
            out.count = (uint32_t)(*(const float* const*)(table + 0x18) - out.values);
            return out.slot != 0 && out.values != nullptr && out.count != 0;
        }
        __except (EXCEPTION_EXECUTE_HANDLER) {
            return false;
        }
    }

    static bool findTable(uintptr_t mgr, const string& name, WeatherTable& out) {
        uintptr_t text[4]{};
        auto wide = widen(name);

        g_stringCtor(text, wide.c_str());
        auto table = g_findTable((void*)mgr, text);
        g_stringDtor(text);

        return table != nullptr && copyTable(table, out);
    }

    // Whether a table entry is one of the game's "session" entries. The table is made with
    // esl::CRandom, one draw per entry, and ESL's MT19937 counts down 624 but refills only after
    // the count passes 0: after the first refill each batch gives a 625th value, read from past
    // its 624 numbers (the generator's own position pointer, a memory address). So entry 1248 and
    // every 625th after it depend on where the game's memory landed: the same all game session,
    // but different after restarting the game, and for other players and the servers.
    static bool isSessionEntry(uint64_t entry) {
        return entry >= 1248 && (entry - 1248) % 625 == 0;
    }

    // IWeatherDesc::GetWeatherType: 0 clear, 1 cloudy, 2 rain, 3 thunderstorm.
    static char weatherType(float value) {
        if (value == 2.0f) {
            return '3';
        }

        if (value >= 1.9499f) {
            return '2';
        }

        return value >= 1.0f ? '1' : '0';
    }

    static uint64_t unixMilliseconds() {
        FILETIME ft{};
        GetSystemTimeAsFileTime(&ft);

        return ((((uint64_t)ft.dwHighDateTime << 32) | ft.dwLowDateTime) - 116444736000000000ull) / 10000;
    }

    static string loadPage() {
        HMODULE module{};

        if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
            (LPCWSTR)&loadPage, &module)) {
            return "";
        }

        auto resource = FindResourceW(module, L"MABI_TRACKERS_HTML", RT_RCDATA);
        auto data = resource ? LoadResource(module, resource) : nullptr;
        auto bytes = data ? (const char*)LockResource(data) : nullptr;

        return bytes ? string{ bytes, SizeofResource(module, resource) } : "";
    }

    // The game folder, where the page and its live file go.
    static wstring gameFolder() {
        wchar_t exe[MAX_PATH]{};
        GetModuleFileNameW(nullptr, exe, MAX_PATH);
        wstring path{ exe };

        return path.substr(0, path.find_last_of(L'\\') + 1);
    }

    MabiTrackers::MabiTrackers()
        : m_learned{},
        m_nextCheck{ 0 },
        m_status{},
        m_liveRegion{ 0 },
        m_liveWritten{ 0 },
        m_hasPage{ -1 }
    {
        g_mabiTrackers = this;
    }

    MabiTrackers::~MabiTrackers() {
        if (g_mabiTrackers == this) {
            g_mabiTrackers = nullptr;
        }
    }

    MabiTrackers* MabiTrackers::instance() {
        return g_mabiTrackers;
    }

    // Every few seconds: remember the server's weather for the region group the player is in, so
    // the page follows MabiPro if it assigns weather differently from the built-in list.
    void MabiTrackers::onFrame() {
        auto now = GetTickCount();

        if ((int32_t)(now - m_nextCheck) < 0) {
            return;
        }

        m_nextCheck = now + 5000;
        learnAssignments();

        if (auto mgr = findWeatherManager()) {
            updateLive(mgr);
        }
    }

    // The weather table a region group uses: what the server sent, or the built-in list. "" when it
    // has none (constant weather).
    string MabiTrackers::tableFor(uint32_t group) const {
        auto learned = m_learned.find(group);

        if (learned != m_learned.end()) {
            return learned->second == "-" ? "" : learned->second;
        }

        for (auto& g : KNOWN_GROUPS) {
            if (g.group == group) {
                return g.table;
            }
        }

        return "";
    }

    // Keeps MabiTrackersLive.js, next to the page, up to date with where the player is and the
    // game's clock, so an open page can move its "You're here" badge and keep its times right.
    // Written when the region changes, and once a minute so the page can tell the game is running.
    void MabiTrackers::updateLive(uintptr_t mgr) {
        if (m_hasPage < 0) {
            m_hasPage = GetFileAttributesW((gameFolder() + L"MabiTrackers.html").c_str()) != INVALID_FILE_ATTRIBUTES;
        }

        auto region = currentRegion();
        auto now = GetTickCount();

        if (m_hasPage == 0 || region == 0 || (region == m_liveRegion && now - m_liveWritten < 60000)) {
            return;
        }

        auto group = regionGroupOf(mgr, region);
        string text;
        try {
            json live{ { "region", region }, { "group", group }, { "table", tableFor(group) }, { "time", unixMilliseconds() } };

            // The game's clock at the same moment, so the page keeps its offset from the computer's
            // clock up to date (it uses the last one it got when the game isn't running).
            if (g_getGlobalTime != nullptr) {
                live["game"] = g_getGlobalTime();
            }
            text = "kananLive(" + live.dump(-1, ' ', false, json::error_handler_t::replace) + ");\n";
        }
        catch (const exception& e) {
            log("[MabiTrackers] Live tracker JSON error: %s", e.what());
            return;
        }

        FILE* f{};

        if (_wfopen_s(&f, (gameFolder() + L"MabiTrackersLive.js").c_str(), L"wb") == 0 && f != nullptr) {
            fwrite(text.data(), 1, text.size(), f);
            fclose(f);

            if (region != m_liveRegion) {
                log("[MabiTrackers] Live location: region %u, region group %u", region, group);
            }

            m_liveRegion = region;
            m_liveWritten = now;
        }
    }

    void MabiTrackers::learnAssignments() {
        auto mgr = findWeatherManager();

        if (mgr == 0) {
            return;
        }

        Assignment assignments[64]{};
        auto count = readAssignments(mgr, assignments, 64);

        for (int i = 0; i < count; ++i) {
            auto& a = assignments[i];
            auto known = m_learned.find(a.group);

            if (known == m_learned.end() || known->second != a.table) {
                log("[MabiTrackers] Region group %u uses weather %s", a.group, a.table);
                m_learned[a.group] = a.table;
            }
        }
    }

    bool MabiTrackers::weatherHere(WeatherNow& out, wstring& error) {
        auto mgr = findWeatherManager();

        if (mgr == 0) {
            error = L"The game's weather isn't available yet. Try again once you're in the game.";
            return false;
        }

        learnAssignments();

        auto region = currentRegion();
        auto group = region ? regionGroupOf(mgr, region) : 0;
        auto name = group ? tableFor(group) : "";
        WeatherTable table{};

        if (name.empty()) {
            error = L"There's no weather cycle where you are. The Erinn Tracker (.tracker) has every region's weather.";
            return false;
        }

        if (!findTable(mgr, name, table)) {
            error = L"The game has no weather for where you are.";
            return false;
        }

        out.place.clear();

        for (auto& g : KNOWN_GROUPS) {
            if (g.group == group) {
                auto names = splitNames(g.names);

                for (size_t i = 0; i < names.size(); ++i) {
                    out.place += (i == 0 ? L"" : i + 1 == names.size() ? L" and " : L", ") + widen(names[i]);
                }
            }
        }

        // Slot k (starting base + k * slot) shows values[k + 1], as in open().
        auto now = g_getGlobalTime();
        auto typeOf = [&](int64_t k) { return weatherType(table.values[(uint64_t)(k + 1) % table.count]) - '0'; };
        auto unsure = [&](int64_t k) { return isSessionEntry((uint64_t)(k + 1) % table.count); };
        auto current = (int64_t)((now - table.base) / table.slot);
        auto limit = current + SLOTS_AFTER;
        auto k = current;

        out.now = typeOf(current);
        out.mayDiffer = false;

        for (; k < limit && typeOf(k) == out.now; ++k) {
            out.mayDiffer |= unsure(k);
        }

        auto nextStart = k;
        out.next = typeOf(nextStart);

        for (; k < limit && typeOf(k) == out.next; ++k) {
            out.mayDiffer |= unsure(k);
        }

        out.untilNext = table.base + (uint64_t)nextStart * table.slot - now;
        out.nextLength = (uint64_t)(k - nextStart) * table.slot;

        if (nextStart >= limit) {
            error = L"The weather here doesn't change in the next 14 days.";
            return false;
        }

        return true;
    }

    bool MabiTrackers::open(wstring& error) {
        auto mgr = findWeatherManager();

        if (mgr == 0) {
            error = L"The game's weather isn't available yet. Try again once you're in the game.";
            return false;
        }

        learnAssignments();

        // Which table each region group uses: the built-in list, corrected by what the server sent.
        map<uint32_t, string> groupTable;

        for (auto& g : KNOWN_GROUPS) {
            groupTable[g.group] = g.table;
        }

        for (auto& [group, table] : m_learned) {
            groupTable[group] = table;
        }

        // Where the player is: their character's region, and the game's region group for it. (The
        // weather manager keeps every group the server has sent weather for, not just this one.)
        set<uint32_t> hereGroups;
        auto region = currentRegion();
        auto group = region ? regionGroupOf(mgr, region) : 0;

        log("[MabiTrackers] You're in region %u, region group %u", region, group);

        if (group != 0) {
            hereGroups.insert(group);
        }

        auto now = g_getGlobalTime();
        auto unixNow = unixMilliseconds();

        json data;
        data["version"] = 1;
        data["generated"] = unixNow;
        data["offset"] = (int64_t)(now - unixNow);

        json tables = json::object();
        json places = json::array();
        set<string> tableNames;

        for (auto& [group, table] : groupTable) {
            if (table != "-") {
                tableNames.insert(table);
            }
        }

        for (auto& name : tableNames) {
            WeatherTable table{};

            if (!findTable(mgr, name, table)) {
                log("[MabiTrackers] The game has no weather table %s", name.c_str());
                continue;
            }

            // The whole table, which the game goes round and round: slot k (starting base + k * slot)
            // shows entry (k + 1) % count, so with all of it the page has the weather for any date,
            // offline. The first minute of each slot fades in from the previous weather.
            string weather;
            json unsure = json::array();

            weather.reserve(table.count);

            for (uint64_t entry = 0; entry < table.count; ++entry) {
                weather += weatherType(table.values[entry]);

                if (isSessionEntry(entry)) {
                    unsure.push_back(entry);
                }
            }

            tables[name] = { { "base", table.base }, { "slot", table.slot }, { "weather", weather }, { "unsure", unsure } };
        }

        // One place per table, named after its region groups, in the built-in order.
        vector<string> order;

        for (auto& g : KNOWN_GROUPS) {
            auto table = groupTable[g.group];

            if (table != "-" && find(order.begin(), order.end(), table) == order.end()) {
                order.push_back(table);
            }
        }

        for (auto& [group, table] : groupTable) {
            if (table != "-" && find(order.begin(), order.end(), table) == order.end()) {
                order.push_back(table);
            }
        }

        for (auto& table : order) {
            if (tables.find(table) == tables.end()) {
                continue;
            }

            vector<string> names, also;
            bool isHere = false;

            for (auto& g : KNOWN_GROUPS) {
                if (groupTable[g.group] != table) {
                    continue;
                }

                for (auto& name : splitNames(g.names)) {
                    auto& list = g.minor ? also : names;

                    if (find(list.begin(), list.end(), name) == list.end()) {
                        list.push_back(name);
                    }
                }
            }

            // Region groups the server gave weather that the built-in list doesn't know.
            for (auto& [group, groupTableName] : groupTable) {
                auto known = find_if(begin(KNOWN_GROUPS), end(KNOWN_GROUPS), [&](const KnownGroup& g) { return g.group == group; });

                if (groupTableName == table && known == end(KNOWN_GROUPS)) {
                    names.push_back("Region group " + to_string(group));
                }
            }

            for (auto group : hereGroups) {
                isHere |= groupTable[group] == table;
            }

            if (names.empty()) {
                names = also;
                also.clear();
            }

            places.push_back({ { "table", table }, { "names", names }, { "also", also }, { "here", isHere } });
        }

        data["tables"] = tables;
        data["places"] = places;

        // The moon gate rotation, when the game has one (the page has gate.xml's as a fallback).
        auto moongates = json::array();

        if (g_gateMgr != nullptr && g_getMoongateSequence != nullptr) {
            static wchar_t names[MAX_MOONGATES][MOONGATE_NAME];
            auto count = readMoongates(names);

            for (int i = 0; i < count; ++i) {
                moongates.push_back(narrow(names[i]));
            }

            log("[MabiTrackers] Moon gate rotation: %d gates", count);
        }

        data["moongates"] = moongates;

        auto page = loadPage();
        auto at = page.find(PAGE_PLACEHOLDER);

        if (at == string::npos) {
            error = L"Kanan's tracker page is missing.";
            return false;
        }

        try {
            page.replace(at, strlen(PAGE_PLACEHOLDER), data.dump(-1, ' ', false, json::error_handler_t::replace));
        }
        catch (const exception& e) {
            log("[MabiTrackers] Tracker JSON error: %s", e.what());
            error = L"Couldn't serialize tracker data.";
            return false;
        }

        auto path = gameFolder() + L"MabiTrackers.html";

        FILE* f{};

        if (_wfopen_s(&f, path.c_str(), L"wb") != 0 || f == nullptr) {
            error = L"Can't write " + path;
            return false;
        }

        fwrite(page.data(), 1, page.size(), f);
        fclose(f);

        // The page's names before it became MabiTrackers.
        DeleteFileW((gameFolder() + L"kananWeather.html").c_str());
        DeleteFileW((gameFolder() + L"kananWeatherLive.js").c_str());

        // The page follows the player from now on: write where they are right away.
        m_hasPage = 1;
        m_liveRegion = 0;
        updateLive(mgr);

        // Through Explorer, so the browser doesn't start with the game's administrator rights.
        auto quoted = L"\"" + path + L"\"";
        auto result = (intptr_t)ShellExecuteW(nullptr, L"open", L"explorer.exe", quoted.c_str(), nullptr, SW_SHOWNORMAL);

        log("[MabiTrackers] Wrote %S (%zu tables, %zu places), opening it: %d", path.c_str(), tables.size(), places.size(), (int)result);

        if (result <= 32) {
            error = L"Couldn't open " + path;
            return false;
        }

        return true;
    }

    void MabiTrackers::onUI() {
        if (ImGui::TreeNode("Erinn Tracker")) {
            ImGui::TextWrapped(
                "A page with the weather forecast for every region, with countdowns to clear skies, clouds, rain and "
                "thunderstorms, where the moon gates lead each night, today's shadow missions in Taillteann and Tara, "
                "and the schedules of the NPCs that come and go: Price, Rua, Fleta and Tarlach. "
                "It opens in your browser; you can also type .tracker in chat (with Chat Commands on). "
                "Leave it open while you play and it shows where you are."
            );
            ImGui::Spacing();

            if (ImGui::Button("Open Erinn Tracker")) {
                wstring error;
                m_status = open(error) ? "Opened in your browser." : narrow(error);
            }

            if (!m_status.empty()) {
                ImGui::TextWrapped("%s", m_status.c_str());
            }

            ImGui::TreePop();
        }
    }

    // Learned assignments as "group:table,group:table".
    void MabiTrackers::onConfigLoad(const Config& cfg) {
        m_learned.clear();

        // Before the rename it was WeatherTracker.Groups.
        auto saved = cfg.get("MabiTrackers.Groups");
        stringstream ss{ saved ? *saved : cfg.get("WeatherTracker.Groups").value_or("") };
        string item;

        while (getline(ss, item, ',')) {
            auto colon = item.find(':');

            if (colon == string::npos) {
                continue;
            }

            try {
                m_learned[(uint32_t)stoul(item.substr(0, colon))] = item.substr(colon + 1);
            }
            catch (...) {
            }
        }
    }

    void MabiTrackers::onConfigSave(Config& cfg) {
        string text;

        for (auto& [group, table] : m_learned) {
            if (!text.empty()) {
                text += ',';
            }

            text += to_string(group) + ':' + table;
        }

        cfg.set("MabiTrackers.Groups", text);
    }
}

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <vector>

#include <Windows.h>
#include <imgui.h>

#include "GroundDrawing.hpp"
#include "ItemTooltip.hpp"
#include "Kanan.hpp"
#include "Log.hpp"
#include "MabiPacket.h"
#include "ReturnCouponTracker.hpp"

using namespace std;
using nlohmann::json;

namespace kanan {
    namespace {
        // Return Coupon & Housing Flyer item DB class IDs (verified in db/itemdb.xml and GameSystemD.dll).
        constexpr uint32_t housingFlyerClassId        = 81201; // Flyer (warps to a player's house)
        constexpr uint32_t housingReturnCouponClassId = 81202; // From Flyer (81201) / Magic House Key (81200)
        constexpr uint32_t helpReturnCouponClassId    = 70504; // From Help Request Note (70503)

        constexpr unsigned long kOpInvCreateItem       = 0x59E0;
        constexpr unsigned long kOpInvDestroyItem      = 0x59E1;
        constexpr unsigned long kOpRemoveItemRequest   = 0x59E2;
        constexpr unsigned long kOpBundleRemoveRequest = 0x59E3;
        constexpr unsigned long kOpBankCreateItem      = 0x7220;
        constexpr unsigned long kOpBankDestroyItem     = 0x7221;
        constexpr unsigned long kOpIssueFlyerReply     = 0xA864;
        constexpr unsigned long kOpViewFlyerRequest    = 0xA865;
        constexpr unsigned long kOpViewFlyerReply      = 0xA866;

        // Verified ICharacter::GetInventory() vtable byte offset (Standard/Pleione).
        constexpr uintptr_t kCharGetInvSlot = 0x54;

        // Silent background flyer prober pacing & timeout constants (ms).
        constexpr uint32_t kScanIntervalMs      = 1500;
        constexpr uint32_t kProbePacingMs       = 200;
        constexpr uint32_t kProbeTimeoutMs      = 3500;
        constexpr uint32_t kTimedOutSuppressMs  = 12000;
        constexpr uint32_t kUserViewExpireMs    = 6000;
        constexpr uint32_t kFailedRetryMs       = 60000;
        constexpr uint32_t kTimeoutRetryMs      = 15000;
        constexpr uint32_t kCacheSaveDebounceMs = 1000;
        constexpr uint32_t kDestroyIntentMs     = 10000;
        constexpr uint32_t kTransferGraceMs     = 2000;

        struct EslString {
            void* data;
        };

        using StringDefaultCtorFn = EslString*(__thiscall*)(EslString* self);
        using StringFromTextFn = EslString*(__thiscall*)(EslString* self, const wchar_t* text);
        using StringFreeFn = void(__thiscall*)(EslString* self);
        using StringContentFn = const wchar_t*(__thiscall*)(const void* self);
        using FileLoadFn = const uint8_t*(__thiscall*)(uintptr_t fs, const EslString* path, uint32_t* size, void* desc);
        using FileFreeFn = void(__thiscall*)(uintptr_t fs, const uint8_t* data);

        using ObjectGetIdFn = uint64_t(__thiscall*)(const void* obj);
        using ObjectGetDataFn = const void*(__thiscall*)(const void* obj);
        using MetaGetStringFn = bool(__thiscall*)(const void* meta, const EslString* key, EslString* outVal);
        using MetaGetU32Fn = bool(__thiscall*)(const void* meta, const EslString* key, uint32_t* outVal);

        using GetPtrFn = void*(__thiscall*)(void* obj);
        using InvDoesHaveItemFn = uint32_t(__thiscall*)(const void* inv, uint64_t itemId);
        using InvFindPocketFn = const void*(__thiscall*)(const void* inv, uint32_t pocketId);
        using PocketGetItemNumberFn = uint32_t(__thiscall*)(const void* pocket);
        using PocketGetItemListFn = uint32_t(__thiscall*)(const void* pocket, uint64_t* outIds);
        using FindItemFn = void*(__cdecl*)(uint64_t itemId);

        using ItemGetClassIdFn = uint32_t(__thiscall*)(const void* item);
        using ItemGetExtraValueFn = uint32_t(__thiscall*)(const void* item);
        using ItemGetBindingTargetFn = EslString*(__thiscall*)(const void* item, EslString* out);
        using TerrainGetRegionNameFn = EslString*(__thiscall*)(const void* terrain, EslString* out, uint32_t regionId);

        struct GameFns {
            bool loaded{ false };

            StringDefaultCtorFn stringDefaultCtor{ nullptr };
            StringFromTextFn stringFromText{ nullptr };
            StringFreeFn stringFree{ nullptr };
            StringContentFn stringContent{ nullptr };
            uintptr_t fileSystem{ 0 };
            FileLoadFn fileLoad{ nullptr };
            FileFreeFn fileFree{ nullptr };

            ObjectGetIdFn objectGetId{ nullptr };
            ObjectGetDataFn objectGetData{ nullptr };
            MetaGetStringFn metaGetString{ nullptr };
            MetaGetU32Fn metaGetU32{ nullptr };

            InvDoesHaveItemFn invDoesHaveItem{ nullptr };
            InvFindPocketFn invFindPocket{ nullptr };
            PocketGetItemNumberFn pocketGetItemNumber{ nullptr };
            PocketGetItemListFn pocketGetItemList{ nullptr };
            FindItemFn stdapiFindItem{ nullptr };

            ItemGetClassIdFn itemGetClassId{ nullptr };
            ItemGetExtraValueFn itemGetExtraValue{ nullptr };
            ItemGetBindingTargetFn itemGetBindingTarget{ nullptr };
            void** terrainPtr{ nullptr };
            TerrainGetRegionNameFn terrainGetRegionName{ nullptr };
        };

        GameFns g_fns{};
        ReturnCouponTracker* g_instance{ nullptr };

        static bool isReturnCouponClass(uint32_t classId) {
            return classId == housingReturnCouponClassId || classId == helpReturnCouponClassId;
        }

        static bool isFlyerClass(uint32_t classId) {
            return classId == housingFlyerClassId;
        }

        static string wideToUtf8(const wchar_t* wstr) {
            if (wstr == nullptr || wstr[0] == L'\0') {
                return {};
            }

            auto needed = WideCharToMultiByte(CP_UTF8, 0, wstr, -1, nullptr, 0, nullptr, nullptr);
            if (needed <= 1) {
                return {};
            }

            string out((size_t)needed - 1, '\0');
            WideCharToMultiByte(CP_UTF8, 0, wstr, -1, out.data(), needed, nullptr, nullptr);
            return out;
        }

        static wstring utf8ToWide(const string& str) {
            if (str.empty()) {
                return {};
            }

            auto needed = MultiByteToWideChar(CP_UTF8, 0, str.c_str(), -1, nullptr, 0);
            if (needed <= 1) {
                return {};
            }

            wstring out((size_t)needed - 1, L'\0');
            MultiByteToWideChar(CP_UTF8, 0, str.c_str(), -1, out.data(), needed);
            return out;
        }

        static bool isAsciiOnly(const string& s) {
            for (unsigned char c : s) {
                if (c >= 0x80) return false;
            }
            return true;
        }

        // English overrides for untranslated Korean or overly generic region names in db/minimapinfo.xml.
        static const char* overrideRegionName(uint32_t regionId) {
            switch (regionId) {
            case 77:    return "Battle Event Field";
            case 97:    return "Paladin vs Dark Knight Arena";
            case 98:    return "Paladin vs Dark Knight Arena Lobby";
            case 99:    return "Paladin vs Dark Knight Waiting Room";
            case 200:   return "Dugald Aisle Residential Area";
            case 201:   return "Dugald Aisle Castle";
            case 202:   return "Sen Mag Residential Area";
            case 203:   return "Sen Mag Castle";
            case 214:   return "Abb Neagh Residential Area";
            case 215:   return "Abb Neagh Castle";
            case 501:   return "Avon";
            case 600:   return "Nekojima Island";
            case 1001:  return "Christmas Event Field";
            case 1005:  return "Event Arena";
            case 1006:  return "Event Arena Lobby 1";
            case 1007:  return "Event Arena Lobby 2";
            case 1011:  return "Imp's Dream Event";
            case 60203: return "Cuilin Castle";
            case 60204: return "Cuilin Residential Area";
            default:    return nullptr;
            }
        }

        static string trimCopy(string s) {
            auto notSpace = [](unsigned char c) { return !isspace(c); };
            s.erase(s.begin(), find_if(s.begin(), s.end(), notSpace));
            s.erase(find_if(s.rbegin(), s.rend(), notSpace).base(), s.end());
            return s;
        }

        static bool extractXmlAttr(const char* tagStart, const char* tagEnd, const char* attrName, string& outVal) {
            const size_t nameLen = strlen(attrName);
            const char* p = tagStart;

            while (p < tagEnd) {
                const char* hit = nullptr;
                for (const char* q = p; q + nameLen < tagEnd; ++q) {
                    if (q > tagStart && !isspace((unsigned char)q[-1])) {
                        continue;
                    }
                    bool eq = true;
                    for (size_t k = 0; k < nameLen; ++k) {
                        if (tolower((unsigned char)q[k]) != tolower((unsigned char)attrName[k])) {
                            eq = false;
                            break;
                        }
                    }
                    if (eq) {
                        hit = q + nameLen;
                        break;
                    }
                }

                if (hit == nullptr) {
                    return false;
                }

                while (hit < tagEnd && isspace((unsigned char)*hit)) ++hit;
                if (hit >= tagEnd || *hit != '=') {
                    p = hit;
                    continue;
                }
                ++hit;
                while (hit < tagEnd && isspace((unsigned char)*hit)) ++hit;
                if (hit >= tagEnd || (*hit != '"' && *hit != '\'')) {
                    p = hit;
                    continue;
                }

                char quote = *hit++;
                const char* valStart = hit;
                while (hit < tagEnd && *hit != quote) ++hit;
                outVal.assign(valStart, hit);
                return true;
            }

            return false;
        }

        // ---- SEH-protected game memory helpers (no C++ objects with destructors) ----

        static const wchar_t* readEslStringSafe(const void* eslStringPtr) {
            if (eslStringPtr == nullptr || g_fns.stringContent == nullptr) {
                return nullptr;
            }

            __try {
                return g_fns.stringContent(eslStringPtr);
            }
            __except (EXCEPTION_EXECUTE_HANDLER) {
                return nullptr;
            }
        }

        static bool readGameFileRaw(const wchar_t* path, const uint8_t*& outPtr, uint32_t& outSize) {
            outPtr = nullptr;
            outSize = 0;

            if (g_fns.fileSystem == 0 || g_fns.fileLoad == nullptr ||
                g_fns.stringFromText == nullptr || g_fns.stringFree == nullptr)
            {
                return false;
            }

            EslString eslPath{};

            __try {
                g_fns.stringFromText(&eslPath, path);
                outPtr = g_fns.fileLoad(g_fns.fileSystem, &eslPath, &outSize, nullptr);
                g_fns.stringFree(&eslPath);
                return outPtr != nullptr && outSize > 0;
            }
            __except (EXCEPTION_EXECUTE_HANDLER) {
                return false;
            }
        }

        static void freeGameFileRaw(const uint8_t* ptr) {
            if (ptr == nullptr || g_fns.fileSystem == 0 || g_fns.fileFree == nullptr) {
                return;
            }

            __try {
                g_fns.fileFree(g_fns.fileSystem, ptr);
            }
            __except (EXCEPTION_EXECUTE_HANDLER) {
            }
        }

        static uint32_t readItemClassIdSafe(const void* item) {
            if (item == nullptr || g_fns.itemGetClassId == nullptr) {
                return 0;
            }

            __try {
                return g_fns.itemGetClassId(item);
            }
            __except (EXCEPTION_EXECUTE_HANDLER) {
                return 0;
            }
        }

        static uint32_t readItemExtraValueSafe(const void* item) {
            if (item == nullptr || g_fns.itemGetExtraValue == nullptr) {
                return 0;
            }

            __try {
                return g_fns.itemGetExtraValue(item);
            }
            __except (EXCEPTION_EXECUTE_HANDLER) {
                return 0;
            }
        }

        static uint64_t readItemObjectIdSafe(const void* item) {
            if (item == nullptr || g_fns.objectGetId == nullptr) {
                return 0;
            }

            __try {
                return g_fns.objectGetId(item);
            }
            __except (EXCEPTION_EXECUTE_HANDLER) {
                return 0;
            }
        }

        static void* getCharacterInventorySafe(void* character) {
            if (character == nullptr) {
                return nullptr;
            }

            __try {
                auto vtable = *(uintptr_t**)character;
                if (vtable == nullptr) {
                    return nullptr;
                }
                auto getInv = (GetPtrFn)vtable[kCharGetInvSlot / 4];
                return getInv != nullptr ? getInv(character) : nullptr;
            }
            __except (EXCEPTION_EXECUTE_HANDLER) {
                return nullptr;
            }
        }

        static uint32_t doesInvHaveItemSafe(const void* inv, uint64_t itemId) {
            if (inv == nullptr || itemId == 0 || g_fns.invDoesHaveItem == nullptr) {
                return 0;
            }

            __try {
                return g_fns.invDoesHaveItem(inv, itemId);
            }
            __except (EXCEPTION_EXECUTE_HANDLER) {
                return 0;
            }
        }

        static const void* findPocketSafe(const void* inv, uint32_t pocketId) {
            if (inv == nullptr || g_fns.invFindPocket == nullptr) {
                return nullptr;
            }

            __try {
                return g_fns.invFindPocket(inv, pocketId);
            }
            __except (EXCEPTION_EXECUTE_HANDLER) {
                return nullptr;
            }
        }

        static uint32_t getPocketItemCountSafe(const void* pocket) {
            if (pocket == nullptr || g_fns.pocketGetItemNumber == nullptr) {
                return 0;
            }

            __try {
                return g_fns.pocketGetItemNumber(pocket);
            }
            __except (EXCEPTION_EXECUTE_HANDLER) {
                return 0;
            }
        }

        static uint32_t readPocketItemIdsSafe(const void* pocket, uint64_t* outBuf, uint32_t capacity) {
            if (pocket == nullptr || outBuf == nullptr || capacity == 0 ||
                g_fns.pocketGetItemNumber == nullptr || g_fns.pocketGetItemList == nullptr)
            {
                return 0;
            }

            __try {
                uint32_t count = g_fns.pocketGetItemNumber(pocket);
                if (count == 0 || count > capacity) {
                    return 0;
                }
                return g_fns.pocketGetItemList(pocket, outBuf);
            }
            __except (EXCEPTION_EXECUTE_HANDLER) {
                return 0;
            }
        }

        static void* findItemByIdSafe(uint64_t itemId) {
            if (itemId == 0 || g_fns.stdapiFindItem == nullptr) {
                return nullptr;
            }

            __try {
                return g_fns.stdapiFindItem(itemId);
            }
            __except (EXCEPTION_EXECUTE_HANDLER) {
                return nullptr;
            }
        }

        static bool readItemMetaStringSafe(const void* item, const wchar_t* keyText, wchar_t* outBuf, size_t bufChars) {
            if (outBuf != nullptr && bufChars > 0) {
                outBuf[0] = L'\0';
            }

            if (item == nullptr || keyText == nullptr || outBuf == nullptr || bufChars < 2 ||
                g_fns.objectGetData == nullptr || g_fns.metaGetString == nullptr ||
                g_fns.stringFromText == nullptr || g_fns.stringDefaultCtor == nullptr || g_fns.stringFree == nullptr)
            {
                return false;
            }

            EslString key{};
            EslString val{};
            bool ok = false;

            __try {
                const void* meta = g_fns.objectGetData(item);
                if (meta != nullptr) {
                    g_fns.stringFromText(&key, keyText);
                    g_fns.stringDefaultCtor(&val);
                    if (g_fns.metaGetString(meta, &key, &val)) {
                        auto content = readEslStringSafe(&val);
                        if (content != nullptr && content[0] != L'\0') {
                            wcsncpy_s(outBuf, bufChars, content, _TRUNCATE);
                            ok = true;
                        }
                    }
                    g_fns.stringFree(&val);
                    g_fns.stringFree(&key);
                }
            }
            __except (EXCEPTION_EXECUTE_HANDLER) {
                ok = false;
            }

            return ok;
        }

        static uint32_t readItemMetaU32Safe(const void* item, const wchar_t* keyText) {
            if (item == nullptr || keyText == nullptr ||
                g_fns.objectGetData == nullptr || g_fns.metaGetU32 == nullptr ||
                g_fns.stringFromText == nullptr || g_fns.stringFree == nullptr)
            {
                return 0;
            }

            EslString key{};
            uint32_t outVal = 0;

            __try {
                const void* meta = g_fns.objectGetData(item);
                if (meta != nullptr) {
                    g_fns.stringFromText(&key, keyText);
                    if (!g_fns.metaGetU32(meta, &key, &outVal)) {
                        outVal = 0;
                    }
                    g_fns.stringFree(&key);
                }
            }
            __except (EXCEPTION_EXECUTE_HANDLER) {
                outVal = 0;
            }

            return outVal;
        }

        static bool readItemBindingTargetSafe(const void* item, wchar_t* outBuf, size_t bufChars) {
            if (outBuf != nullptr && bufChars > 0) {
                outBuf[0] = L'\0';
            }

            if (item == nullptr || outBuf == nullptr || bufChars < 2 ||
                g_fns.itemGetBindingTarget == nullptr || g_fns.stringFree == nullptr)
            {
                return false;
            }

            EslString str{};
            bool ok = false;

            __try {
                g_fns.itemGetBindingTarget(item, &str);
                auto content = readEslStringSafe(&str);
                if (content != nullptr && content[0] != L'\0') {
                    wcsncpy_s(outBuf, bufChars, content, _TRUNCATE);
                    ok = true;
                }
                g_fns.stringFree(&str);
            }
            __except (EXCEPTION_EXECUTE_HANDLER) {
                ok = false;
            }

            return ok;
        }

        static bool readTerrainRegionNameSafe(uint32_t regionId, wchar_t* outBuf, size_t bufChars) {
            if (outBuf != nullptr && bufChars > 0) {
                outBuf[0] = L'\0';
            }

            if (regionId == 0 || outBuf == nullptr || bufChars < 2 ||
                g_fns.terrainPtr == nullptr || g_fns.terrainGetRegionName == nullptr ||
                g_fns.stringFree == nullptr)
            {
                return false;
            }

            EslString str{};
            bool ok = false;

            __try {
                void* terrain = *g_fns.terrainPtr;
                if (terrain != nullptr) {
                    g_fns.terrainGetRegionName(terrain, &str, regionId);
                    auto content = readEslStringSafe(&str);
                    if (content != nullptr && content[0] != L'\0') {
                        wcsncpy_s(outBuf, bufChars, content, _TRUNCATE);
                        ok = true;
                    }
                    g_fns.stringFree(&str);
                }
            }
            __except (EXCEPTION_EXECUTE_HANDLER) {
                ok = false;
            }

            return ok;
        }

        // Parses server BindingTarget strings: "pos@<regionId>,<x>,<y>" or "pos@<regionId>/<x>/<y>".
        static bool parsePosTarget(const wchar_t* target, uint32_t& outRegion, int32_t& outX, int32_t& outY) {
            if (target == nullptr || _wcsnicmp(target, L"pos@", 4) != 0) {
                return false;
            }

            const wchar_t* p = target + 4;
            wchar_t* end1 = nullptr;
            unsigned long region = wcstoul(p, &end1, 10);
            if (end1 == p || region == 0 || (*end1 != L',' && *end1 != L'/')) {
                return false;
            }

            p = end1 + 1;
            wchar_t* end2 = nullptr;
            long x = wcstol(p, &end2, 10);
            if (end2 == p || (*end2 != L',' && *end2 != L'/')) {
                return false;
            }

            p = end2 + 1;
            wchar_t* end3 = nullptr;
            long y = wcstol(p, &end3, 10);
            if (end3 == p) {
                return false;
            }

            outRegion = (uint32_t)region;
            outX = (int32_t)x;
            outY = (int32_t)y;
            return true;
        }

        static string decodeGameTextFile(const uint8_t* raw, uint32_t rawSize) {
            if (raw == nullptr || rawSize == 0) {
                return {};
            }

            if (rawSize >= 2 && raw[0] == 0xFF && raw[1] == 0xFE) {
                auto wlen = (int)((rawSize - 2) / 2);
                auto needed = WideCharToMultiByte(CP_UTF8, 0, (const wchar_t*)(raw + 2), wlen, nullptr, 0, nullptr, nullptr);
                if (needed > 0) {
                    string out((size_t)needed, '\0');
                    WideCharToMultiByte(CP_UTF8, 0, (const wchar_t*)(raw + 2), wlen, out.data(), needed, nullptr, nullptr);
                    return out;
                }
                return {};
            }

            size_t offset = (rawSize >= 3 && raw[0] == 0xEF && raw[1] == 0xBB && raw[2] == 0xBF) ? 3 : 0;
            return string((const char*)(raw + offset), rawSize - offset);
        }

        // Zero-allocation, bounds-checked wire reader for a single T_LONG element at targetIndex.
        static bool readPacketU64At(const unsigned char* buf, int size, int targetIndex, uint64_t& outVal) {
            outVal = 0;
            if (buf == nullptr || size <= (int)sizeof(MABI_PACKET) || targetIndex < 0) {
                return false;
            }

            int pos = (int)sizeof(MABI_PACKET);
            auto readVarInt = [&](uint32_t& val) -> bool {
                val = 0;
                int shift = 0;
                while (pos < size) {
                    const unsigned char b = buf[pos++];
                    val |= (uint32_t)(b & 0x7Fu) << shift;
                    if ((b & 0x80u) == 0) {
                        return true;
                    }
                    shift += 7;
                    if (shift >= 35) {
                        return false;
                    }
                }
                return false;
            };

            uint32_t dataLen = 0;
            uint32_t dataCount = 0;
            if (!readVarInt(dataLen) || !readVarInt(dataCount) || pos >= size) {
                return false;
            }
            ++pos; // 1-byte header flag before element stream.
            (void)dataLen;

            if ((uint32_t)targetIndex >= dataCount) {
                return false;
            }

            for (int i = 0; i <= targetIndex; ++i) {
                if (pos >= size) {
                    return false;
                }
                const unsigned char type = buf[pos++];
                if (i == targetIndex) {
                    if (type != T_LONG || pos + 8 > size) {
                        return false;
                    }
                    __int64 raw = 0;
                    memcpy(&raw, buf + pos, 8);
                    outVal = (uint64_t)ntohq(raw);
                    return true;
                }

                switch (type) {
                case T_BYTE:
                    pos += 1;
                    break;
                case T_SHORT:
                    pos += 2;
                    break;
                case T_INT:
                case T_FLOAT:
                    pos += 4;
                    break;
                case T_LONG:
                    pos += 8;
                    break;
                case T_STRING:
                case T_BIN: {
                    if (pos + 2 > size) {
                        return false;
                    }
                    const uint16_t len = (uint16_t)(((unsigned int)buf[pos] << 8) | (unsigned int)buf[pos + 1]);
                    pos += 2 + (int)len;
                    break;
                }
                default:
                    return false;
                }

                if (pos > size) {
                    return false;
                }
            }

            return false;
        }
    }

    ReturnCouponTracker::ReturnCouponTracker() {
        m_isEnabled = false;
        m_hasSend = true;
        m_hasRecv = true;
        m_op.push_back(kOpInvCreateItem);
        m_op.push_back(kOpInvDestroyItem);
        m_op.push_back(kOpRemoveItemRequest);
        m_op.push_back(kOpBundleRemoveRequest);
        m_op.push_back(kOpBankCreateItem);
        m_op.push_back(kOpBankDestroyItem);
        m_op.push_back(kOpIssueFlyerReply);
        m_op.push_back(kOpViewFlyerRequest);
        m_op.push_back(kOpViewFlyerReply);

        g_instance = this;
        ItemTooltip::add([](void* item) {
            return g_instance != nullptr ? g_instance->describe(item) : wstring{};
        });
    }

    ReturnCouponTracker::~ReturnCouponTracker() {
        saveFlyerCache();
        g_instance = nullptr;
    }

    string ReturnCouponTracker::flyerCachePath() const {
        if (g_kanan == nullptr) {
            return {};
        }

        auto base = g_kanan->getPath();
        if (base.empty()) {
            return {};
        }

        return base + "\\KananFlyers.json";
    }

    void ReturnCouponTracker::loadFlyerCache() {
        if (m_cacheLoaded) {
            return;
        }

        auto path = flyerCachePath();
        if (path.empty()) {
            return;
        }
        m_cacheLoaded = true;

        ifstream in(path, ios::binary);
        if (!in.is_open()) {
            return;
        }

        try {
            json root;
            in >> root;
            if (!root.is_object() || root.count("flyers") == 0 || !root["flyers"].is_object()) {
                return;
            }

            lock_guard<mutex> lk(m_flyerMutex);
            size_t loadedCount = 0;
            const auto& flyers = root["flyers"];
            for (auto it = flyers.begin(); it != flyers.end(); ++it) {
                if (!it.value().is_object()) {
                    continue;
                }
                uint64_t itemId = strtoull(it.key().c_str(), nullptr, 10);
                if (itemId == 0) {
                    continue;
                }

                const auto& v = it.value();
                FlyerInfo info{};
                if (v.count("ownerName") != 0 && v["ownerName"].is_string()) info.ownerName = v["ownerName"].get<string>();
                if (v.count("shopName") != 0 && v["shopName"].is_string()) info.shopName = v["shopName"].get<string>();
                if (v.count("areaName") != 0 && v["areaName"].is_string()) info.areaName = v["areaName"].get<string>();
                if (v.count("regionId") != 0 && v["regionId"].is_number_unsigned()) info.regionId = v["regionId"].get<uint32_t>();

                if (info.ownerName.empty() && info.regionId == 0 && info.areaName.empty()) {
                    continue;
                }

                m_flyerByItemId[itemId] = info;
                if (!info.ownerName.empty()) {
                    m_flyerByOwner[info.ownerName] = info;
                }
                ++loadedCount;
            }

            if (loadedCount > 0) {
                log("[ReturnCouponTracker] Loaded %u cached flyer(s) from KananFlyers.json", (unsigned)loadedCount);
            }
        }
        catch (const exception& e) {
            log("[ReturnCouponTracker] Failed to load KananFlyers.json: %s", e.what());
        }
    }

    void ReturnCouponTracker::saveFlyerCache() {
        auto path = flyerCachePath();
        if (path.empty()) {
            return;
        }

        unordered_map<uint64_t, FlyerInfo> snapshot;
        {
            lock_guard<mutex> lk(m_flyerMutex);
            if (!m_cacheDirty) {
                return;
            }
            snapshot = m_flyerByItemId;
            m_cacheDirty = false;
            m_lastSaveTick = GetTickCount();
        }

        try {
            json flyers = json::object();
            for (const auto& kv : snapshot) {
                flyers[to_string(kv.first)] = {
                    { "ownerName", kv.second.ownerName },
                    { "shopName", kv.second.shopName },
                    { "areaName", kv.second.areaName },
                    { "regionId", kv.second.regionId },
                };
            }

            json root = {
                { "version", 1 },
                { "flyers", move(flyers) },
            };

            string dumped = root.dump(2, ' ', false, json::error_handler_t::replace);
            ofstream out(path, ios::binary | ios::trunc);
            if (out.is_open()) {
                out.write(dumped.data(), (streamsize)dumped.size());
            }
        }
        catch (const exception& e) {
            log("[ReturnCouponTracker] Failed to save KananFlyers.json: %s", e.what());
        }
    }

    void ReturnCouponTracker::resetSessionProbeState() {
        lock_guard<mutex> lk(m_flyerMutex);
        m_probeQueue.clear();
        m_activeProbeItemId = 0;
        m_activeProbeSentTick = 0;
        m_lastProbeFinishTick = 0;
        m_failedProbeTick.clear();
        m_confirmedExpired.clear();
        m_recentTimedOutProbes.clear();
        m_userPendingViews.clear();
        m_lastScanTick = 0;
    }

    void ReturnCouponTracker::enqueueProbeLocked(uint64_t itemId, bool front) {
        if (itemId == 0) {
            return;
        }

        // Skip if already fully resolved (has regionId or areaName).
        if (auto it = m_flyerByItemId.find(itemId); it != m_flyerByItemId.end()) {
            if (it->second.regionId != 0 || !it->second.areaName.empty()) {
                return;
            }
        }

        if (m_activeProbeItemId == itemId) {
            return;
        }

        const uint32_t now = GetTickCount();
        if (auto fit = m_failedProbeTick.find(itemId); fit != m_failedProbeTick.end()) {
            uint32_t cooldown = m_confirmedExpired.count(itemId) != 0 ? kFailedRetryMs : kTimeoutRetryMs;
            if (now - fit->second < cooldown) {
                return;
            }
        }

        auto qit = find(m_probeQueue.begin(), m_probeQueue.end(), itemId);
        if (qit != m_probeQueue.end()) {
            if (front && qit != m_probeQueue.begin()) {
                m_probeQueue.erase(qit);
                m_probeQueue.push_front(itemId);
            }
            return;
        }

        if (front) {
            m_probeQueue.push_front(itemId);
        }
        else {
            m_probeQueue.push_back(itemId);
        }
    }

    bool ReturnCouponTracker::isTrackedFlyerLocked(uint64_t itemId) const {
        return itemId != 0 &&
            (m_flyerByItemId.count(itemId) != 0 ||
             m_confirmedExpired.count(itemId) != 0 ||
             m_failedProbeTick.count(itemId) != 0 ||
             m_activeProbeItemId == itemId ||
             find(m_probeQueue.begin(), m_probeQueue.end(), itemId) != m_probeQueue.end());
    }

    void ReturnCouponTracker::eraseFlyerLocked(uint64_t itemId, uint32_t now) {
        if (m_flyerByItemId.erase(itemId) > 0) {
            m_cacheDirty = true;
            log("[ReturnCouponTracker] Pruned removed flyer %llu from KananFlyers.json",
                (unsigned long long)itemId);
        }
        m_confirmedExpired.erase(itemId);
        m_failedProbeTick.erase(itemId);
        m_confirmedDestroyIntent.erase(itemId);
        m_pendingDeletes.erase(itemId);
        m_recentTransferCreates.erase(itemId);
        m_probeQueue.erase(remove(m_probeQueue.begin(), m_probeQueue.end(), itemId), m_probeQueue.end());
        if (m_activeProbeItemId == itemId) {
            m_recentTimedOutProbes[itemId] = now;
            m_activeProbeItemId = 0;
            m_lastProbeFinishTick = now;
        }
    }

    void ReturnCouponTracker::processPendingDeletes(uint32_t now) {
        vector<uint64_t> matured;
        {
            lock_guard<mutex> lk(m_flyerMutex);

            for (auto it = m_confirmedDestroyIntent.begin(); it != m_confirmedDestroyIntent.end(); ) {
                if ((now - it->second) > kDestroyIntentMs) it = m_confirmedDestroyIntent.erase(it);
                else ++it;
            }
            for (auto it = m_recentTransferCreates.begin(); it != m_recentTransferCreates.end(); ) {
                if ((now - it->second) > kTransferGraceMs) it = m_recentTransferCreates.erase(it);
                else ++it;
            }

            for (const auto& kv : m_pendingDeletes) {
                if ((now - kv.second) >= kTransferGraceMs) {
                    matured.push_back(kv.first);
                }
            }
        }

        if (matured.empty()) {
            return;
        }

        // Check CFactory outside m_flyerMutex so SEH/game calls never run under lock.
        vector<uint64_t> toCancel;
        vector<uint64_t> toErase;
        for (uint64_t id : matured) {
            if (findItemByIdSafe(id) != nullptr) {
                toCancel.push_back(id);
            }
            else {
                toErase.push_back(id);
            }
        }

        lock_guard<mutex> lk(m_flyerMutex);
        for (uint64_t id : toCancel) {
            m_pendingDeletes.erase(id);
        }
        for (uint64_t id : toErase) {
            auto it = m_pendingDeletes.find(id);
            if (it != m_pendingDeletes.end() && (now - it->second) >= kTransferGraceMs) {
                eraseFlyerLocked(id, now);
            }
        }
    }

    void ReturnCouponTracker::scanLocalInventory(void* inv) {
        if (inv == nullptr || g_fns.invFindPocket == nullptr ||
            g_fns.pocketGetItemNumber == nullptr || g_fns.pocketGetItemList == nullptr ||
            g_fns.stdapiFindItem == nullptr || g_fns.itemGetClassId == nullptr)
        {
            return;
        }

        vector<uint64_t> itemIds;
        vector<uint64_t> foundFlyers;

        auto scanPocket = [&](uint32_t pocketId) {
            const void* pocket = findPocketSafe(inv, pocketId);
            if (pocket == nullptr) {
                return;
            }

            uint32_t count = getPocketItemCountSafe(pocket);
            if (count == 0 || count > 2048) {
                return;
            }

            itemIds.resize(count);
            uint32_t got = readPocketItemIdsSafe(pocket, itemIds.data(), count);
            for (uint32_t i = 0; i < got; ++i) {
                uint64_t id = itemIds[i];
                if (id == 0) {
                    continue;
                }
                void* item = findItemByIdSafe(id);
                if (item != nullptr && readItemClassIdSafe(item) == housingFlyerClassId) {
                    foundFlyers.push_back(id);
                }
            }
        };

        // Main inventory, cursor, VIP / extra / Soul Stream tabs, and all bag pockets (100..254).
        static constexpr uint32_t kFixedPockets[] = {
            1, 2, 19, 20, 21, 22, 23, 24, 25, 26, 27, 28, 0x27, 0x28, 0x29, 0x47, 0x48
        };
        for (uint32_t pid : kFixedPockets) {
            scanPocket(pid);
        }
        for (uint32_t pid = 100; pid <= 254; ++pid) {
            scanPocket(pid);
        }

        if (foundFlyers.empty()) {
            return;
        }

        lock_guard<mutex> lk(m_flyerMutex);
        for (uint64_t id : foundFlyers) {
            enqueueProbeLocked(id, false);
        }
    }

    void ReturnCouponTracker::pumpProbeQueue(uint64_t localCharId, void* inv, uint32_t now) {
        if (localCharId == 0 || inv == nullptr) {
            return;
        }

        uint64_t nextToProbe = 0;
        {
            lock_guard<mutex> lk(m_flyerMutex);

            // Expire stale user views and late-suppression entries.
            while (!m_userPendingViews.empty() && (now - m_userPendingViews.front().sentTick) > kUserViewExpireMs) {
                m_userPendingViews.pop_front();
            }
            for (auto it = m_recentTimedOutProbes.begin(); it != m_recentTimedOutProbes.end(); ) {
                if ((now - it->second) > kTimedOutSuppressMs) {
                    it = m_recentTimedOutProbes.erase(it);
                }
                else {
                    ++it;
                }
            }

            // Timeout an in-flight probe if the server didn't respond (e.g. map transition).
            if (m_activeProbeItemId != 0) {
                if ((now - m_activeProbeSentTick) >= kProbeTimeoutMs) {
                    uint64_t timedOutId = m_activeProbeItemId;
                    m_activeProbeItemId = 0;
                    m_lastProbeFinishTick = now;
                    m_failedProbeTick[timedOutId] = now;
                    m_recentTimedOutProbes[timedOutId] = now;
                }
                return;
            }

            // Never interleave a silent probe while a user manual View is in flight,
            // and pace probes cleanly (~200ms between requests).
            if (!m_userPendingViews.empty() || m_probeQueue.empty()) {
                return;
            }
            if (m_lastProbeFinishTick != 0 && (now - m_lastProbeFinishTick) < kProbePacingMs) {
                return;
            }

            while (!m_probeQueue.empty()) {
                uint64_t candidate = m_probeQueue.front();
                m_probeQueue.pop_front();

                if (auto it = m_flyerByItemId.find(candidate); it != m_flyerByItemId.end()) {
                    if (it->second.regionId != 0 || !it->second.areaName.empty()) {
                        continue;
                    }
                }
                if (auto fit = m_failedProbeTick.find(candidate); fit != m_failedProbeTick.end()) {
                    uint32_t cooldown = m_confirmedExpired.count(candidate) != 0 ? kFailedRetryMs : kTimeoutRetryMs;
                    if ((now - fit->second) < cooldown) {
                        continue;
                    }
                }
                nextToProbe = candidate;
                break;
            }
        }

        if (nextToProbe == 0) {
            return;
        }

        // Confirm the item is still in our own inventory before querying the server (0xA865 checks DoesHaveItem).
        if (doesInvHaveItemSafe(inv, nextToProbe) == 0) {
            return;
        }

        CMabiPacket req;
        req.SetOP(kOpViewFlyerRequest);
        req.SetReciverId((__int64)localCharId);

        PacketData elem{};
        elem.type = T_LONG;
        elem.ID = (__int64)nextToProbe;
        req.AddElement(&elem, 1);

        BYTE* buf = nullptr;
        int len = req.BuildPacket(&buf);
        if (len <= 0 || buf == nullptr) {
            return;
        }

        {
            lock_guard<mutex> lk(m_flyerMutex);
            m_activeProbeItemId = nextToProbe;
            m_activeProbeSentTick = now;
        }

        MabiMessage msg{};
        msg.buffer = buf;
        msg.size = len;
        AddToSendQ(msg);
    }

    bool ReturnCouponTracker::onWindow() {
        if (!m_isEnabled) {
            if (m_wasEnabled) {
                m_wasEnabled = false;
                resetSessionProbeState();
            }
            return false;
        }

        if (!m_wasEnabled) {
            m_wasEnabled = true;
            m_lastScanTick = 0;
        }

        if (!ensureInit()) {
            return false;
        }

        ground::init();
        const uint32_t now = GetTickCount();
        processPendingDeletes(now);
        const uint64_t localId = ground::localId();

        if (localId == 0) {
            if (m_lastCharId != 0) {
                m_lastCharId = 0;
                resetSessionProbeState();
            }
            if (m_cacheDirty && (now - m_lastSaveTick) >= kCacheSaveDebounceMs) {
                saveFlyerCache();
            }
            return false;
        }

        if (localId != m_lastCharId) {
            m_lastCharId = localId;
            resetSessionProbeState();
        }

        void* ch = ground::localCharacter();
        void* inv = getCharacterInventorySafe(ch);
        if (inv != nullptr) {
            if (m_lastScanTick == 0 || (now - m_lastScanTick) >= kScanIntervalMs) {
                m_lastScanTick = now;
                scanLocalInventory(inv);
            }
            pumpProbeQueue(localId, inv, now);
        }

        if (m_cacheDirty && (now - m_lastSaveTick) >= kCacheSaveDebounceMs) {
            saveFlyerCache();
        }

        return false;
    }

    void ReturnCouponTracker::onSend(MabiMessage mabiMessage) {
        if (mabiMessage.buffer == nullptr || mabiMessage.size < (LONG)sizeof(MABI_PACKET)) {
            return;
        }

        const unsigned long op = GetOP(mabiMessage.buffer);
        if (op == kOpRemoveItemRequest || op == kOpBundleRemoveRequest) {
            uint64_t itemId = 0;
            if (readPacketU64At(mabiMessage.buffer, mabiMessage.size, 0, itemId) && itemId != 0) {
                const uint32_t now = GetTickCount();
                lock_guard<mutex> lk(m_flyerMutex);
                if (isTrackedFlyerLocked(itemId)) {
                    m_confirmedDestroyIntent[itemId] = now;
                }
            }
            return;
        }

        if (op != kOpViewFlyerRequest) {
            return;
        }

        CMabiPacket pkt;
        pkt.SetSource(mabiMessage.buffer, mabiMessage.size);
        if (pkt.GetElementNum() < 1) {
            return;
        }

        auto el = pkt.GetElement(0);
        if (el == nullptr || el->type != T_LONG) {
            return;
        }

        const uint64_t itemId = (uint64_t)el->ID;
        if (itemId == 0) {
            return;
        }

        // Only user-initiated View Flyer clicks arrive here (Kanan's own InjectSendQueue probes run
        // with InsideHookHandler == TRUE and do not trigger onSend). Record this so its 0xA866 reply
        // always passes through to open the Brochure UI or game error dialog normally.
        const uint32_t now = GetTickCount();
        lock_guard<mutex> lk(m_flyerMutex);
        m_recentTimedOutProbes.erase(itemId);
        m_userPendingViews.push_back(UserViewPending{ itemId, now });
    }

    void ReturnCouponTracker::onRecv(MabiMessage mabiMessage) {
        if (mabiMessage.buffer == nullptr || mabiMessage.size < (LONG)sizeof(MABI_PACKET)) {
            return;
        }

        const unsigned long rawOp = GetOP(mabiMessage.buffer);
        const uint32_t now = GetTickCount();

        if (rawOp == kOpInvCreateItem || rawOp == kOpBankCreateItem) {
            uint64_t itemId = 0;
            const int idIdx = (rawOp == kOpInvCreateItem) ? 0 : 4;
            if (readPacketU64At(mabiMessage.buffer, mabiMessage.size, idIdx, itemId) && itemId != 0) {
                lock_guard<mutex> lk(m_flyerMutex);
                m_pendingDeletes.erase(itemId);
                if (isTrackedFlyerLocked(itemId)) {
                    m_recentTransferCreates[itemId] = now;
                }
            }
            return;
        }

        if (rawOp == kOpInvDestroyItem || rawOp == kOpBankDestroyItem) {
            uint64_t itemId = 0;
            const int idIdx = (rawOp == kOpInvDestroyItem) ? 0 : 1;
            if (readPacketU64At(mabiMessage.buffer, mabiMessage.size, idIdx, itemId) && itemId != 0) {
                lock_guard<mutex> lk(m_flyerMutex);
                if (!isTrackedFlyerLocked(itemId)) {
                    return;
                }
                if (auto cit = m_recentTransferCreates.find(itemId); cit != m_recentTransferCreates.end()) {
                    const uint32_t createdTick = cit->second;
                    m_recentTransferCreates.erase(cit);
                    if ((now - createdTick) < kTransferGraceMs) {
                        return;
                    }
                }
                if (rawOp == kOpInvDestroyItem) {
                    if (auto dit = m_confirmedDestroyIntent.find(itemId); dit != m_confirmedDestroyIntent.end()) {
                        const uint32_t intentTick = dit->second;
                        m_confirmedDestroyIntent.erase(dit);
                        if ((now - intentTick) < kDestroyIntentMs) {
                            eraseFlyerLocked(itemId, now);
                            return;
                        }
                    }
                }
                m_pendingDeletes[itemId] = now;
            }
            return;
        }

        if (rawOp != kOpViewFlyerReply && rawOp != kOpIssueFlyerReply) {
            return;
        }

        CMabiPacket pkt;
        pkt.SetSource(mabiMessage.buffer, mabiMessage.size);
        const auto op = pkt.GetOP();
        const int count = pkt.GetElementNum();

        auto getStr = [&](int idx) -> string {
            if (idx < 0 || idx >= count) return {};
            auto el = pkt.GetElement((unsigned int)idx);
            return (el != nullptr && el->type == T_STRING && el->str != nullptr) ? string(el->str) : string{};
        };
        auto getU8 = [&](int idx) -> uint8_t {
            if (idx < 0 || idx >= count) return 0;
            auto el = pkt.GetElement((unsigned int)idx);
            return (el != nullptr && el->type == T_BYTE) ? el->byte8 : 0;
        };
        auto getU32 = [&](int idx) -> uint32_t {
            if (idx < 0 || idx >= count) return 0;
            auto el = pkt.GetElement((unsigned int)idx);
            return (el != nullptr && el->type == T_INT) ? el->int32 : 0;
        };
        auto getU64 = [&](int idx) -> uint64_t {
            if (idx < 0 || idx >= count) return 0;
            auto el = pkt.GetElement((unsigned int)idx);
            return (el != nullptr && el->type == T_LONG) ? (uint64_t)el->ID : 0;
        };

        if (op == kOpViewFlyerReply && count >= 1) {
            // 0xA866:
            //   Failure: [0] ok = 0 (no itemId element)
            //   Success: [0] ok = 1, [1] itemId, [2] itemIdStr, [3] shopName, [4] areaName,
            //            [5] charName, [6] comment, [7] startTime, [8] posMode, [9] regionId
            const uint8_t ok = getU8(0);
            if (ok == 0) {
                bool suppress = false;
                {
                    lock_guard<mutex> lk(m_flyerMutex);
                    while (!m_userPendingViews.empty() && (now - m_userPendingViews.front().sentTick) > kUserViewExpireMs) {
                        m_userPendingViews.pop_front();
                    }
                    for (auto it = m_recentTimedOutProbes.begin(); it != m_recentTimedOutProbes.end(); ) {
                        if ((now - it->second) > kTimedOutSuppressMs) it = m_recentTimedOutProbes.erase(it);
                        else ++it;
                    }

                    if (!m_userPendingViews.empty()) {
                        // User manually clicked View on an expired flyer -> prune stale cache & let error dialog show.
                        uint64_t viewedId = m_userPendingViews.front().itemId;
                        m_userPendingViews.pop_front();
                        if (viewedId != 0) {
                            m_confirmedExpired.insert(viewedId);
                            m_failedProbeTick[viewedId] = now;
                            if (m_flyerByItemId.erase(viewedId) > 0) {
                                m_cacheDirty = true;
                            }
                        }
                    }
                    else if (m_activeProbeItemId != 0) {
                        uint64_t failedId = m_activeProbeItemId;
                        m_activeProbeItemId = 0;
                        m_lastProbeFinishTick = now;
                        m_confirmedExpired.insert(failedId);
                        m_failedProbeTick[failedId] = now;
                        if (m_flyerByItemId.erase(failedId) > 0) {
                            m_cacheDirty = true;
                        }
                        suppress = true;
                    }
                    else if (!m_recentTimedOutProbes.empty()) {
                        auto oldest = m_recentTimedOutProbes.begin();
                        for (auto it = m_recentTimedOutProbes.begin(); it != m_recentTimedOutProbes.end(); ++it) {
                            if (it->second < oldest->second) oldest = it;
                        }
                        uint64_t failedId = oldest->first;
                        m_recentTimedOutProbes.erase(oldest);
                        m_confirmedExpired.insert(failedId);
                        m_failedProbeTick[failedId] = now;
                        if (m_flyerByItemId.erase(failedId) > 0) {
                            m_cacheDirty = true;
                        }
                        suppress = true;
                    }
                }
                if (suppress) {
                    memset(mabiMessage.buffer, 0, mabiMessage.size);
                }
                return;
            }

            if (count < 10) {
                return;
            }

            const uint64_t itemId = getU64(1);
            FlyerInfo info{};
            info.shopName = getStr(3);
            info.areaName = getStr(4);
            info.ownerName = getStr(5);
            if (getU8(8) == 1) {
                info.regionId = getU32(9);
            }

            bool suppress = false;
            {
                lock_guard<mutex> lk(m_flyerMutex);

                if (!info.ownerName.empty() || info.regionId != 0 || !info.areaName.empty()) {
                    if (itemId != 0) {
                        auto prev = m_flyerByItemId.find(itemId);
                        if (prev == m_flyerByItemId.end() ||
                            prev->second.ownerName != info.ownerName ||
                            prev->second.shopName != info.shopName ||
                            prev->second.areaName != info.areaName ||
                            prev->second.regionId != info.regionId)
                        {
                            m_flyerByItemId[itemId] = info;
                            m_cacheDirty = true;
                        }
                        m_confirmedExpired.erase(itemId);
                        m_failedProbeTick.erase(itemId);
                        m_pendingDeletes.erase(itemId);
                    }
                    if (!info.ownerName.empty()) {
                        m_flyerByOwner[info.ownerName] = info;
                    }
                }

                while (!m_userPendingViews.empty() && (now - m_userPendingViews.front().sentTick) > kUserViewExpireMs) {
                    m_userPendingViews.pop_front();
                }
                for (auto it = m_recentTimedOutProbes.begin(); it != m_recentTimedOutProbes.end(); ) {
                    if ((now - it->second) > kTimedOutSuppressMs) it = m_recentTimedOutProbes.erase(it);
                    else ++it;
                }

                if (itemId != 0 && m_activeProbeItemId == itemId) {
                    m_activeProbeItemId = 0;
                    m_lastProbeFinishTick = now;
                    suppress = true;
                }
                else if (itemId != 0) {
                    auto uit = find_if(m_userPendingViews.begin(), m_userPendingViews.end(),
                        [itemId](const UserViewPending& v) { return v.itemId == itemId; });
                    if (uit != m_userPendingViews.end()) {
                        m_userPendingViews.erase(uit);
                        suppress = false;
                    }
                    else if (m_recentTimedOutProbes.erase(itemId) > 0) {
                        suppress = true;
                    }
                }
            }

            if (suppress) {
                memset(mabiMessage.buffer, 0, mabiMessage.size);
            }
            return;
        }

        if (op == kOpIssueFlyerReply && count >= 3) {
            // 0xA864: [0] ok, [1] itemId, [2] hasDetails, [3] account, [4] shopName, [5] areaName,
            //         [6] charName, [7] comment, [8] startTime, [9] posMode, [10] regionId
            if (getU8(0) == 0) {
                return;
            }

            const uint64_t itemId = getU64(1);
            if (getU8(2) == 0) {
                if (itemId != 0) {
                    lock_guard<mutex> lk(m_flyerMutex);
                    m_pendingDeletes.erase(itemId);
                    enqueueProbeLocked(itemId, true);
                }
                return;
            }

            if (count < 11) {
                return;
            }

            const string account = getStr(3);
            FlyerInfo info{};
            info.shopName = getStr(4);
            info.areaName = getStr(5);
            info.ownerName = getStr(6);
            if (getU8(9) == 1) {
                info.regionId = getU32(10);
            }

            if (info.ownerName.empty() && info.regionId == 0 && info.areaName.empty()) {
                return;
            }

            lock_guard<mutex> lk(m_flyerMutex);
            if (itemId != 0) {
                m_flyerByItemId[itemId] = info;
                m_confirmedExpired.erase(itemId);
                m_failedProbeTick.erase(itemId);
                m_pendingDeletes.erase(itemId);
                m_cacheDirty = true;
            }
            if (!info.ownerName.empty()) m_flyerByOwner[info.ownerName] = info;
            if (!account.empty()) m_flyerByAccount[account] = info;
        }
    }

    bool ReturnCouponTracker::ensureInit() {
        if (m_isInitialized) {
            return m_isReady;
        }

        m_isInitialized = true;

        if (!g_fns.loaded) {
            g_fns.loaded = true;

            auto esl = GetModuleHandleA("ESL.dll");
            auto mint = GetModuleHandleA("Mint.dll");
            auto standard = GetModuleHandleA("Standard.dll");
            const string t = "?$CStringT@_WVunicode_string_trait@esl@@Vunicode_string_implement@2@";

            if (esl != nullptr) {
                g_fns.stringDefaultCtor = (StringDefaultCtorFn)GetProcAddress(esl, ("??0" + t + "@esl@@QAE@XZ").c_str());
                g_fns.stringFromText = (StringFromTextFn)GetProcAddress(esl, ("??0" + t + "@esl@@QAE@PB_W@Z").c_str());
                g_fns.stringFree = (StringFreeFn)GetProcAddress(esl, ("??1" + t + "@esl@@QAE@XZ").c_str());
                g_fns.stringContent = (StringContentFn)GetProcAddress(esl, ("?GetSafeContent@" + t + "@esl@@QBEPB_WXZ").c_str());
                g_fns.fileSystem = (uintptr_t)GetProcAddress(esl, "?g_cFileSystemBlock@esl@@3PAEA");
                g_fns.fileLoad = (FileLoadFn)GetProcAddress(esl,
                    "?LoadImmediate@CFileSystem@esl@@QAEPBEABV?$CStringT@_WVunicode_string_trait@esl@@Vunicode_string_implement@2@@2@AAKPAUfile_desc@2@@Z");
                g_fns.fileFree = (FileFreeFn)GetProcAddress(esl, "?FreeImmediate@CFileSystem@esl@@QAEXPBE@Z");
                g_fns.metaGetString = (MetaGetStringFn)GetProcAddress(esl,
                    "?GetString@CMetaData@esl@@QBE_NABV?$CStringT@_WVunicode_string_trait@esl@@Vunicode_string_implement@2@@2@AAV32@@Z");
                g_fns.metaGetU32 = (MetaGetU32Fn)GetProcAddress(esl,
                    "?GetU32@CMetaData@esl@@QBE_NABV?$CStringT@_WVunicode_string_trait@esl@@Vunicode_string_implement@2@@2@AAK@Z");
            }

            if (mint != nullptr) {
                g_fns.objectGetId = (ObjectGetIdFn)GetProcAddress(mint, "?GetObjectId@CObject@mint@@QBE_KXZ");
                g_fns.objectGetData = (ObjectGetDataFn)GetProcAddress(mint, "?Data@CObject@mint@@QBEABVCMetaData@esl@@XZ");
            }

            if (standard != nullptr) {
                g_fns.invDoesHaveItem = (InvDoesHaveItemFn)GetProcAddress(standard, "?DoesHaveItem@IInventory@core@@QBEK_K@Z");
                g_fns.invFindPocket = (InvFindPocketFn)GetProcAddress(standard, "?FindPocket@IInventory@core@@QBEPBVIPocket@2@K@Z");
                g_fns.pocketGetItemNumber = (PocketGetItemNumberFn)GetProcAddress(standard, "?GetItemNumber@IPocket@core@@QBEKXZ");
                g_fns.pocketGetItemList = (PocketGetItemListFn)GetProcAddress(standard, "?GetItemList@IPocket@core@@QBEKPA_K@Z");
                g_fns.stdapiFindItem = (FindItemFn)GetProcAddress(standard, "?stdapi_FindItem@core@@YAPAVIItem@1@_K@Z");

                g_fns.itemGetClassId = (ItemGetClassIdFn)GetProcAddress(standard, "?GetDBClassId@IItem@core@@QBEKXZ");
                g_fns.itemGetExtraValue = (ItemGetExtraValueFn)GetProcAddress(standard, "?GetExtraValue@IItem@core@@QBEKXZ");
                g_fns.itemGetBindingTarget = (ItemGetBindingTargetFn)GetProcAddress(standard,
                    "?GetBindingTarget@IItem@core@@QBE?BV?$CStringT@_WVunicode_string_trait@esl@@Vunicode_string_implement@2@@esl@@XZ");
                g_fns.terrainPtr = (void**)GetProcAddress(standard, "?g_pITerrainBlock@core@@3PAEA");
                g_fns.terrainGetRegionName = (TerrainGetRegionNameFn)GetProcAddress(standard,
                    "?GetRegionName@ITerrain@core@@QBE?BV?$CStringT@_WVunicode_string_trait@esl@@Vunicode_string_implement@2@@esl@@K@Z");
            }
        }

        loadRegionNames();
        loadFlyerCache();
        ground::init();

        m_isReady = g_fns.itemGetClassId != nullptr && g_fns.itemGetBindingTarget != nullptr;

        log("[ReturnCouponTracker] %s (regions loaded: %u)",
            m_isReady ? "Ready" : "Missing core exports",
            (unsigned)m_regionNames.size());

        return m_isReady;
    }

    void ReturnCouponTracker::loadRegionNames() {
        if (m_regionsLoaded) {
            return;
        }
        m_regionsLoaded = true;

        unordered_map<string, string> locTable;
        {
            const uint8_t* raw = nullptr;
            uint32_t rawSize = 0;
            const wchar_t* locPaths[] = {
                L"data/local/xml/minimapinfo.japan.txt",
                L"data/local/xml/minimapinfo.english.txt",
                L"data/local/xml/minimapinfo.usa.txt",
            };

            for (auto p : locPaths) {
                if (readGameFileRaw(p, raw, rawSize)) {
                    string txt = decodeGameTextFile(raw, rawSize);
                    freeGameFileRaw(raw);

                    size_t pos = 0;
                    while (pos < txt.size()) {
                        auto nl = txt.find('\n', pos);
                        if (nl == string::npos) nl = txt.size();
                        string line = txt.substr(pos, nl - pos);
                        if (!line.empty() && line.back() == '\r') line.pop_back();
                        auto tab = line.find('\t');
                        if (tab != string::npos) {
                            string key = trimCopy(line.substr(0, tab));
                            string val = trimCopy(line.substr(tab + 1));
                            if (!key.empty() && !val.empty()) {
                                locTable[move(key)] = move(val);
                            }
                        }
                        pos = nl + 1;
                    }
                    break;
                }
            }
        }

        const uint8_t* raw = nullptr;
        uint32_t rawSize = 0;
        if (!readGameFileRaw(L"data/db/minimapinfo.xml", raw, rawSize)) {
            return;
        }

        string xml = decodeGameTextFile(raw, rawSize);
        freeGameFileRaw(raw);

        auto resolveLt = [&](const string& s) -> string {
            constexpr const char* pfx = "_LT[xml.minimapinfo.";
            const size_t pfxLen = strlen(pfx);
            if (s.rfind(pfx, 0) == 0 && !s.empty() && s.back() == ']') {
                string key = s.substr(pfxLen, s.size() - pfxLen - 1);
                auto it = locTable.find(key);
                if (it != locTable.end()) {
                    return it->second;
                }
                return {};
            }
            return s;
        };

        const char* data = xml.data();
        const char* end = data + xml.size();
        constexpr const char* tagName = "<MinimapInfo";
        const size_t tagLen = strlen(tagName);
        const char* cur = data;

        while (cur + tagLen < end) {
            const char* tagStart = (const char*)memchr(cur, '<', (size_t)(end - cur - tagLen));
            if (tagStart == nullptr) break;
            if (memcmp(tagStart, tagName, tagLen) != 0) {
                cur = tagStart + 1;
                continue;
            }
            const char* tagEnd = (const char*)memchr(tagStart + tagLen, '>', (size_t)(end - (tagStart + tagLen)));
            if (tagEnd == nullptr) break;
            cur = tagEnd + 1;

            string ridStr, mapName, mapLocal;
            if (!extractXmlAttr(tagStart, tagEnd, "RegionID", ridStr)) {
                continue;
            }

            uint32_t rid = (uint32_t)strtoul(ridStr.c_str(), nullptr, 10);
            if (rid == 0) {
                continue;
            }

            extractXmlAttr(tagStart, tagEnd, "MapName", mapName);
            extractXmlAttr(tagStart, tagEnd, "MapLocalName", mapLocal);

            string nameRes = resolveLt(mapName);
            string localRes = resolveLt(mapLocal);

            string resolved;
            if (!mapLocal.empty() && mapLocal.rfind("_LT[", 0) != 0 && isAsciiOnly(localRes)) {
                resolved = localRes;
            }
            else if (!nameRes.empty() && isAsciiOnly(nameRes)) {
                resolved = nameRes;
            }
            else if (!localRes.empty() && isAsciiOnly(localRes)) {
                resolved = localRes;
            }
            else if (!nameRes.empty()) {
                resolved = nameRes;
            }
            else {
                resolved = localRes;
            }

            for (char& c : resolved) {
                if (c == '_') c = ' ';
            }

            if (!resolved.empty()) {
                m_regionNames[rid] = move(resolved);
            }
        }
    }

    string ReturnCouponTracker::resolveRegionName(uint32_t regionId) {
        if (regionId == 0) {
            return "Unknown";
        }

        if (const char* ov = overrideRegionName(regionId)) {
            return ov;
        }

        if (auto it = m_regionNames.find(regionId); it != m_regionNames.end() && !it->second.empty()) {
            return it->second;
        }

        wchar_t rawName[128]{};
        if (readTerrainRegionNameSafe(regionId, rawName, 128)) {
            string s = wideToUtf8(rawName);
            for (char& c : s) {
                if (c == '_') c = ' ';
            }
            if (!s.empty()) {
                m_regionNames[regionId] = s;
                return s;
            }
        }

        return "Region " + to_string(regionId);
    }

    wstring ReturnCouponTracker::describe(void* item) {
        if (!m_isEnabled || item == nullptr) {
            return {};
        }

        if (!ensureInit()) {
            return {};
        }

        uint32_t classId = readItemClassIdSafe(item);

        // Housing Flyer (81201): shows the house owner, shop name, and translated housing region
        // (pre-loaded silently via 0xA865/0xA866 and persisted in KananFlyers.json).
        if (isFlyerClass(classId)) {
            wchar_t ownerBuf[128]{};
            wchar_t bindBuf[128]{};
            readItemMetaStringSafe(item, L"OWNER", ownerBuf, 128);
            readItemBindingTargetSafe(item, bindBuf, 128);

            string ownerName = wideToUtf8(ownerBuf);
            string accountStr = wideToUtf8(bindBuf);
            uint64_t itemId = readItemObjectIdSafe(item);

            uint32_t regionId = readItemMetaU32Safe(item, L"TARGET_REGION");
            if (regionId == 0) regionId = readItemExtraValueSafe(item);

            string shopName;
            string areaName;
            bool isExpired = false;
            {
                lock_guard<mutex> lk(m_flyerMutex);
                const FlyerInfo* cached = nullptr;
                if (itemId != 0) {
                    if (auto it = m_flyerByItemId.find(itemId); it != m_flyerByItemId.end()) cached = &it->second;
                    isExpired = m_confirmedExpired.count(itemId) != 0;
                }
                if (cached == nullptr && !ownerName.empty()) {
                    if (auto it = m_flyerByOwner.find(ownerName); it != m_flyerByOwner.end()) cached = &it->second;
                }
                if (cached == nullptr && !accountStr.empty()) {
                    if (auto it = m_flyerByAccount.find(accountStr); it != m_flyerByAccount.end()) cached = &it->second;
                }
                if (cached != nullptr) {
                    if (ownerName.empty()) ownerName = cached->ownerName;
                    shopName = cached->shopName;
                    areaName = cached->areaName;
                    if (regionId == 0) regionId = cached->regionId;
                }
            }

            const bool missingRegion = (regionId == 0 && areaName.empty());
            bool inLocalInv = false;
            if (missingRegion && itemId != 0 && !isExpired) {
                void* ch = ground::localCharacter();
                void* inv = getCharacterInventorySafe(ch);
                inLocalInv = doesInvHaveItemSafe(inv, itemId) != 0;
                if (inLocalInv) {
                    lock_guard<mutex> lk(m_flyerMutex);
                    enqueueProbeLocked(itemId, true);
                }
            }

            if (ownerName.empty() && regionId == 0 && areaName.empty()) {
                wstring out = L"\n\n<color=3>Flyer Destination</color>";
                if (isExpired) {
                    out += L"\nStatus: House closed or flyer expired";
                }
                else if (inLocalInv) {
                    out += L"\nLoading flyer details...";
                }
                else {
                    out += L"\nMove to inventory or open once to load";
                }
                return out;
            }

            wstring out = L"\n\n<color=3>Flyer Destination</color>";
            if (!ownerName.empty()) {
                out += L"\nHouse Owner: " + utf8ToWide(ownerName);
            }
            if (!shopName.empty()) {
                out += L"\nShop: " + utf8ToWide(shopName);
            }
            if (regionId != 0) {
                string regionName = resolveRegionName(regionId);
                out += L"\nRegion: " + utf8ToWide(regionName) + L" (ID: " + to_wstring(regionId) + L")";
            }
            else if (!areaName.empty()) {
                out += L"\nRegion: " + utf8ToWide(areaName);
            }
            else if (isExpired) {
                out += L"\nStatus: House closed or flyer expired";
            }
            else if (inLocalInv) {
                out += L"\nRegion: Loading...";
            }
            else {
                out += L"\nRegion: Open flyer once to load";
            }
            return out;
        }

        if (!isReturnCouponClass(classId)) {
            return {};
        }

        wchar_t targetBuf[128]{};
        uint32_t regionId = 0;
        int32_t x = 0, y = 0;
        const bool hasTarget = readItemBindingTargetSafe(item, targetBuf, 128) &&
            parsePosTarget(targetBuf, regionId, x, y);
        const uint32_t usableRegionId = readItemExtraValueSafe(item);

        if (!hasTarget && usableRegionId == 0) {
            return {};
        }

        wstring out = L"\n\n<color=3>Return Destination</color>";
        if (hasTarget) {
            string regionName = resolveRegionName(regionId);
            out += L"\nRegion: " + utf8ToWide(regionName) + L" (ID: " + to_wstring(regionId) + L")";
            out += L"\nCoordinates: (" + to_wstring(x) + L", " + to_wstring(y) + L")";
        }
        if (usableRegionId != 0) {
            string usableName = resolveRegionName(usableRegionId);
            out += L"\nUsable In: " + utf8ToWide(usableName) + L" (ID: " + to_wstring(usableRegionId) + L")";
        }
        return out;
    }

    void ReturnCouponTracker::onUI() {
        if (!ImGui::TreeNode("Return Coupon Tracker")) {
            return;
        }

        ImGui::TextWrapped("Displays the return region name, region ID, and coordinates in the tooltip "
            "of Housing and Help Return Coupons, as well as the house owner and housing region on Flyers.");
        ImGui::Spacing();

        if (!ItemTooltip::isAvailable()) {
            ImGui::TextDisabled("This game version's item description code wasn't found.");
            ImGui::TreePop();
            return;
        }

        ImGui::Checkbox("Enabled##ReturnCouponTracker", &m_isEnabled);
        ImGui::TreePop();
    }

    void ReturnCouponTracker::onConfigLoad(const Config& cfg) {
        m_isEnabled = cfg.get<bool>("ReturnCouponTracker.Enabled").value_or(false);
        loadFlyerCache();
    }

    void ReturnCouponTracker::onConfigSave(Config& cfg) {
        cfg.set<bool>("ReturnCouponTracker.Enabled", m_isEnabled);
        saveFlyerCache();
    }
}

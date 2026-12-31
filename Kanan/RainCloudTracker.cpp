#include "RainCloudTracker.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdlib>
#include <cstring>

#include <Windows.h>

#include "GroundDrawing.hpp"
#include "Log.hpp"
#include "MabiPacket.h"
#include "Prop.hpp"

using namespace std;

namespace kanan {
    namespace {
        using GetGlobalTimeFn = uint64_t(__cdecl*)();
        using FindPropFn = void*(__cdecl*)(uint64_t propId);
        using PropGetCenterPosFn = void(__thiscall*)(const void* prop, float& outX, float& outZ);
        using PropGetAltitudeFn = float(__thiscall*)(const void* prop);
        using PropGetRegionIdFn = uint32_t(__thiscall*)(const void* prop);

        struct TrackerApis {
            bool loaded{ false };
            GetGlobalTimeFn getGlobalTime{ nullptr };
            FindPropFn findProp{ nullptr };
            PropGetCenterPosFn getCenterPos{ nullptr };
            PropGetAltitudeFn getAltitude{ nullptr };
            PropGetRegionIdFn getRegionId{ nullptr };
            uintptr_t* worldBlock{ nullptr };
        };

        TrackerApis g_apis{};
        RainCloudTracker* g_trackerInstance{ nullptr };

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
                    if (tolower((unsigned char)hay[i + j]) != tolower((unsigned char)needle[j])) {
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

        const PacketData* safeEl(const CMabiPacket& pkt, int idx) {
            if (idx < 0 || idx >= pkt.GetElementNum()) {
                return nullptr;
            }
            return pkt.GetElement(static_cast<unsigned int>(idx));
        }

        // Exact values from data/db/skill/skill_leveldetail.xml (<RainCasting>)
        constexpr float kWeatherByLevel[16] = {
            1.940f, // Novice (0)
            1.950f, // F (1)
            1.952f, // E (2)
            1.954f, // D (3)
            1.956f, // C (4)
            1.958f, // B (5)
            1.960f, // A (6)
            1.970f, // 9 (7)
            1.973f, // 8 (8)
            1.976f, // 7 (9)
            1.979f, // 6 (10)
            1.985f, // 5 (11)
            1.988f, // 4 (12)
            1.991f, // 3 (13)
            1.994f, // 2 (14)
            2.000f, // 1 (15)
        };

        constexpr int kWaterCannonPctByLevel[16] = {
            0,  // Novice (0)
            5, 5, 5, 5, 5, 5, // F..A (1..6)
            10, 10, 10, 10,   // 9..6 (7..10)
            15, 15, 15, 15,   // 5..2 (11..14)
            20,               // 1 (15)
        };

        float rainAmountPctFromWeather(float weather) {
            float amt = (weather - 1.9499f) * 20.0f;
            if (amt < 0.0f) amt = 0.0f;
            if (amt > 1.0f) amt = 1.0f;
            return amt * 100.0f;
        }

        static bool readLivePropPosSEH(void* prop, int32_t& outRegion, float& outX, float& outY, float& outZ) {
            if (prop == nullptr) {
                return false;
            }
            __try {
                float x = 0.0f;
                float z = 0.0f;
                if (g_apis.getCenterPos != nullptr) {
                    g_apis.getCenterPos(prop, x, z);
                }
                else {
                    return false;
                }
                float y = (g_apis.getAltitude != nullptr) ? g_apis.getAltitude(prop) : 0.0f;
                uint32_t reg = (g_apis.getRegionId != nullptr) ? g_apis.getRegionId(prop) : 0;
                outX = x;
                outY = y;
                outZ = z;
                outRegion = static_cast<int32_t>(reg);
                return isfinite(x) && isfinite(z);
            }
            __except (EXCEPTION_EXECUTE_HANDLER) {
                return false;
            }
        }

        static int32_t readWorldRegionSEH() {
            if (g_apis.worldBlock == nullptr) {
                return 0;
            }
            __try {
                // 700.2 x64 chain (verified in Pleione: e.g. FUN_180018fb3 and a dozen more sites):
                // [[[CWorld + 0x18] + 0x248] + 0x7C]  (old x86: [[[CWorld + 0x0C] + 0x140] + 0x6C]).
                uintptr_t world = *g_apis.worldBlock;
                if (world == 0) return 0;
                uintptr_t terrain = *reinterpret_cast<const uintptr_t*>(world + 0x18);
                if (terrain == 0) return 0;
                uintptr_t regionObj = *reinterpret_cast<const uintptr_t*>(terrain + 0x248);
                if (regionObj == 0) return 0;
                uint32_t regId = *reinterpret_cast<const uint32_t*>(regionObj + 0x7C);
                return static_cast<int32_t>(regId);
            }
            __except (EXCEPTION_EXECUTE_HANDLER) {
                return 0;
            }
        }
    }

    RainCloudTracker::RainCloudTracker() {
        m_hasSend = false;
        m_hasRecv = true;
        m_isEnabled = true;

        m_op.push_back(0x52D0); // PropAppears
        m_op.push_back(0x52D1); // PropDisappears
        m_op.push_back(0x5334); // EntitiesAppear
        m_op.push_back(0x5335); // EntitiesDisappear
        m_op.push_back(0x9090); // Effect
        m_op.push_back(0x9091); // Delayed Effect

        g_trackerInstance = this;
        ensureGameApis();
    }

    RainCloudTracker::~RainCloudTracker() {
        if (g_trackerInstance == this) {
            g_trackerInstance = nullptr;
        }
    }

    RainCloudTracker* RainCloudTracker::instance() {
        return g_trackerInstance;
    }

    void RainCloudTracker::ensureGameApis() {
        if (g_apis.loaded) {
            return;
        }
        g_apis.loaded = true;

        if (auto standard = GetModuleHandleA("Standard.dll")) {
            g_apis.getGlobalTime = reinterpret_cast<GetGlobalTimeFn>(
                GetProcAddress(standard, "?stdapi_GetGlobalTime@core@@YA_KXZ"));
            g_apis.findProp = reinterpret_cast<FindPropFn>(
                GetProcAddress(standard, "?stdapi_FindProp@core@@YAPEAVIProp@1@_K@Z"));
            g_apis.getCenterPos = reinterpret_cast<PropGetCenterPosFn>(
                GetProcAddress(standard, "?GetCenterPos@IProp@core@@UEBAXAEAM0@Z"));
            g_apis.getAltitude = reinterpret_cast<PropGetAltitudeFn>(
                GetProcAddress(standard, "?GetEntityAltitude@IPropEntity@core@@UEBA?BMXZ"));
            g_apis.getRegionId = reinterpret_cast<PropGetRegionIdFn>(
                GetProcAddress(standard, "?GetRegionId@IPropEntity@core@@UEBA?BKXZ"));
        }

        if (auto pleione = GetModuleHandleA("Pleione.dll")) {
            // 700.2: TSingleton<pleione::CWorld>::s_pInstanceBlock is no longer exported; it is the
            // 8-byte pointer variable at Pleione+0xD300B8 (same slot GroundDrawing uses).
            g_apis.worldBlock = reinterpret_cast<uintptr_t*>((uintptr_t)pleione + 0xD300B8);
        }

        log("[RainCloudTracker] time %p, findProp %p, centerPos %p, altitude %p, regionId %p, world block %p",
            g_apis.getGlobalTime, g_apis.findProp, g_apis.getCenterPos,
            g_apis.getAltitude, g_apis.getRegionId, g_apis.worldBlock);
    }

    uint64_t RainCloudTracker::getGlobalTimeSafe() {
        ensureGameApis();
        if (g_apis.getGlobalTime == nullptr) {
            return 0;
        }
        __try {
            return g_apis.getGlobalTime();
        }
        __except (EXCEPTION_EXECUTE_HANDLER) {
            return 0;
        }
    }

    bool RainCloudTracker::queryLivePropSafe(uint64_t propId, int32_t& outRegion, float& outX, float& outY, float& outZ) {
        ensureGameApis();
        if (propId == 0 || g_apis.findProp == nullptr) {
            return false;
        }
        void* prop = nullptr;
        __try {
            prop = g_apis.findProp(propId);
        }
        __except (EXCEPTION_EXECUTE_HANDLER) {
            return false;
        }
        if (prop == nullptr) {
            return false;
        }
        return readLivePropPosSEH(prop, outRegion, outX, outY, outZ);
    }

    int32_t RainCloudTracker::currentRegionId() {
        ensureGameApis();
        return readWorldRegionSEH();
    }

    bool RainCloudTracker::casterIdMatchesMeta(uint64_t casterId, const string& metaStr) {
        if (casterId == 0 || metaStr.empty()) {
            return false;
        }
        // CCloudProcessor formats the caster ID with L"%d" (signed 32-bit low word) in npcclient,
        // or potentially full 64-bit integer on custom servers. Match either cleanly.
        char* endPtr = nullptr;
        long long parsed = _strtoi64(metaStr.c_str(), &endPtr, 10);
        if (endPtr == metaStr.c_str()) {
            return false;
        }
        if (static_cast<uint64_t>(parsed) == casterId) {
            return true;
        }
        return static_cast<int32_t>(parsed) == static_cast<int32_t>(casterId & 0xFFFFFFFFull);
    }

    bool RainCloudTracker::parseXmlAttr(const string& xml, const char* attrName, string& outVal) {
        if (xml.empty() || attrName == nullptr) {
            return false;
        }
        const size_t nlen = strlen(attrName);
        size_t pos = 0;
        while (pos + nlen < xml.size()) {
            size_t found = string::npos;
            for (size_t i = pos; i + nlen < xml.size(); ++i) {
                if (i > 0 && !isspace((unsigned char)xml[i - 1]) && xml[i - 1] != '<') {
                    continue;
                }
                bool eq = true;
                for (size_t j = 0; j < nlen; ++j) {
                    if (tolower((unsigned char)xml[i + j]) != tolower((unsigned char)attrName[j])) {
                        eq = false;
                        break;
                    }
                }
                if (eq) {
                    found = i + nlen;
                    break;
                }
            }
            if (found == string::npos) {
                return false;
            }
            while (found < xml.size() && isspace((unsigned char)xml[found])) ++found;
            if (found >= xml.size() || xml[found] != '=') {
                pos = found;
                continue;
            }
            ++found;
            while (found < xml.size() && isspace((unsigned char)xml[found])) ++found;
            if (found >= xml.size() || (xml[found] != '"' && xml[found] != '\'')) {
                pos = found;
                continue;
            }
            char quote = xml[found++];
            size_t end = xml.find(quote, found);
            if (end == string::npos) {
                return false;
            }
            outVal = xml.substr(found, end - found);
            return true;
        }
        return false;
    }

    void RainCloudTracker::onRecv(MabiMessage mabiMessage) {
        if (mabiMessage.buffer == nullptr || mabiMessage.size <= 0) {
            return;
        }

        const unsigned long op = GetOP(mabiMessage.buffer);
        if (op != 0x52D0 && op != 0x52D1 && op != 0x5334 && op != 0x5335 && op != 0x9090 && op != 0x9091) {
            return;
        }

        CMabiPacket pkt;
        pkt.SetSource(mabiMessage.buffer, mabiMessage.size);

        if (op == 0x52D0) {
            handlePropAppear(pkt);
        }
        else if (op == 0x52D1) {
            if (const auto* eId = safeEl(pkt, 0); eId != nullptr && eId->type == T_LONG) {
                handlePropDisappear(static_cast<uint64_t>(eId->ID));
            }
        }
        else if (op == 0x5334) {
            const auto* eCount = safeEl(pkt, 0);
            if (eCount == nullptr || eCount->type != T_SHORT) {
                return;
            }
            int idx = 1;
            for (unsigned short i = 0; i < eCount->word16; ++i) {
                const auto* eType = safeEl(pkt, idx++);
                const auto* eLen = safeEl(pkt, idx++);
                const auto* eBin = safeEl(pkt, idx++);
                if (eType == nullptr || eLen == nullptr || eBin == nullptr) {
                    break;
                }
                if (eType->type == T_SHORT && eType->word16 == 0xA0 &&
                    eBin->type == T_BIN && eBin->str != nullptr && eBin->len > 0)
                {
                    CMabiPacket sub(reinterpret_cast<unsigned char*>(eBin->str), eBin->len);
                    handlePropAppear(sub);
                }
            }
        }
        else if (op == 0x5335) {
            const auto* eCount = safeEl(pkt, 0);
            if (eCount == nullptr || eCount->type != T_SHORT) {
                return;
            }
            int idx = 1;
            for (unsigned short i = 0; i < eCount->word16; ++i) {
                const auto* eType = safeEl(pkt, idx++);
                const auto* eId = safeEl(pkt, idx++);
                if (eType == nullptr || eId == nullptr) {
                    break;
                }
                if (eType->type == T_SHORT && eType->word16 == 0xA1 && eId->type == T_LONG) {
                    handlePropDisappear(static_cast<uint64_t>(eId->ID));
                }
            }
        }
        else if (op == 0x9090 || op == 0x9091) {
            handleEffect(pkt);
        }
    }

    void RainCloudTracker::handlePropAppear(CMabiPacket& packet) {
        const auto* eEntityId = safeEl(packet, 0);
        const auto* eClassId = safeEl(packet, 1);
        if (eEntityId == nullptr || eEntityId->type != T_LONG ||
            eClassId == nullptr || eClassId->type != T_INT)
        {
            return;
        }

        const uint64_t propId = static_cast<uint64_t>(eEntityId->ID);
        const uint32_t classId = eClassId->int32;

        // Rain Casting spawns dynamic server prop ClassID 280 (0x118, entity prefix 0x00A1...).
        if (classId != rainCloudPropClassId || (propId >> 48) != 0xA1) {
            return;
        }

        // Server prop layout: 0=EntityId, 1=ClassId, 2=Name, 3=Title, 4=PropInfo(BIN),
        // 5=State, 6=UnknownLong, 7=HasXml(BYTE), 8=Xml(STRING if HasXml != 0).
        const auto* eInfo = safeEl(packet, 4);
        if (eInfo == nullptr || eInfo->type != T_BIN || eInfo->str == nullptr ||
            eInfo->len < static_cast<int>(sizeof(PropInfo)))
        {
            return;
        }

        PropInfo info{};
        memcpy(&info, eInfo->str, sizeof(PropInfo));

        string xml;
        if (const auto* eHasXml = safeEl(packet, 7); eHasXml != nullptr && eHasXml->type == T_BYTE && eHasXml->byte8 != 0) {
            if (const auto* eXml = safeEl(packet, 8); eXml != nullptr && eXml->type == T_STRING && eXml->str != nullptr) {
                xml = eXml->str;
            }
        }

        const auto now = Clock::now();
        lock_guard<mutex> lock(m_mutex);

        m_recentProps[propId] = RecentProp{
            propId,
            info.Region,
            info.X,
            info.Altitude,
            info.Y,
            now
        };

        // If an 0xA3 packet already arrived before position was known, attach position now.
        if (auto it = m_clouds.find(propId); it != m_clouds.end()) {
            it->second.region = info.Region;
            it->second.x = info.X;
            it->second.y = info.Altitude;
            it->second.z = info.Y;
            it->second.hasPos = true;
            if (m_localCasterCloud.active && m_localCasterCloud.propId == propId) {
                m_localCasterCloud.region = info.Region;
                m_localCasterCloud.x = info.X;
                m_localCasterCloud.y = info.Altitude;
                m_localCasterCloud.z = info.Y;
                m_localCasterCloud.hasPos = true;
            }
        }

        // If we walked into view of an already-active cloud, its XML already holds
        // cloud_making, cloud_effect, cloud_duration, cloud_range, cloud_time (pleione::CProp::OnCreate).
        if (!xml.empty()) {
            string isCloud;
            if (parseXmlAttr(xml, "cloud_making", isCloud) &&
                (containsIgnoreCase(isCloud, "true") || isCloud == "1"))
            {
                string effectStr, rangeStr, durStr, timeStr;
                parseXmlAttr(xml, "cloud_effect", effectStr);
                parseXmlAttr(xml, "cloud_range", rangeStr);
                parseXmlAttr(xml, "cloud_duration", durStr);
                parseXmlAttr(xml, "cloud_time", timeStr);

                uint32_t range = rangeStr.empty() ? 0u : static_cast<uint32_t>(strtoul(rangeStr.c_str(), nullptr, 10));
                uint64_t durMs = durStr.empty() ? 0ull : _strtoui64(durStr.c_str(), nullptr, 10);
                uint64_t startGlobal = timeStr.empty() ? 0ull : _strtoui64(timeStr.c_str(), nullptr, 10);

                if (range > 0 && durMs > 0) {
                    uint64_t remainMs = durMs;
                    uint64_t nowGlobal = getGlobalTimeSafe();
                    if (startGlobal > 0 && nowGlobal > 0) {
                        uint64_t endGlobal = startGlobal + durMs;
                        if (nowGlobal >= endGlobal) {
                            return; // Already expired
                        }
                        remainMs = min<uint64_t>(endGlobal - nowGlobal, durMs);
                    }

                    uint64_t elapsedMs = (durMs > remainMs) ? (durMs - remainMs) : 0ull;
                    ActiveCloud& cloud = m_clouds[propId];
                    cloud.propId = propId;
                    cloud.region = info.Region;
                    cloud.x = info.X;
                    cloud.y = info.Altitude;
                    cloud.z = info.Y;
                    cloud.hasPos = true;
                    cloud.radius = static_cast<float>(range);
                    if (!effectStr.empty()) {
                        cloud.effect = effectStr;
                    }
                    cloud.durationMs = static_cast<uint32_t>(durMs);
                    cloud.createdAt = now - chrono::milliseconds(elapsedMs);
                    cloud.expiresAt = now + chrono::milliseconds(remainMs);
                }
            }
        }
    }

    void RainCloudTracker::handlePropDisappear(uint64_t propId) {
        if (propId == 0) {
            return;
        }
        lock_guard<mutex> lock(m_mutex);
        m_recentProps.erase(propId);
        m_clouds.erase(propId);
        // Intentionally do NOT clear m_localCasterCloud here: if the caster walks out of
        // prop draw distance in the same region, the server sends PropDisappears even though
        // the cloud is still active. m_localCasterCloud clears on expiry, region change, or recast.
    }

    void RainCloudTracker::handleEffect(CMabiPacket& packet) {
        const int op = packet.GetOP();
        const int base = (op == 0x9091) ? 1 : 0;
        const auto* eType = safeEl(packet, base);
        if (eType == nullptr || eType->type != T_INT) {
            return;
        }

        const uint32_t effectType = eType->int32;
        const uint64_t recvId = static_cast<uint64_t>(packet.GetReciverId());
        const auto now = Clock::now();

        if (effectType == 0xA2) {
            // CSkillCloudMaking OnPreparing / OnProcessing / OnCanceling / OnLeaveProcessing
            const auto* eStr = safeEl(packet, base + 1);
            const auto* eAct = safeEl(packet, base + 2);
            const auto* eDelay = safeEl(packet, base + 3);
            const auto* eRange = safeEl(packet, base + 4);
            if (eStr == nullptr || eStr->type != T_STRING || eStr->str == nullptr ||
                eAct == nullptr || eAct->type != T_BYTE)
            {
                return;
            }

            const string effStr = eStr->str;
            const uint8_t action = eAct->byte8;
            const uint32_t delayMs = (eDelay != nullptr && eDelay->type == T_INT) ? eDelay->int32 : 0u;
            const uint32_t range = (eRange != nullptr && eRange->type == T_INT) ? eRange->int32 : 0u;

            lock_guard<mutex> lock(m_mutex);
            RecentCast& rc = m_recentCasts[recvId];
            rc.casterId = recvId;
            rc.effect = effStr;
            if (range > 0) {
                rc.range = static_cast<float>(range);
            }
            if (delayMs > 0) {
                rc.delayMs = delayMs;
            }
            rc.isFire = containsIgnoreCase(effStr, "/fire/");
            rc.isActive = (action == 1);
            rc.updatedAt = now;
            return;
        }

        if (effectType == 0xA3) {
            // CSkillCloudMaking::OnCompleting -> prop PlayEffect(0xA3, effectStr, durationMs, range)
            const auto* eStr = safeEl(packet, base + 1);
            const auto* eDur = safeEl(packet, base + 2);
            const auto* eRange = safeEl(packet, base + 3);
            if (eStr == nullptr || eStr->type != T_STRING || eStr->str == nullptr ||
                eDur == nullptr || eDur->type != T_INT ||
                eRange == nullptr || eRange->type != T_INT)
            {
                return;
            }

            const string effStr = eStr->str;
            const uint32_t durMs = eDur->int32;
            const uint32_t range = eRange->int32;
            if (durMs == 0 || range == 0) {
                return;
            }

            lock_guard<mutex> lock(m_mutex);

            ActiveCloud& cloud = m_clouds[recvId];
            cloud.propId = recvId;
            cloud.effect = effStr;
            cloud.radius = static_cast<float>(range);
            cloud.durationMs = durMs;
            cloud.createdAt = now;
            cloud.expiresAt = now + chrono::milliseconds(durMs);

            if (auto pit = m_recentProps.find(recvId); pit != m_recentProps.end()) {
                cloud.region = pit->second.region;
                cloud.x = pit->second.x;
                cloud.y = pit->second.y;
                cloud.z = pit->second.z;
                cloud.hasPos = true;
            }

            // Try to attribute to a caster who just finished Rain Casting (0xA2 /fire/) with matching range.
            uint64_t bestCaster = 0;
            int64_t bestAgeMs = 15000;
            for (const auto& [cid, rc] : m_recentCasts) {
                auto ageMs = chrono::duration_cast<chrono::milliseconds>(now - rc.updatedAt).count();
                if (ageMs < 0 || ageMs > 15000) {
                    continue;
                }
                if (rc.range > 0.0f && fabsf(rc.range - cloud.radius) > 2.0f) {
                    continue;
                }
                // Prefer the most recent matching cast (especially /fire/).
                int64_t score = ageMs + (rc.isFire ? 0 : 2000);
                if (score < bestAgeMs) {
                    bestAgeMs = score;
                    bestCaster = cid;
                }
            }

            if (bestCaster != 0) {
                cloud.casterId = bestCaster;
                if (m_lastLocalId != 0 && bestCaster == m_lastLocalId) {
                    cloud.isLocalCaster = true;
                    m_localCasterCloud.active = true;
                    m_localCasterCloud.propId = cloud.propId;
                    m_localCasterCloud.region = cloud.region != 0 ? cloud.region : m_lastRegion;
                    m_localCasterCloud.x = cloud.x;
                    m_localCasterCloud.y = cloud.y;
                    m_localCasterCloud.z = cloud.z;
                    m_localCasterCloud.hasPos = cloud.hasPos;
                    m_localCasterCloud.radius = cloud.radius;
                    m_localCasterCloud.effect = cloud.effect;
                    m_localCasterCloud.durationMs = cloud.durationMs;
                    m_localCasterCloud.createdAt = cloud.createdAt;
                    m_localCasterCloud.expiresAt = cloud.expiresAt;
                }
            }
        }
    }

    void RainCloudTracker::syncWithWorld(void* localChar, uint64_t localId, int32_t localRegion,
        float myX, float myY, float myZ, int localSkillLevel,
        bool cond74Active, const string& cond74Meta)
    {
        (void)localChar;
        (void)myY;

        ensureGameApis();
        const auto now = Clock::now();

        if (localRegion == 0) {
            localRegion = currentRegionId();
        }

        // First collect any prop IDs that need live lookup outside the lock?
        // Standard.dll lookups are fast main-thread reads; do them safely under a small snapshot.
        vector<uint64_t> needPosIds;
        vector<uint64_t> verifyNearIds;
        {
            lock_guard<mutex> lock(m_mutex);

            if (localId != 0 && localId != m_lastLocalId) {
                m_lastLocalId = localId;
                m_localCasterCloud = {};
            }

            if (localRegion != 0 && m_lastRegion != 0 && localRegion != m_lastRegion) {
                m_clouds.clear();
                m_recentProps.clear();
                m_recentCasts.clear();
                m_localCasterCloud = {};
            }
            if (localRegion != 0) {
                m_lastRegion = localRegion;
            }

            // Prune expired clouds and stale caches.
            const bool doVerify = (now - m_lastPropVerify) >= chrono::milliseconds(250);
            if (doVerify) {
                m_lastPropVerify = now;
            }
            for (auto it = m_clouds.begin(); it != m_clouds.end();) {
                if (now > it->second.expiresAt + chrono::milliseconds(1000)) {
                    it = m_clouds.erase(it);
                }
                else {
                    if (!it->second.hasPos) {
                        needPosIds.push_back(it->first);
                    }
                    else if (doVerify && now - it->second.createdAt > chrono::seconds(2)) {
                        float dx = it->second.x - myX;
                        float dz = it->second.z - myZ;
                        if (dx * dx + dz * dz < 1800.0f * 1800.0f) {
                            verifyNearIds.push_back(it->first);
                        }
                    }
                    ++it;
                }
            }

            for (auto it = m_recentProps.begin(); it != m_recentProps.end();) {
                if (now - it->second.seenAt > chrono::seconds(30)) {
                    it = m_recentProps.erase(it);
                }
                else {
                    ++it;
                }
            }

            for (auto it = m_recentCasts.begin(); it != m_recentCasts.end();) {
                if (now - it->second.updatedAt > chrono::seconds(20)) {
                    it = m_recentCasts.erase(it);
                }
                else {
                    ++it;
                }
            }

            if (m_localCasterCloud.active) {
                if (now >= m_localCasterCloud.expiresAt) {
                    m_localCasterCloud = {};
                }
                else if (localSkillLevel >= 0 && localSkillLevel <= 15) {
                    m_localCasterCloud.knownSkillLevel = localSkillLevel;
                }
            }
        }

        // Resolve missing positions via live Standard.dll stdapi_FindProp.
        struct ResolvedProp {
            uint64_t propId;
            bool exists;
            int32_t region;
            float x, y, z;
        };
        vector<ResolvedProp> resolved;
        resolved.reserve(needPosIds.size() + verifyNearIds.size());

        for (uint64_t pid : needPosIds) {
            ResolvedProp rp{ pid, false, 0, 0.0f, 0.0f, 0.0f };
            rp.exists = queryLivePropSafe(pid, rp.region, rp.x, rp.y, rp.z);
            resolved.push_back(rp);
        }

        vector<uint64_t> goneIds;
        if (g_apis.findProp != nullptr) {
            for (uint64_t pid : verifyNearIds) {
                int32_t r = 0;
                float x = 0.0f, y = 0.0f, z = 0.0f;
                if (!queryLivePropSafe(pid, r, x, y, z)) {
                    goneIds.push_back(pid);
                }
            }
        }

        // Apply resolutions + correlate caster attribution via Condition 74 meta and nearby casters.
        lock_guard<mutex> lock(m_mutex);

        for (const auto& rp : resolved) {
            if (!rp.exists) {
                continue;
            }
            if (auto it = m_clouds.find(rp.propId); it != m_clouds.end()) {
                it->second.region = rp.region;
                it->second.x = rp.x;
                it->second.y = rp.y;
                it->second.z = rp.z;
                it->second.hasPos = true;
                if (m_localCasterCloud.active && m_localCasterCloud.propId == rp.propId) {
                    m_localCasterCloud.region = rp.region;
                    m_localCasterCloud.x = rp.x;
                    m_localCasterCloud.y = rp.y;
                    m_localCasterCloud.z = rp.z;
                    m_localCasterCloud.hasPos = true;
                }
            }
        }

        for (uint64_t pid : goneIds) {
            m_clouds.erase(pid);
        }

        // Refine caster attribution for newly spawned clouds using live caster positions.
        for (auto& [pid, cloud] : m_clouds) {
            if (cloud.casterId == 0 && cloud.hasPos && now - cloud.createdAt <= chrono::seconds(4)) {
                float bestDistSq = 280.0f * 280.0f;
                uint64_t matchedCaster = 0;
                for (const auto& [cid, rc] : m_recentCasts) {
                    if (rc.range > 0.0f && fabsf(rc.range - cloud.radius) > 2.0f) {
                        continue;
                    }
                    void* ch = (cid == localId) ? ground::localCharacter() : ground::findCharacter(cid);
                    float cx = 0.0f, cy = 0.0f, cz = 0.0f;
                    if (ch != nullptr && ground::feetPosition(ch, cx, cy, cz)) {
                        float dx = cx - cloud.x;
                        float dz = cz - cloud.z;
                        float d2 = dx * dx + dz * dz;
                        if (d2 < bestDistSq) {
                            bestDistSq = d2;
                            matchedCaster = cid;
                        }
                    }
                }
                if (matchedCaster != 0) {
                    cloud.casterId = matchedCaster;
                }
            }

            if (localId != 0 && cloud.casterId == localId) {
                cloud.isLocalCaster = true;
            }

            // If we are standing inside a cloud and Condition 74's meta matches our own localId,
            // tag this cloud as our own (covers cases where we walked back into our own cloud
            // or 0xA2 was missed).
            if (cond74Active && localId != 0 && !cond74Meta.empty() &&
                casterIdMatchesMeta(localId, cond74Meta) && cloud.hasPos)
            {
                float dx = myX - cloud.x;
                float dz = myZ - cloud.z;
                float lim = cloud.radius + 80.0f;
                if (dx * dx + dz * dz <= lim * lim) {
                    cloud.casterId = localId;
                    cloud.isLocalCaster = true;
                }
            }

            // Keep m_localCasterCloud synced to our newest active cloud.
            if (cloud.isLocalCaster && now < cloud.expiresAt) {
                if (!m_localCasterCloud.active ||
                    m_localCasterCloud.propId == cloud.propId ||
                    cloud.createdAt > m_localCasterCloud.createdAt)
                {
                    m_localCasterCloud.active = true;
                    m_localCasterCloud.propId = cloud.propId;
                    m_localCasterCloud.region = cloud.region != 0 ? cloud.region : m_lastRegion;
                    m_localCasterCloud.x = cloud.x;
                    m_localCasterCloud.y = cloud.y;
                    m_localCasterCloud.z = cloud.z;
                    m_localCasterCloud.hasPos = cloud.hasPos;
                    m_localCasterCloud.radius = cloud.radius;
                    m_localCasterCloud.effect = cloud.effect;
                    m_localCasterCloud.durationMs = cloud.durationMs;
                    m_localCasterCloud.createdAt = cloud.createdAt;
                    m_localCasterCloud.expiresAt = cloud.expiresAt;
                    if (localSkillLevel >= 0 && localSkillLevel <= 15) {
                        m_localCasterCloud.knownSkillLevel = localSkillLevel;
                    }
                }
            }
        }
    }

    vector<RainCloudTracker::ActiveCloud> RainCloudTracker::getActiveClouds() const {
        const auto now = Clock::now();
        lock_guard<mutex> lock(m_mutex);
        vector<ActiveCloud> out;
        out.reserve(m_clouds.size());
        for (const auto& [pid, c] : m_clouds) {
            if (c.hasPos && c.radius > 0.0f && now < c.expiresAt) {
                out.push_back(c);
            }
        }
        return out;
    }

    bool RainCloudTracker::findCoveringCloud(float myX, float myZ, uint64_t localId,
        const string& cond74Meta, ActiveCloud& outCloud) const
    {
        const auto now = Clock::now();
        lock_guard<mutex> lock(m_mutex);

        bool found = false;
        int bestScore = -1;
        float bestRem = -1.0f;

        for (const auto& [pid, c] : m_clouds) {
            if (!c.hasPos || c.radius <= 0.0f || now >= c.expiresAt) {
                continue;
            }
            float dx = myX - c.x;
            float dz = myZ - c.z;
            // Allow a small margin for server/client position sync latency.
            float lim = c.radius + 60.0f;
            if (dx * dx + dz * dz > lim * lim) {
                continue;
            }

            int score = 0;
            if (!cond74Meta.empty() && casterIdMatchesMeta(c.casterId, cond74Meta)) {
                score += 100;
            }
            else if (localId != 0 && c.isLocalCaster && casterIdMatchesMeta(localId, cond74Meta)) {
                score += 100;
            }
            if (containsIgnoreCase(c.effect, "/lightning/")) {
                score += 30;
            }
            else if (containsIgnoreCase(c.effect, "/rain/")) {
                score += 20;
            }

            float rem = chrono::duration<float>(c.expiresAt - now).count();
            if (!found || score > bestScore || (score == bestScore && rem > bestRem)) {
                found = true;
                bestScore = score;
                bestRem = rem;
                outCloud = c;
            }
        }

        return found;
    }

    bool RainCloudTracker::getLocalCasterCloud(LocalCasterCloud& outCloud) const {
        const auto now = Clock::now();
        lock_guard<mutex> lock(m_mutex);
        if (!m_localCasterCloud.active || now >= m_localCasterCloud.expiresAt) {
            return false;
        }
        outCloud = m_localCasterCloud;
        return true;
    }

    RainCloudTracker::RainCloudBenefits RainCloudTracker::computeBenefits(
        const string& effect, float radius, int knownSkillLevel)
    {
        RainCloudBenefits b{};

        // 1. Exact rank known (your own cloud).
        if (knownSkillLevel >= 0 && knownSkillLevel <= 15) {
            b.knownSkillLevel = knownSkillLevel;
            float weather = kWeatherByLevel[knownSkillLevel];
            float rainPct = rainAmountPctFromWeather(weather);
            int wc = kWaterCannonPctByLevel[knownSkillLevel];

            b.wcBonusMinPct = wc;
            b.wcBonusMaxPct = wc;
            b.rainMinPct = rainPct;
            b.rainMaxPct = rainPct;

            if (knownSkillLevel == 0) {
                b.tier = WeatherTier::Cloudy;
                b.synthBonusPct = 0;
                b.hasThunderBonus = false;
            }
            else if (knownSkillLevel == 15) {
                b.tier = WeatherTier::Thunderstorm;
                b.synthBonusPct = 20;
                b.hasThunderBonus = true;
            }
            else {
                b.tier = WeatherTier::Rain;
                b.synthBonusPct = 10;
                b.hasThunderBonus = false;
            }
            return b;
        }

        // 2. Other player's cloud: infer exact or narrowed band from cloud_effect + cloud_range.
        bool isLightning = containsIgnoreCase(effect, "/lightning/");
        bool isRain = containsIgnoreCase(effect, "/rain/");
        bool isWhite = containsIgnoreCase(effect, "/white/");

        if (isLightning) {
            // Only Rank 1 (level 15) produces Var3 == 2.0 -> /lightning/.
            return computeBenefits(effect, radius, 15);
        }

        if (!isRain && !effect.empty()) {
            // Only Novice (level 0) produces /white/cloud/ without /rain/.
            return computeBenefits(effect, radius, 0);
        }

        // Rain tier (Ranks F..2)
        b.tier = WeatherTier::Rain;
        b.synthBonusPct = 10;
        b.hasThunderBonus = false;

        if (isWhite) {
            // _GetEffectColor: levels 1..3 (Ranks F..D) are /white/ + /rain/.
            b.wcBonusMinPct = 5;
            b.wcBonusMaxPct = 5;
            b.rainMinPct = rainAmountPctFromWeather(kWeatherByLevel[1]); // 0.2%
            b.rainMaxPct = rainAmountPctFromWeather(kWeatherByLevel[3]); // 8.2%
            return b;
        }

        // /black/ + /rain/ covers Ranks C..2 (levels 4..14).
        // Base radius is 300 (rC..rA), 400 (r9..r6), 500 (r5..r2), multiplied by (>= 1.0x) Alchemy
        // Mastery / elemental alchemy bonuses. Because the multiplier is always >= 1.0 but can exceed
        // 1.75x when multiple alchemy masteries stack, only lower-bound radius thresholds are safe.
        int minLv = 4;
        int maxLv = 14;
        if (radius > 0.0f && radius < 399.5f) {
            // Base 400 is at least 400, so < 400 guarantees base 300 (rC..rA).
            maxLv = 6;
        }
        else if (radius > 0.0f && radius < 499.5f) {
            // Base 500 is at least 500, so < 500 guarantees at most base 400 (rC..r6).
            maxLv = 10;
        }

        b.wcBonusMinPct = kWaterCannonPctByLevel[minLv];
        b.wcBonusMaxPct = kWaterCannonPctByLevel[maxLv];
        b.rainMinPct = rainAmountPctFromWeather(kWeatherByLevel[minLv]);
        b.rainMaxPct = rainAmountPctFromWeather(kWeatherByLevel[maxLv]);
        return b;
    }

    const char* RainCloudTracker::rankLabel(int skillLevel) {
        static constexpr const char* kLabels[16] = {
            "Novice", "Rank F", "Rank E", "Rank D", "Rank C", "Rank B", "Rank A",
            "Rank 9", "Rank 8", "Rank 7", "Rank 6", "Rank 5", "Rank 4", "Rank 3",
            "Rank 2", "Rank 1"
        };
        if (skillLevel < 0 || skillLevel > 15) {
            return "Unknown";
        }
        return kLabels[skillLevel];
    }
}

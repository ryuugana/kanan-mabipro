#include "PickUpItems.hpp"

#include <Windows.h>

#include <imgui.h>

#include <algorithm>
#include <cstring>
#include <string>
#include <vector>

#include "Kanan.hpp"
#include "Log.hpp"

using namespace std;

namespace kanan {
    namespace {
        // ---------------------------------------------------------------------------------------
        // The game's own "items near a spot" query.
        //
        // core::stdapi_FindItemInDist walks the item manager, keeps the items that are lying on
        // the ground (IItem + 0xBC set) in the given region within the 2D distance and pushes
        // their 64-bit object ids (top 16 bits 0x50) into the vector. It is the same call the
        // pet AI makes to look for things to pick up.
        //
        //   void stdapi_FindItemInDist(stlpx_std::vector<u64>& out, ulong region, ulong x,
        //                              ulong y, float distance);   __cdecl
        //
        using FindItemInDistFn = void(__cdecl*)(void* out, uint32_t region, uint32_t x, uint32_t y, float distance);

        // core::stdapi_FindCharacter(u64 id): the character object for an object id (0 if gone).
        using FindCharacterFn = void*(__cdecl*)(uint64_t id);

        // core::stdapi_FindItem(u64 id): the item object for an object id (0 if gone).
        using FindItemFn = void*(__cdecl*)(uint64_t id);

        FindItemInDistFn g_findItemInDist{ nullptr };
        FindCharacterFn g_findCharacter{ nullptr };
        FindItemFn g_findItem{ nullptr };

        // The local character id rides at CInterfaceMgr + 0x120 (700.2; 606.1 was +0xC0).
        //
        // 700.2 Pleione.dll no longer exports TSingleton<CInterfaceMgr>::s_pInstanceBlock (its
        // export table only has 48 symbols: CPleione/CAccount/CGameOptionMgr/CUrlMgr/...), but the
        // 8-byte pointer variable still lives at Pleione+0xD40178 (RVA 0xD40178): its TSingleton
        // ctor FUN_18002e6c8 stores the allocated CInterfaceMgr there, and CUISkillMgr::UseSkill
        // (0x1805A9CD6) reads [Pleione+0xD40178] then [rcx+0x120] for the local character id.
        constexpr uintptr_t interfaceMgrBlock = 0xD40178;
        constexpr uintptr_t interfaceMgrMyId = 0x120;
        uintptr_t* g_interfaceMgr{ nullptr };

        // mint::CMessage / CVirtualMachine: the pieces SkillHotkey uses to post a command to the
        // client's own character.
        //
        // 700.2 x64: CMessage is 0x18 bytes (vtable +0x00, dword +0x08, ptr +0x10) and the
        // imports use the plain x64 calling convention - no hidden "edx" argument any more:
        //   CMessage(unsigned op, u64 id)          -> rcx=msg, edx=op, r8=id
        //   CMessage::WriteU64(u64)                -> rcx=msg, rdx=value
        //   CMessage(const CMessage&)              -> rcx=dst, rdx=src
        //   ~CMessage()                            -> rcx=msg
        //   CVirtualMachine::Send(u64, CMessage)   -> rcx=vm, rdx=receiver, r8=&msg (by-value copy)
        struct RawMessage {
            uint64_t words[3];
        };

        using CtorFn = void(__fastcall*)(void* msg, uint32_t op, uint64_t id);
        using WriteU64Fn = void*(__fastcall*)(void* msg, uint64_t value);
        using CopyFn = void*(__fastcall*)(void* dst, const void* src);
        using DtorFn = void(__fastcall*)(void* msg);
        using SendFn = bool(__fastcall*)(void* vm, uint64_t receiver, void* msg);
        using InstanceFn = void*(__cdecl*)();

        CtorFn g_ctor{ nullptr };
        WriteU64Fn g_writeU64{ nullptr };
        CopyFn g_copy{ nullptr };
        DtorFn g_dtor{ nullptr };
        SendFn g_send{ nullptr };
        InstanceFn g_instance{ nullptr };

        // stlpx_std::vector<u64> is the usual three pointers. Pointing it at our own buffer keeps
        // its push_back from growing through the game's allocator.
        struct PickupVector {
            uint64_t* begin;
            uint64_t* end;
            uint64_t* cap;
        };

        // CCharacter fields (700.2 x64): +0xA8 -> core::IParameter (CCharacter vtable slot 14
        // reads [rcx+0xA8]; 606.1 was +0x88). IParameterBase2's own exported getters give the
        // parameter fields: GetRegionId reads +0x120, GetPositionX +0x130, GetPositionY +0x140
        // (Standard.dll 700.2: 0x18003EAF4 / 0x18003EA6E / 0x18003EA76; 606.1 +0xAC/+0xB8/+0xC4).
        constexpr uintptr_t characterParameter = 0xA8;
        constexpr uintptr_t parameterRegion = 0x120;
        constexpr uintptr_t parameterX = 0x130;
        constexpr uintptr_t parameterY = 0x140;

        // The character's own position getter (CCharacter vtable slot 117, byte 0x3A8 =
        // FUN_1801bad5c: fills float[4], x at 0, z at 2) and region getter (slot 115, byte 0x398
        // = FUN_1801bad18). Verified against the 700.2 CCharacter vtable 0x18089e538; the old
        // source's 0x1FC/4 and 500/4 constants point at 127/125, not at these slots (in 606.1
        // GetPosition/GetRegion were also slots 117/115).
        using GetPositionFn = void(__fastcall*)(void* character, float* out);
        using GetRegionFn = int(__fastcall*)(void* character);
        constexpr size_t vtblGetPosition = 0x3A8 / 8;
        constexpr size_t vtblGetRegion = 0x398 / 8;

        // The pick-up command picks the item up in place at or under 100 units (the double at
        // 0x63E1FBB8) and walks to the item first past that. Item drops land in front of the
        // character - roughly 120 to 250 units from its centre depending on where the cursor
        // points - so a 100 radius would never include even the item dropped at your feet. This
        // is the radius the hotkey collects around the player (adjustable in the UI).
        constexpr float defaultPickupRange = 100.0f;
        constexpr float minPickupRange = 50.0f;
        constexpr float maxPickupRange = 1000.0f;

        // The pick-up command a left click on a ground item ends in: CMessage(44Ah) + u64 item
        // object id. The character's command dispatcher (case 44Ah) runs the pick-up routine on
        // it: it checks the character can act, measures the distance and then picks the item up
        // (or takes the short step to it first).
        constexpr uint32_t OP_PICK_ITEM = 0x44A;
        constexpr uint64_t CLIENT_OBJECT = 0x1000000000000001ull;

        // One pick-up request every pickupIntervalMs so the client and the server have time to
        // process each one (and the item to disappear from the ground list).
        constexpr uint64_t pickupIntervalMs = 250;
        constexpr size_t maxNearby = 32;
        constexpr int maxTriesPerItem = 3;
        constexpr int maxSent = 64;

        static bool isGameForeground() {
            DWORD process{ 0 };
            const auto foreground = GetForegroundWindow();

            if (foreground == nullptr) {
                return false;
            }

            GetWindowThreadProcessId(foreground, &process);

            return process == GetCurrentProcessId();
        }

        // The local player's object id, region and (live) position. SEH-guarded.
        static bool localPosition(uint64_t& ownID, uint32_t& region, uint32_t& x, uint32_t& y) {
            if (g_interfaceMgr == nullptr || g_findCharacter == nullptr) {
                log("[PickUpItems] missing: interface manager %p, FindCharacter %p",
                    (void*)g_interfaceMgr, (void*)g_findCharacter);
                return false;
            }

            __try {
                const uintptr_t manager = *g_interfaceMgr;

                ownID = manager != 0 ? *(const uint64_t*)(manager + interfaceMgrMyId) : 0;

                if (ownID == 0) {
                    log("[PickUpItems] no local character id (interface manager %p)", (void*)manager);
                    return false;
                }

                void* character = g_findCharacter(ownID);

                if (character == nullptr) {
                    log("[PickUpItems] stdapi_FindCharacter(%016llX) returned null", (unsigned long long)ownID);
                    return false;
                }

                // The character's own position, from its vtable getter: float[4] with x at 0 and
                // z at 2. (CParameter's x/y fields are the spawn position: they never follow the
                // character as it walks, so a query around them stops finding anything once you
                // have moved.)
                const auto vtbl = *(void***)character;

                float pos[4]{ 0.0f, 0.0f, 0.0f, 0.0f };
                ((GetPositionFn)vtbl[vtblGetPosition])(character, pos);

                if (!(pos[0] > 0.0f && pos[0] < 10000000.0f && pos[2] > 0.0f && pos[2] < 10000000.0f)) {
                    log("[PickUpItems] the character position looks wrong (%.1f, %.1f)", (double)pos[0], (double)pos[2]);
                    return false;
                }

                x = (uint32_t)pos[0];
                y = (uint32_t)pos[2];

                region = (uint32_t)((GetRegionFn)vtbl[vtblGetRegion])(character);

                if (region == 0) {
                    // Fall back to the parameter's region (it doesn't move).
                    const uintptr_t parameter = *(const uintptr_t*)((uintptr_t)character + characterParameter);

                    region = parameter != 0 ? *(const uint32_t*)(parameter + parameterRegion) : 0;
                }

                if (region == 0) {
                    log("[PickUpItems] no region for the local character");
                    return false;
                }

                return true;
            }
            __except (EXCEPTION_EXECUTE_HANDLER) {
                log("[PickUpItems] access violation while reading the local character (id %016llX)",
                    (unsigned long long)ownID);
                return false;
            }
        }

        // The ground items within DISTANCE of (x, y) in region, into OUT. Returns how many.
        static size_t nearbyItems(uint32_t region, uint32_t x, uint32_t y, uint64_t* out, size_t capacity, float distance) {
            if (g_findItemInDist == nullptr || capacity == 0) {
                return 0;
            }

            PickupVector vector{ out, out, out + capacity };

            __try {
                g_findItemInDist(&vector, region, x, y, distance);
            }
            __except (EXCEPTION_EXECUTE_HANDLER) {
                vector.end = vector.begin;
            }

            size_t count = 0;

            if (vector.begin != nullptr && vector.end > vector.begin) {
                count = (size_t)(vector.end - vector.begin);
            }

            if (count == 0) {
                return 0;
            }

            if (count > capacity) {
                count = capacity;
            }

            // If the query grew the vector the buffer is no longer ours: copy the ids out.
            if (vector.begin != out) {
                memcpy(out, vector.begin, count * sizeof(uint64_t));
            }

            return count;
        }

        // Posts the pick-up command for ITEMID to our own character, the same message a left
        // click on the item produces.
        static bool sendPickupCommand(uint64_t ownID, uint64_t itemID) {
            if (g_ctor == nullptr || g_writeU64 == nullptr || g_copy == nullptr || g_dtor == nullptr ||
                g_send == nullptr || g_instance == nullptr) {
                return false;
            }

            __try {
                // mint::CMessage is 0x18 bytes in 700.2 (vtable, dword, pointer).
                alignas(8) uint8_t msg[0x18]{};

                g_ctor(msg, OP_PICK_ITEM, ownID);
                g_writeU64(msg, itemID);

                RawMessage copy{};
                g_copy(&copy, msg);

                g_send(g_instance(), CLIENT_OBJECT, &copy);
                g_dtor(msg);

                return true;
            }
            __except (EXCEPTION_EXECUTE_HANDLER) {
                return false;
            }
        }
    }

    PickUpItems::PickUpItems()
        : m_isEnabled{ false },
        m_key{},
        m_keyWasDown{ false },
        m_range{ defaultPickupRange },
        m_session{ false },
        m_lastCandidate{ 0 },
        m_candidateTries{ 0 },
        m_sentTotal{ 0 },
        m_ignored{},
        m_nextAttemptAt{ 0 }
    {
        m_key.hotkey = VK_HOME;

        // 700.2 Pleione.dll no longer exports CInterfaceMgr's
        // TSingleton<CInterfaceMgr>::s_pInstanceBlock (only CPleione's @0x180d300a8 and CAccount's
        // @0x180d300c0 are still exported). The 8-byte pointer variable is at Pleione+0xD40178.
        if (auto pleione = GetModuleHandleA("Pleione.dll")) {
            g_interfaceMgr = reinterpret_cast<uintptr_t*>((uintptr_t)pleione + interfaceMgrBlock);
        }

        // 700.2 Standard.dll exports the stdapi_* helpers by ORDINAL only (verified in the 700.2
        // export table: no names for these, in 606.1 either):
        //   stdapi_FindCharacter    ord 10603 -> 0x18020ac81 (41 bytes)
        //   stdapi_FindItemInDist   ord 10620 -> 0x18020c229 (93 bytes)
        //   stdapi_FindItem         ord 10615 -> 0x18020b6bd (44 bytes)
        // (ord 10602 / 10619 / 10614 are the 3-byte ICommonAPI* thunks just past them.)
        // The ordinals are per-build; the addresses above are the 700.2 verification anchors.
        if (auto standard = GetModuleHandleA("Standard.dll")) {
            g_findItemInDist = (FindItemInDistFn)GetProcAddress(standard, MAKEINTRESOURCEA(10620));
            g_findCharacter = (FindCharacterFn)GetProcAddress(standard, MAKEINTRESOURCEA(10603));
            g_findItem = (FindItemFn)GetProcAddress(standard, MAKEINTRESOURCEA(10615));
        }

        // mint exports: x64 mangling of the old x86 names (all still exported in 700.2).
        if (auto mint = GetModuleHandleA("Mint.dll")) {
            g_ctor = (CtorFn)GetProcAddress(mint, "??0CMessage@mint@@QEAA@K_K@Z");
            g_writeU64 = (WriteU64Fn)GetProcAddress(mint, "?WriteU64@CMessage@mint@@QEAAAEAV12@_K@Z");
            // NB: the copy ctor's mangled name ends in `AEBV01@@Z` (two @) - without the second
            // @ GetProcAddress returned null on 701.1 and sendPickupCommand() bailed at its
            // null check, so the hotkey did nothing.
            g_copy = (CopyFn)GetProcAddress(mint, "??0CMessage@mint@@QEAA@AEBV01@@Z");
            g_dtor = (DtorFn)GetProcAddress(mint, "??1CMessage@mint@@UEAA@XZ");
            g_send = (SendFn)GetProcAddress(mint, "?Send@CVirtualMachine@mint@@QEAA_N_KVCMessage@2@@Z");
            g_instance = (InstanceFn)GetProcAddress(mint,
                "?GetInstance@?$TSingleton@VCVirtualMachine@mint@@@esl@@SAAEAVCVirtualMachine@mint@@XZ");
        }

        log("[PickUpItems] interface manager %p, FindItemInDist %p, FindCharacter %p, message %p/%p/%p/%p/%p/%p",
            (void*)g_interfaceMgr, (void*)g_findItemInDist, (void*)g_findCharacter,
            (void*)g_ctor, (void*)g_writeU64, (void*)g_copy, (void*)g_dtor, (void*)g_send,
            (void*)g_instance);
    }

    void PickUpItems::onUI() {
        if (ImGui::TreeNode(getName().c_str())) {
            ImGui::TextWrapped("Press the hotkey to pick up every dropped item near your character. The pickup range below decides how far to look; the game picks an item up in place within 100 units and otherwise takes a step to it first.");
            ImGui::TextWrapped("Items farther away are left alone.");
            ImGui::Dummy(ImVec2{ 10.0f, 10.0f });

            ImGui::Checkbox("Enable Pick Up Items Hotkey", &m_isEnabled);
            ImGui::BeginDisabled(!m_isEnabled);
            m_key.Display("Hotkey", ImVec2(ImGui::GetContentRegionAvail().x - 25.0f, 25.0f));

            if (m_key.hotkey == 0) {
                ImGui::TextDisabled("No hotkey set: click the button and press a key.");
            }

            ImGui::InputFloat("Pickup range", &m_range, minPickupRange, maxPickupRange, "%.0f");
            ImGui::TextDisabled("The game picks an item up in place within 100 units; past that the character takes a step to it.");
            ImGui::EndDisabled();
            ImGui::Dummy(ImVec2{ 5.0f, 5.0f });
            ImGui::TreePop();
        }
    }

    void PickUpItems::onFrame() {
        if (!m_isEnabled || m_key.hotkey == 0) {
            m_keyWasDown = false;
            m_session = false;
            return;
        }

        // Not while the game isn't in front, or while text is being typed into Kanan's own menu.
        // The menu being open does not block the hotkey.
        const bool typingInMenu = g_kanan != nullptr && g_kanan->isUIOpen() && ImGui::GetIO().WantTextInput;

        if (!isGameForeground() || typingInMenu) {
            m_keyWasDown = false;
            return;
        }

        const bool down = (GetAsyncKeyState(m_key.hotkey) & 0x8000) != 0;

        if (down && !m_keyWasDown) {
            startPickup();
        }

        m_keyWasDown = down;

        tickPickup();
    }

    void PickUpItems::startPickup() {
        m_session = true;
        m_lastCandidate = 0;
        m_candidateTries = 0;
        m_sentTotal = 0;
        m_ignored.clear();
        m_nextAttemptAt = 0;
    }

    void PickUpItems::tickPickup() {
        if (!m_session) {
            return;
        }

        const uint64_t now = GetTickCount64();

        if (now < m_nextAttemptAt) {
            return;
        }

        m_nextAttemptAt = now + pickupIntervalMs;

        uint64_t ownID = 0;
        uint32_t region = 0;
        uint32_t x = 0;
        uint32_t y = 0;

        if (!localPosition(ownID, region, x, y)) {
            m_session = false;
            return;
        }

        if (m_sentTotal >= maxSent) {
            m_session = false;
            return;
        }

        uint64_t ids[maxNearby]{};
        const float range = m_range > 0.0f ? m_range : defaultPickupRange;
        const size_t count = nearbyItems(region, x, y, ids, maxNearby, range);

        // The next item to try: the first one that isn't one we already gave up on.
        uint64_t candidate = 0;

        for (size_t i = 0; i < count; ++i) {
            if (find(m_ignored.begin(), m_ignored.end(), ids[i]) == m_ignored.end()) {
                candidate = ids[i];
                break;
            }
        }

        if (candidate == 0) {
            m_session = false;
            return;
        }

        if (candidate != m_lastCandidate) {
            m_lastCandidate = candidate;
            m_candidateTries = 0;
        }

        if (m_candidateTries >= maxTriesPerItem) {
            // It is still lying there after several requests: leave it and try the others.
            m_ignored.push_back(candidate);
            return;
        }

        if (sendPickupCommand(ownID, candidate)) {
            ++m_candidateTries;
            ++m_sentTotal;
        }
        else {
            m_session = false;
        }
    }

    void PickUpItems::onConfigLoad(const Config& cfg) {
        m_isEnabled = cfg.get<bool>("PickUpItems.Enabled").value_or(false);
        m_key.hotkey = cfg.get<int>("PickUpItems.Key").value_or(VK_HOME);
        m_range = cfg.get<float>("PickUpItems.Range").value_or(defaultPickupRange);
        m_range = m_range < minPickupRange ? minPickupRange : (m_range > maxPickupRange ? maxPickupRange : m_range);
    }

    void PickUpItems::onConfigSave(Config& cfg) {
        cfg.set<bool>("PickUpItems.Enabled", m_isEnabled);
        cfg.set<int>("PickUpItems.Key", m_key.hotkey);
        cfg.set<float>("PickUpItems.Range", m_range);
    }
}

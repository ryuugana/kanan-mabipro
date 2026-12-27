#include <array>
#include <cstdint>
#include <cstring>
#include <vector>

#include <Windows.h>

#include "CharacterMenu.hpp"
#include "Log.hpp"
#include "MabiPacket.h"
#include "MenuLocalization.hpp"
#include "MessageMod.hpp"
#include "ViewFashion.hpp"

using namespace std;

namespace kanan {
    namespace {
        // Character menu item id. 0x83 is Follow's; 0x84 is free too (Pleione never emits,
        // labels or dispatches it). The entry goes right before Copy Name, i.e. below View
        // Equipment in the standing menu.
        constexpr uint32_t copyNameId = 0x6d;
        constexpr uint32_t viewFashionId = 0x84;

        // CCharacterPopUp fields: the object id of the character that was right-clicked (uint64).
        constexpr uintptr_t popupTargetLow = 0x158;
        constexpr uintptr_t popupTargetHigh = 0x15C;

        // CCharacter + 0x19c -> pleione::CEquipment (0x618 bytes). The applied appearance records
        // live at +0x08, 17 slots of 0x2c bytes: byte 0 = valid, +0x04 item id (class id),
        // +0x0c the state/figures dword, +0x10 knock count, +0x14/+0x18/+0x1c the three colours.
        // Only these slots are the worn items a player can see (the rest are not drawn).
        constexpr uintptr_t equipmentOffset = 0x19c;
        constexpr uintptr_t equipmentRecords = 0x08;
        constexpr uintptr_t equipmentRecordSize = 0x2c;

        struct SlotPocket {
            int slot;
            uint32_t pocket;
        };

        constexpr SlotPocket slotPockets[] = {
            { 1, 5 },   // Armor
            { 2, 8 },   // Head
            { 4, 6 },   // Glove
            { 5, 7 },   // Shoe
            { 6, 3 },   // Face
            { 7, 4 },   // Hair
            { 8, 9 },   // Robe
            { 10, 10 }, // R Hand 1
            { 11, 11 }, // R Hand 2
            { 12, 12 }, // L Hand 1
            { 13, 13 }, // L Hand 2
            { 15, 16 }, // Acc 1
            { 16, 17 }, // Acc 2
        };

        // The colour the client uses for an undyed item (standard item packet default).
        constexpr uint32_t defaultColor = 0xFF808080u;

        // The View Equipment reply. 604.2 Pleione: protocol dispatcher case 0x5be0 ->
        // handler FUN_6396e6bb; view load FUN_63bb31c5 reads U64 char id, U32 count, then per
        // item: U64 (ignored), and Standard's core::IItem::ReadMsg item stream (tag 2).
        constexpr int viewEquipmentOp = 0x5be0;

        // SItemAppearance (0x2c bytes, raw): byte 0 = pocket, +0x04 class id, +0x08/0x0c/0x10
        // the three colours, +0x14 word bundle count, +0x18 position, +0x24 figures.
        constexpr size_t appearanceSize = 0x2c;
        // SItemExtended (0x50 bytes, raw, IItem+0x3c): +0x00 flags, +0x04 price, +0x08
        // selling price, +0x10 durability, +0x30 default byte 2, +0x44 expire time (0 = none),
        // +0x48 pocketVariable default FFFFFFFF.
        constexpr size_t extendedSize = 0x50;

        using GetInstanceFn = void* (__cdecl*)();
        using GetPlayerIdFn = uint64_t (__thiscall*)(void* interfaceMgr);
        using GetCharacterFn = void* (__thiscall*)(void* interfaceMgr, uint64_t id);

        ViewFashion* g_mod = nullptr;


        GetInstanceFn g_getInterfaceMgr = nullptr;   // esl::TSingleton<pleione::CInterfaceMgr>::GetInstance
        GetPlayerIdFn g_getPlayerId = nullptr;       // pleione::CInterfaceMgr::GetPlayerId
        GetCharacterFn g_getCharacter = nullptr;     // pleione::CInterfaceMgr::GetCharacter

        struct WornItem {
            uint32_t pocket;
            uint32_t classId;
            uint32_t colors[3];
        };

        void buildAppearance(uint8_t* out, const WornItem& item) {
            memset(out, 0, appearanceSize);

            out[0] = (uint8_t)item.pocket;

            memcpy(out + 0x04, &item.classId, 4);

            for (int i = 0; i < 3; ++i) {
                const uint32_t color = item.colors[i] != 0 ? item.colors[i] : defaultColor;
                memcpy(out + 0x08 + (size_t)i * 4, &color, 4);
            }

            const uint16_t bundleCount = 1;
            memcpy(out + 0x14, &bundleCount, 2);
        }

        void buildExtended(uint8_t* out) {
            memset(out, 0, extendedSize);

            out[0x00] = 0x01;   // flags: identified (normal item name / tooltip)

            out[0x30] = 2;      // the client's own default from IItem's constructor

            const uint32_t pocketVariable = 0xFFFFFFFFu;
            memcpy(out + 0x48, &pocketVariable, 4);
        }

        // Reads the character's worn (visible) appearance records. Plain POD only, so the __try
        // guard is allowed (a function with C++ objects to unwind can't use SEH).
        bool readWornItems(void* character, WornItem* out, int maxCount, int* outCount) {
            __try {
                int count = 0;

                const auto equipment = *(const uintptr_t*)((uint8_t*)character + equipmentOffset);

                if (equipment != 0) {
                    for (int i = 0; i < (int)(sizeof(slotPockets) / sizeof(slotPockets[0])) && count < maxCount; ++i) {
                        const auto& slotPocket = slotPockets[i];
                        const auto record = equipment + equipmentRecords +
                            (uintptr_t)slotPocket.slot * equipmentRecordSize;

                        if (*(const uint8_t*)record == 0) {
                            continue;
                        }

                        const uint32_t classId = *(const uint32_t*)(record + 0x04);

                        if (classId == 0) {
                            continue;
                        }

                        WornItem& item = out[count];
                        item.pocket = slotPocket.pocket;
                        item.classId = classId;
                        item.colors[0] = *(const uint32_t*)(record + 0x14);
                        item.colors[1] = *(const uint32_t*)(record + 0x18);
                        item.colors[2] = *(const uint32_t*)(record + 0x1c);

                        ++count;
                    }
                }

                *outCount = count;
                return true;
            }
            __except (EXCEPTION_EXECUTE_HANDLER) {
                return false;
            }
        }

        // Builds the 0x5be0 reply for the target character's worn (visible) appearance records
        // and puts it on the message receive queue.
        void sendViewFashion(uint64_t targetId) {
            if (g_getInterfaceMgr == nullptr || g_getPlayerId == nullptr || g_getCharacter == nullptr) {
                return;
            }

            void* interfaceMgr = g_getInterfaceMgr();

            if (interfaceMgr == nullptr) {
                return;
            }

            const uint64_t localId = g_getPlayerId(interfaceMgr);
            void* character = g_getCharacter(interfaceMgr, targetId);

            if (character == nullptr) {
                log("[ViewFashion] Character %016llX not found", (unsigned long long)targetId);
                return;
            }

            constexpr int maxWorn = (int)(sizeof(slotPockets) / sizeof(slotPockets[0]));

            WornItem wornBuf[maxWorn]{};
            int wornCount = 0;

            if (!readWornItems(character, wornBuf, maxWorn, &wornCount)) {
                log("[ViewFashion] Failed to read the character's equipment");
                return;
            }

            array<uint8_t, appearanceSize> appearances[maxWorn]{};
            array<uint8_t, extendedSize> extendeds[maxWorn]{};

            vector<PacketData> elements;
            elements.reserve(4 + (size_t)wornCount * 7);

            auto addByte = [&](uint8_t value) {
                PacketData d{};
                d.type = T_BYTE;
                d.byte8 = value;
                elements.push_back(d);
            };

            auto addInt = [&](uint32_t value) {
                PacketData d{};
                d.type = T_INT;
                d.int32 = value;
                elements.push_back(d);
            };

            auto addLong = [&](uint64_t value) {
                PacketData d{};
                d.type = T_LONG;
                d.ID = (__int64)value;
                elements.push_back(d);
            };

            auto addString = [&](const char* value) {
                PacketData d{};
                d.type = T_STRING;
                d.str = (char*)value;
                elements.push_back(d);
            };

            auto addBin = [&](void* data, int size) {
                PacketData d{};
                d.type = T_BIN;
                d.str = (char*)data;
                d.len = size;
                elements.push_back(d);
            };

            // Handler: U8 flag == 1, then the view load reads U64 target char id, U32 count,
            // then the items. (The handler reads the target id from a copy of the message, so
            // the message itself only carries it once.)
            addByte(1);
            addLong(targetId);
            addInt((uint32_t)wornCount);

            for (int i = 0; i < wornCount; ++i) {
                buildAppearance(appearances[i].data(), wornBuf[i]);
                buildExtended(extendeds[i].data());

                addLong(0);                                   // read and ignored by the load method
                addByte(2);                                   // IItem::ReadMsg tag: normal item
                addBin(appearances[i].data(), (int)appearanceSize);
                addBin(extendeds[i].data(), (int)extendedSize);
                addString("");                                // metadata (empty)
                addByte(0);                                   // no extra blobs
                addLong(0);                                   // item uid (informational)
            }

            CMabiPacket packet;
            packet.SetOP(viewEquipmentOp);
            packet.SetReciverId((__int64)localId);

            unsigned char* raw = nullptr;
            const int length = packet.BuildPacket(&raw, viewEquipmentOp, (__int64)localId,
                elements.data(), (int)elements.size());

            if (raw == nullptr || length <= 0) {
                log("[ViewFashion] Failed to build the packet");
                return;
            }

            MabiMessage message{};
            message.buffer = raw;
            message.size = length;

            // The queue takes ownership of the buffer (it deletes it after posting) and the
            // game's own 0x5be0 handler runs on the next frame's virtual machine process.
            AddToRecvQ(message);

            log("[ViewFashion] Sent the view-equipment reply for %016llX (%d items, %d bytes)",
                (unsigned long long)targetId, wornCount, length);
        }
    }

    ViewFashion::ViewFashion() {
        g_mod = this;

        if (auto pleione = GetModuleHandleA("Pleione.dll")) {
            g_getInterfaceMgr = (GetInstanceFn)GetProcAddress(pleione,
                "?GetInstance@?$TSingleton@VCInterfaceMgr@pleione@@@esl@@SAAAVCInterfaceMgr@pleione@@XZ");
            g_getPlayerId = (GetPlayerIdFn)GetProcAddress(pleione,
                "?GetPlayerId@CInterfaceMgr@pleione@@QAE_KXZ");
            g_getCharacter = (GetCharacterFn)GetProcAddress(pleione,
                "?GetCharacter@CInterfaceMgr@pleione@@QAEPAVCCharacter@2@_K@Z");
        }

        addCharacterMenuBuildCallback(&ViewFashion::menuBuildCallback);
        addCharacterMenuDispatchCallback(&ViewFashion::dispatchCallback);


        log("[ViewFashion] interface %s, player id %s, character %s, menu %s",
            g_getInterfaceMgr != nullptr ? "found" : "missing",
            g_getPlayerId != nullptr ? "found" : "missing",
            g_getCharacter != nullptr ? "found" : "missing",
            characterMenuAvailable() ? "hooked" : "missing");
    }

    ViewFashion::~ViewFashion() {
        g_mod = nullptr;
    }

    bool ViewFashion::isAvailable() const {
        return characterMenuAvailable() &&
            g_getInterfaceMgr != nullptr && g_getPlayerId != nullptr && g_getCharacter != nullptr;
    }

    void ViewFashion::menuBuildCallback(void* list) {
        if (g_mod == nullptr || !g_mod->m_enabled.load(std::memory_order_relaxed)) {
            return;
        }

        // Only the character menu has Copy Name in it (and the entry goes just above it, i.e.
        // below View Equipment when the game offers that).
        if (characterMenuFindItem(list, copyNameId) == nullptr) {
            return;
        }

        characterMenuInsertItem(list, viewFashionId, L"View Fashion",
            characterMenuFindItem(list, copyNameId));
    }

    bool ViewFashion::dispatchCallback(void* popup, uint32_t id) {
        if (g_mod == nullptr || id != viewFashionId || !g_mod->m_enabled.load(std::memory_order_relaxed)) {
            return false;
        }

        __try {
            const uint32_t low = *(uint32_t*)((uint8_t*)popup + popupTargetLow);
            const uint32_t high = *(uint32_t*)((uint8_t*)popup + popupTargetHigh);
            sendViewFashion(((uint64_t)high << 32) | low);
        }
        __except (EXCEPTION_EXECUTE_HANDLER) {
        }

        return true;
    }

    void ViewFashion::onPatchUI() {
        if (!isAvailable()) {
            return;
        }

        bool enabled = m_enabled.load(std::memory_order_relaxed);

        if (drawModToggleCheckbox("View Fashion", enabled)) {
            m_enabled.store(enabled, std::memory_order_relaxed);
        }
    }

    void ViewFashion::onConfigLoad(const Config& cfg) {
        m_enabled.store(cfg.get<bool>("ViewFashion.Enabled").value_or(true), std::memory_order_relaxed);
    }

    void ViewFashion::onConfigSave(Config& cfg) {
        cfg.set<bool>("ViewFashion.Enabled", m_enabled.load(std::memory_order_relaxed));
    }
}

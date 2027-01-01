#include <Scan.hpp>
#include <String.hpp>

#include "GroundDrawing.hpp"
#include "Log.hpp"
#include "Game.hpp"
#include <Module.hpp>

using namespace std;

namespace kanan {
    // 700.2 x64 anchors (see recon/G4.md):
    // - Renderer2 keeps the renderer context in the exported globals
    //   g_cRendererContextBlock (0x1802A0DD8, the object) / g_cRendererBlock (0x1802A0DD0, pointer
    //   to it). The renderer's first pointer-sized field (old +0x24, now +0x38) is CRendererContext::
    //   Default2DScene; the old mod's CRenderer::camera was that slot.
    // - CWorld / CAccount / CInterfaceMgr / CPleione singletons are TSingleton<> blocks in Pleione's
    //   .data (8-byte pointer variables): 0x180D300B8 (CWorld), 0x180D300C0 (CAccount),
    //   0x180D300B0 (CInterfaceMgr), 0x180D300A8 (CPleione). Only CAccount (and CPleione) still have
    //   an exported s_pInstanceBlock; the others are found by their TSingleton ctor allocation.
    constexpr auto rendererInitPattern =
        "56 48 83 EC 20 48 89 CE 8B 05 ? ? ? ? 85 C0 75 ? 48 8D 0D ? ? ? ? 48 89 0D ? ? ? ? "
        "E8 ? ? ? ? 8B 05 ? ? ? ? FF C0 89 05 ? ? ? ? 48 89 F0 48 83 C4 20 5E C3";
    // TSingleton<CWorld> ctor: operator_new(0x158) stored into s_pInstanceBlock.
    constexpr auto worldBlockPattern = "B9 58 01 00 00 E8 ? ? ? ? 48 89 05 ? ? ? ? BA 58 01 00 00";
    // TSingleton<CAccount> ctor: operator_new(0x1D8).
    constexpr auto accountBlockPattern = "B9 D8 01 00 00 E8 ? ? ? ? 48 89 05 ? ? ? ? BA D8 01 00 00";

    // Reads the RIP-relative target of `48 89 05 disp32` at pattern start + 0xA (disp32 at +0xD,
    // next instruction at +0x11).
    static uintptr_t blockAddressFromCtorPattern(const char* module, const char* pattern) {
        auto hit = scan(module, pattern);

        if (!hit) {
            return 0;
        }

        auto next = *hit + 0x11;

        return next + (uintptr_t)(intptr_t)*(int32_t*)(*hit + 0xD);
    }

    Game::Game()
        : m_rendererPtr{ nullptr },
        m_entityListPtr{ nullptr },
        m_worldPtr{ nullptr },
        m_accountPtr{ nullptr }
    {
        log("Entering Game constructor.");

        // Find the game's renderer context pointer.
        auto hRenderer = GetModuleHandleA("Renderer2.dll");

        if (hRenderer != nullptr) {
            auto context = (uintptr_t)GetProcAddress(hRenderer, "?g_cRendererContextBlock@pleione@@3PAEA");

            if (context == 0) {
                if (auto rendererInit = scan("Renderer2.dll", rendererInitPattern)) {
                    // lea rcx,[rip+disp32] at hit+0x12, disp at hit+0x15, next instruction hit+0x19.
                    context = *rendererInit + 0x19 + (uintptr_t)(intptr_t)*(int32_t*)(*rendererInit + 0x15);
                }
            }

            if (context != 0) {
                m_rendererPtr = (CRenderer*)(context + 0x38);

                log("Got CRendererPtr %p", (void*)m_rendererPtr);
            }
            else {
                error("Failed to find address of CRendererPtr.");
            }
        }

        // The legacy static entity list is not present in MabiPro's client. getCharacterByID
        // falls back to the game's own core::stdapi_FindCharacter (see GroundDrawing).
        m_entityListPtr = nullptr;
        log("No static CEntityListPtr; using the game's character lookup instead.");

        // Find the game's global CWorld singleton block (Pleione, 700.2: not exported any more).
        if (auto hPleione = GetModuleHandleA("Pleione.dll")) {
            auto block = (uintptr_t)GetProcAddress(hPleione, "?s_pInstanceBlock@?$TSingleton@VCWorld@pleione@@@esl@@0PEAEEA");

            if (block == 0) {
                block = blockAddressFromCtorPattern("Pleione.dll", worldBlockPattern);
            }

            if (block != 0) {
                m_worldPtr = (CWorldPtr*)block;

                log("Got CWorldPtr %p", (void*)m_worldPtr);
            }
            else {
                log("Failed to find CWorldPtr.");
            }
        }

        // Find the game's global CAccount singleton block (Pleione; still exported, new x64 mangling).
        if (auto hPleione = GetModuleHandleA("Pleione.dll")) {
            auto block = (uintptr_t)GetProcAddress(hPleione, "?s_pInstanceBlock@?$TSingleton@VCAccount@pleione@@@esl@@0PEAEEA");

            if (block == 0) {
                block = blockAddressFromCtorPattern("Pleione.dll", accountBlockPattern);
            }

            if (block != 0) {
                m_accountPtr = (CAccountPtr*)block;

                log("Got CAccountPtr %p", (void*)m_accountPtr);
            }
            else {
                log("Failed to find CAccountPtr.");
            }
        }

        log("Leaving Game constructor.");
    }

    KCharacter* Game::getCharacterByID(uint64_t id) {
        auto entityList = getEntityList();

        if (entityList == nullptr) {
            // Ask the game (Standard.dll core::stdapi_FindCharacter, the lookup the client itself
            // uses). ground::init only resolves exports/signatures once and is safe to repeat.
            if (id == 0 || !ground::init()) {
                return nullptr;
            }

            return (KCharacter*)ground::findCharacter(id);
        }

        // Go through the entity list looking for a character with the matching
        // ID.
        auto& characters = entityList->characters;
        auto highestIndex = characters.count;
        auto node = characters.root;

        for (uint32_t i = 0; i < highestIndex && node != nullptr; ++i, node = node->next) {
            auto character = (KCharacter*)node->character;

            if (character == nullptr) {
                continue;
            }

            auto characterID = character->getID();

            if (!characterID || *characterID != id) {
                continue;
            }

            return character;
        }

        // If we get here then no character with the specified ID is in the list.
        return nullptr;
    }

    KCharacter* Game::getLocalCharacter() {
        // Your character's id as the interface manager keeps it (CInterfaceMgr +0x120 in 700.2).
        if (ground::init()) {
            if (auto id = ground::localId(); id != 0) {
                return getCharacterByID(id);
            }
        }

        // Fallback: the world's local-player wrapper (CWorld +0xC0 -> wrapper, id at +0x10).
        auto world = getWorld();

        if (world == nullptr) {
            return nullptr;
        }

        __try {
            auto local = *(void**)((uint8_t*)world + 0xC0);

            if (local != nullptr) {
                return getCharacterByID(*(uint64_t*)((uint8_t*)local + 0x10));
            }
        }
        __except (EXCEPTION_EXECUTE_HANDLER) {
        }

        return nullptr;
    }

    void Game::changeChannel(int channel) {
        // 700.2 (verified in the corpus): MabiPro's client has no `ChangeChannel(int)` entry point.
        // The old official-client signature matched nothing in 606.1 or 700.2 (Client.exe is a
        // 130 KB launcher stub with no game/channel code at all).
        // Where the client does channel switching (documented here so a future port can pick it up):
        //  * In-game channel move is the CChannelMoveView dialog (Pleione.dll RTTI
        //    .?AVCChannelMoveView@pleione@@, vtable 0x180907518; ctor 0x1804d8e7c; list built by
        //    FUN_1804d92be from the account's live channel table at CAccount+0x70; window body
        //    FUN_1804d9c92 sends request 0x503). Its OK/cancel click handler is vtable slot 43 =
        //    FUN_1804d8f1e, which strips the " (...)" suffix from the selected channel name and
        //    posts `mint::CMessage(0x659F, playerObjId); WriteString(channelName);
        //    core::stdapi_SendMessageToServer(playerObjId, msg)` (cancel = 0x65A0). The server also
        //    pushes channel moves: `channel_move_notify` is handled in FUN_180278076 and re-sends
        //    0x659F/0x65A0 after the player confirms that popup.
        //  * Login-screen channel select is FUN_18000d7a8: `CMessage(0x4E32); WriteString(channelName);
        //    WriteU8(flag)` -> stdapi_SendMessageToServer (only while Pleione state == 8, i.e. the
        //    login stage).
        // Neither is a callable `changeChannel(number)`: 0x659F takes the channel *name* string as
        // the server knows it, which only exists in the account channel table (ChannelInfo.xml only
        // defines the channel groups), and the move path runs inside the CChannelMoveView instance
        // that we do not hold. So the feature stays a no-op rather than guessing the wire format.
        static auto logged = false;

        if (!logged) {
            log("Change channel function unavailable on this client");
            logged = true;
        }

        (void)channel;
    }

    CRenderer* Game::getRenderer() const {
        if (m_rendererPtr == nullptr) {
            return nullptr;
        }

        // The struct is packed with 4-byte pointers from the x86 dump; read the pointer-sized
        // scene slot directly (offset 0 of the CRenderer view at context + 0x38).
        auto scene = *(void**)(void*)m_rendererPtr;

        return scene != nullptr ? m_rendererPtr : nullptr;
    }

    CEntityList* Game::getEntityList() const {
        if (m_entityListPtr == nullptr) {
            return nullptr;
        }

        auto entityList = *(CEntityList**)m_entityListPtr;

        if (entityList == nullptr) {
            return nullptr;
        }

        return entityList + 0x28; // subtract offset to pointer (legacy layout)
    }

    CWorld* Game::getWorld() const {
        if (m_worldPtr == nullptr) {
            return nullptr;
        }

        // m_worldPtr is the address of Pleione's TSingleton<CWorld> block: an 8-byte pointer
        // variable filled at runtime. Read it without touching the packed x86 struct.
        auto world = *(CWorld**)(void*)m_worldPtr;

        return world != nullptr ? world : nullptr;
    }

    CAccount* Game::getAccount() const {
        if (m_accountPtr == nullptr) {
            return nullptr;
        }

        auto account = *(CAccount**)(void*)m_accountPtr;

        return account != nullptr ? account : nullptr;
    }

    // The login account name (CAccount + 0x20 in 700.2 x64: wide, NUL-terminated inline buffer);
    // empty until the login form was submitted.
    std::wstring Game::getAccountName() const {
        auto account = getAccount();

        if (account == nullptr) {
            return {};
        }

        auto text = (const wchar_t*)((const uint8_t*)account + 0x20);
        auto length = wcsnlen(text, 64);

        return std::wstring(text, length);
    }
}

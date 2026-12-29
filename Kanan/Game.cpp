#include <Scan.hpp>
#include <String.hpp>

#include "GroundDrawing.hpp"
#include "Log.hpp"
#include "Game.hpp"
#include <Module.hpp>

using namespace std;

namespace kanan {
    Game::Game()
        : m_rendererPtr{ nullptr },
        m_entityListPtr{ nullptr }, 
        m_worldPtr{nullptr}, 
        m_accountPtr{nullptr}
    {
        log("Entering Game constructor.");

        // Find the game's global renderer pointer (g_cRenderer2 + 0x24 = m_pCamera).
        if (auto rendererInit = scan("Renderer2.dll", "83 3D ? ? ? ? 00 75 17 B9 ? ? ? ? 89 0D ? ? ? ? 89 4D F0 83 65 FC 00")) {
            m_rendererPtr = (CRenderer*)(*(uintptr_t*)(*rendererInit + 10) + 0x24);

            log("Got CRendererPtr %p", m_rendererPtr);
        }
        else {
            error("Failed to find address of CRendererPtr.");
        }
        
        // Find the games global entity list pointer.
        auto entityListAddress = scan("Pleione.dll", "? ? 03 01 00 00 00 00 00 00 00 00 00 00 00 D8");

        if (entityListAddress) {
            m_entityListPtr = *(CEntityListPtr**)(*entityListAddress);

            log("Got CEntityListPtr %p", m_entityListPtr);
        }
        else {
            // MabiPro's client has no such static list; characters are looked up through the
            // game's own core::stdapi_FindCharacter instead (see getCharacterByID).
            log("No static CEntityListPtr; using the game's character lookup instead.");
        }

        // Find the game's global world pointer via Pleione's exported TSingleton<CWorld> block.
        HMODULE hPleione = GetModuleHandleA("Pleione.dll");
        if (hPleione != nullptr) {
            if (auto pWorldBlock = GetProcAddress(hPleione, "?s_pInstanceBlock@?$TSingleton@VCWorld@pleione@@@esl@@0PAEA")) {
                m_worldPtr = reinterpret_cast<CWorldPtr*>(pWorldBlock);
            }
            else if (auto pGetWorld = GetProcAddress(hPleione, "?GetInstance@?$TSingleton@VCWorld@pleione@@@esl@@SAAAVCWorld@pleione@@XZ")) {
                auto bytes = reinterpret_cast<const uint8_t*>(pGetWorld);
                if (bytes[0] == 0xA1 && bytes[5] == 0xC3) {
                    m_worldPtr = *(CWorldPtr**)(bytes + 1);
                }
            }
        }

        if (m_worldPtr != nullptr) {
            log("Got CWorldPtr %p", m_worldPtr);
        }
        else {
            log("Failed to find CWorldPtr.");
        }

         // Find the games global account pointer.
        auto accountAddress = scan("Pleione.dll", "8B 0D ? ? ? ? 56 8D 45 EC 50 E8 ? ? ? ? 8B C8 E8 ? ? ? ? 84 C0");

        if (accountAddress) {
            m_accountPtr = *(CAccountPtr**)(*accountAddress + 2);

            log("Got CAccountPtr %p", m_accountPtr);
        }
        else {
            log("Failed to find CAccountPtr.");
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
        // Your character's id as the interface manager keeps it (CInterfaceMgr +0xC0).
        if (ground::init()) {
            if (auto id = ground::localId(); id != 0) {
                return getCharacterByID(id);
            }
        }

        auto world = getWorld();

        if (world == nullptr) {
            return nullptr;
        }

        return getCharacterByID(world->localPlayerID);
    }

    void Game::changeChannel(int channel) {
        static auto cc = (char(__thiscall*)(void*, CString**, char, char))scan("client.exe", "55 8B EC 6A ? 68 ? ? ? ? 64 A1 ? ? ? ? 50 83 EC ? 53 56 57 A1 ? ? ? ? 33 C5 50 8D 45 F4 64 A3 ? ? ? ? 8B D9 A1 ? ? ? ? 83 78 20 ?").value_or(0);
        static auto logged = false;

        if (!logged) {
            log("Change channel function = %p", cc);
            logged = true;
        }

        // MabiPro's client has no such function (the signature is from the official client), so
        // never call through a null pointer.
        if (cc == nullptr) {
            return;
        }
        //patching to allow to work on nao
        if (channel < 1 || channel > 10) {
            return;
        }

        auto account = getAccount();

        if (!account) {
            return;
        }

        log("Account = %p", account);

        string str{ "Ch" };

        str += to_string(channel);

        log("Channel = %s", str.c_str());

        CString val{};

        // CMessage::WriteString only needs these members.
        val.capacity = sizeof(val.buffer) / 2;
        val.length = str.length();
        val.referenceCount = 1;

        wcscpy_s((wchar_t*)val.buffer, val.capacity, widen(str).c_str());

        auto val2 = &val;

        cc(account, &val2, 0, 0);
    }

    CRenderer* Game::getRenderer() const {
        if (m_rendererPtr == nullptr || m_rendererPtr->camera == nullptr) {
            return nullptr;
        }

        return m_rendererPtr;
    }

    CEntityList* Game::getEntityList() const {
        if (m_entityListPtr == nullptr || m_entityListPtr->entityList == nullptr) {
            return nullptr;
        }

        return m_entityListPtr->entityList + 0x28; // subtract offset to pointer
    }

    CWorld* Game::getWorld() const {
        if (m_worldPtr == nullptr || m_worldPtr->world == nullptr) {
            return nullptr;
        }

        return m_worldPtr->world;
    }

    CAccount* Game::getAccount() const {
		if (m_accountPtr == nullptr || m_accountPtr->account == nullptr) {
			return nullptr;
		}

		return m_accountPtr->account;
    }

    // The login account name (CAccount + 0x10, wide); empty until the login form was submitted.
    std::wstring Game::getAccountName() const {
        auto account = getAccount();

        if (account == nullptr) {
            return {};
        }

        return std::wstring(account->accountName);
    }
    }

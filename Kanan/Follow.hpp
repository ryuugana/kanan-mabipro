#pragma once

#include <atomic>
#include <cstdint>
#include <memory>
#include <string>

#include <FunctionHook.hpp>

#include "Mod.hpp"

namespace kanan {
    // Adds a Follow entry under Exchange in the character right-click menu (Pleione's
    // CCharacterPopUp). Choosing it makes your character walk to that player, stop beside them,
    // and keep following as they move; clicking to move somewhere else stops the follow.
    class Follow : public Mod {
    public:
        Follow();
        virtual ~Follow();

        std::string getName() override { return "Follow Player"; }

        bool isToggle() const override { return true; }
        void onPatchUI() override;

        void onConfigLoad(const Config& cfg) override;
        void onConfigSave(Config& cfg) override;

        bool isAvailable() const override;

        bool isFollowing() const { return m_following.load(std::memory_order_relaxed); }

        void startFollowing(uint32_t idLow, uint32_t idHigh);
        void stopFollowing(const char* reason);

    private:
        // The character menu hooks are shared (CharacterMenu): our callbacks add the Follow entry
        // to the popup's item list and handle the click on its item id.
        static void menuBuildCallback(void* list);
        static bool dispatchCallback(void* popup, uint32_t id);

        // Pleione cursor click handler (x64 __fastcall: self RCX, x XMM1, z XMM2, mode R9D, flag
        // on the stack). No dummy edx in x64.
        static void __fastcall clickMove(void* self, float x, float z, int mode, int flag);

        // Runs once per character per frame, on the game thread (CharacterHook).
        void onCharacterUpdate(uintptr_t character);

        // Adds the Follow entry to a character menu's item list (does nothing for other popups).
        void addMenuItem(void* list);

        std::atomic<bool> m_enabled{ true };
        std::atomic<bool> m_following{ false };
        std::atomic<uint32_t> m_targetLow{ 0 };
        std::atomic<uint32_t> m_targetHigh{ 0 };
        std::atomic<uint64_t> m_lastStepTick{ 0 };

        std::unique_ptr<FunctionHook> m_clickHook;
    };
}

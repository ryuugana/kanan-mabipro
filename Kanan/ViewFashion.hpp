#pragma once

#include <atomic>
#include <cstdint>
#include <string>

#include "Mod.hpp"

namespace kanan {
    // Adds a "View Fashion" entry to the character right-click menu: it opens the game's own
    // opponent inventory window ("<name>'s Inventory") filled with the items the character is
    // wearing as the client sees them (CCharacter's CEquipment appearance records: the same
    // source Entity Viewer shows), instead of asking the server.
    //
    // The window is the client's own server-reply handler for op 0x5be0: the mod builds that
    // reply from the appearance records and puts it on the receive queue (AddToRecvQ), so the
    // game creates the window and the items exactly like it does for a real "View Equipment".
    class ViewFashion : public Mod {
    public:
        ViewFashion();
        virtual ~ViewFashion();

        std::string getName() override { return "View Fashion"; }

        bool isToggle() const override { return true; }
        void onPatchUI() override;

        void onConfigLoad(const Config& cfg) override;
        void onConfigSave(Config& cfg) override;

        bool isAvailable() const override;

    private:
        static void menuBuildCallback(void* list);
        static bool dispatchCallback(void* popup, uint32_t id);

        std::atomic<bool> m_enabled{ true };
    };
}

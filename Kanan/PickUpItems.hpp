#pragma once

#include <cstdint>
#include <vector>

#include "Hotkey.hpp"
#include "Mod.hpp"

namespace kanan {
    // Pick Up Items Hotkey: a hotkey that picks up the dropped items around the character that
    // are close enough for the client to pick them up without walking to them.
    //
    // It re-uses the client's own pick-up path: the same command (CCharacter command 44Ah + u64
    // item object id) a left click on a ground item produces, fed one item at a time for the
    // items the client's own "items in distance" query returns around the player with the
    // client's own no-walk pickup radius.
    class PickUpItems : public Mod {
    public:
        PickUpItems();

        std::string getName() override { return "Pick Up Items Hotkey"; }

        void onFrame() override;
        void onUI() override;

        void onConfigLoad(const Config& cfg) override;
        void onConfigSave(Config& cfg) override;

    private:
        void startPickup();
        void tickPickup();

        bool m_isEnabled;
        Hotkey m_key;
        bool m_keyWasDown;
        float m_range;

        // The current pickup run, one item per pickupIntervalMs.
        bool m_session;
        uint64_t m_lastCandidate;
        int m_candidateTries;
        int m_sentTotal;
        std::vector<uint64_t> m_ignored;
        uint64_t m_nextAttemptAt;
    };
}

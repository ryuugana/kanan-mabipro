#pragma once

#include <cstdint>
#include <memory>

#include <FunctionHook.hpp>

#include "Mod.hpp"

namespace kanan {
    // Hides the monster information (name, rank, level and combat power) that the client shows
    // above monsters while ALT is held: the ALT name tag of a monster (CCatchBox) is left without
    // text, so the client draws neither the text nor the box around it. Players, named NPCs, pets
    // and item/prop labels aren't touched.
    class HideMonsterInfo : public Mod {
    public:
        HideMonsterInfo();
        virtual ~HideMonsterInfo();

        std::string getName() override { return "Hide Monster Info"; }

        bool isToggle() const override { return true; }
        void onPatchUI() override;

        void onConfigLoad(const Config& cfg) override;
        void onConfigSave(Config& cfg) override;

    private:
        // Whether the character is a monster: an NPC that isn't a named NPC. The client builds
        // the "WEAKEST / ..." information only for those (buildRankPrefix's checks).
        static bool isMonster(void* character);

        // Called from the relay before the tag's SetText: true when the tag must be left set up
        // with no text at all (the old x86 mod returned early from the tag builder for monsters).
        static bool shouldHideTag(void* character);

        bool m_isEnabled;
        bool m_isHooked{ false };
    };
}

#pragma once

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

        // CCatchBox::SetName(box, character) (Pleione, x64 __fastcall: box in RCX, character in RDX):
        // the client fills the ALT name tag here.
        static void __fastcall setName(void* box, void* character);

        bool m_isEnabled;
        std::unique_ptr<FunctionHook> m_hook;
    };
}

#pragma once

#include <string>

#include "Mod.hpp"

namespace kanan {
    // Adds the animations, sounds and effects an item is tied to in the item database to its
    // description: the animation set it's held and used with, the animation it drops with, the idle
    // motion it gives, its wings, the effect it plays and the sounds it makes.
    class ShowItemEffects : public Mod {
    public:
        ShowItemEffects();
        virtual ~ShowItemEffects();

        std::string getName() override { return "Show Item Effects"; }

        bool isToggle() const override { return true; }
        void onPatchUI() override;

        void onConfigLoad(const Config& cfg) override;
        void onConfigSave(Config& cfg) override;

    private:
        std::wstring describe(void* item) const;

        bool m_isEnabled;
    };
}

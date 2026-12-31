#pragma once

#include <memory>

#include <FunctionHook.hpp>

#include "PatchMod.hpp"

namespace kanan {
    // Colors the names shown while holding ALT by what the character is: humans, elves, giants,
    // pets, friendly NPCs and monsters each get their own color.
    // 700.2 x64: hooks the name-colour routine FUN_180419476 (Pleione.dll 0x180419476) and
    // overwrites the colour fields (+0x84 / +0x88) after the original ran.
    class NameColoring : public PatchMod {
    public:
        NameColoring();

        void onPatchUI() override;

        void onConfigLoad(const Config& cfg) override;
        void onConfigSave(Config& cfg) override;

    private:
        bool m_isEnabled;
        bool m_isReady;
        std::unique_ptr<FunctionHook> m_hook;

        static void __fastcall hookedSetNameColor(void* name, void* character);

        void apply();
    };
}

#pragma once

#include <cstdint>

#include "PatchMod.hpp"

namespace kanan {
    // Shows flashy dyes on worn equipment as their plain color.
    // Ported from AstralWorld's Disable Flashy Dyes (Pleione.dll). Kanan's own DisableFlashy covers
    // items in the inventory and on the ground; this one covers equipment on characters.
    //
    // 700.2 (x64): the appearance-slot setter (old 606.1 FUN_6394b4fc) is hooked once at its entry
    // with a FunctionHook; m_enabled decides whether the 3 dye colours passed to it are rewritten.
    class DisableFlashyDyes : public PatchMod {
    public:
        DisableFlashyDyes();
        ~DisableFlashyDyes();

        void onPatchUI() override;

        void onConfigLoad(const Config& cfg) override;
        void onConfigSave(Config& cfg) override;

    private:
        bool m_enabled;

        // Hooked appearance-slot setter (700.2 x64, Pleione.dll 0x180210DB8).
        static void hookedSetAppearance(void* base, int a2, uint64_t a3, int a4, uint8_t a5,
            uint32_t* colors, uint64_t a7, void* a8, uint8_t a9, uint64_t a10);

        void apply();
    };
}

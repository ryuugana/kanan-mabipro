#pragma once

#include <cstdint>
#include <memory>

#include <FunctionHook.hpp>

#include "PatchMod.hpp"

namespace kanan {
    // Adds the exact quality number after the star rating in food descriptions, for example
    // "<stars> (57)". Ported from AstralWorld's Show True Food Quality.
    //
    // AstralWorld replaced the whole text with operator=; this calls the same operator+= the game
    // itself uses at that spot, so any text the game put before the stars is kept.
    //
    // 700.2 x64: the old shared `call CStringT::operator+=` tail no longer exists (the five star
    // appends are inlined and the quality sits in EDI), so the food tooltip builder
    // (Pleione FUN_1803c78a0) is hooked at its entry and " (quality)" is inserted right after the
    // stars in the text the original returned.
    class ShowTrueFoodQuality : public PatchMod {
    public:
        ShowTrueFoodQuality();
        virtual ~ShowTrueFoodQuality();

        void onPatchUI() override;

        void onConfigLoad(const Config& cfg) override;
        void onConfigSave(Config& cfg) override;

    private:
        // (out, quality, arg3, arg4, showName, showQuality) - x64 __fastcall (rcx, rdx, r8, r9, stack, stack).
        static void* __fastcall hookFoodTooltip(void* out, uint32_t quality, uint16_t arg3, void* arg4, uint8_t arg5, uint8_t arg6);

        bool m_enabled;
        bool m_isAvailable;
        std::unique_ptr<FunctionHook> m_hook;

        void apply();
    };
}

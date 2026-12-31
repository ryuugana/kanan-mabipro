#pragma once

#include <cstdint>
#include <memory>

#include <FunctionHook.hpp>
#include <Patch.hpp>

#include "PatchMod.hpp"

namespace kanan {
    // Shows the progress towards the next exploration level in the character window
    // (ported from AstralWorld's ShowExplorationPercent).
    //
    // 700.2 x64: the character window block (Pleione FUN_180425b4a at 0x18042713f) builds the line
    // `CFormatter(GetLocalText("code.interface.window.character.explo_level")) << GetExploLevel()`.
    // Two things are done, as before, but with x64 instructions:
    //  - the `lea rdx,[rip+disp32]` of the localization key (0x180427158) is re-pointed at our own
    //    text "Expl Lv{1} {0}%" (allocated within +-2 GB of Pleione);
    //  - the ESL `CFormatter::operator<<(unsigned short)` export is hooked and, when called from the
    //    line's insertion at 0x180427195, first inserts our percentage text (the parameters pointer
    //    is captured by a hook on IParameterBase2::GetExploLevel at 0x180427186).
    class ShowExplorationPercent : public PatchMod {
    public:
        ShowExplorationPercent();
        virtual ~ShowExplorationPercent();

        void onPatchUI() override;

        void onConfigLoad(const Config& cfg) override;
        void onConfigSave(Config& cfg) override;

    private:
        // esl::CFormatter::operator<<(unsigned short) - CFormatter* __fastcall(CFormatter* this, unsigned short)
        static void* __fastcall hookLevelInsert(void* formatter, unsigned short level);
        // core::IParameterBase2::GetExploLevel() const - unsigned short __fastcall(IParameterBase2* this)
        static unsigned short __fastcall hookGetExploLevel(void* parameters);

        bool m_isEnabled;
        bool m_isReady;
        // `lea rdx,[rip+disp32]` -> our exploration text (disp32 at 0x18042715b).
        Patch m_textPatch;
        std::unique_ptr<FunctionHook> m_levelInsertHook;
        std::unique_ptr<FunctionHook> m_getExploLevelHook;

        void apply();
    };
}

#pragma once

#include <memory>

#include <FunctionHook.hpp>
#include <Patch.hpp>

#include "PatchMod.hpp"

namespace kanan {
    // Shows your real maximum HP instead of the value the interface caps it at.
    // Ported from AstralWorld's Show True HP.
    //
    // core::IParameter::GetInterfaceLifeDamaged returns the smaller of GetLifeDamaged and
    // GetLifeMax. AstralWorld made its GetLifeMax call return the value GetLifeDamaged had just
    // loaded (two patches and a shared variable); this redirected that one call to a function that
    // read the same field directly, which gave the same result with a single patch.
    //
    // 700.2 x64: GetInterfaceLifeDamaged (Standard.dll) is hooked with a C++ __fastcall detour
    // that returns GetLifeDamaged's value while the mod is on; GetLifeDamaged is itself a call
    // from that same function, so this gives min(damaged, damaged) = damaged, the same result.
    class ShowTrueHP : public PatchMod {
    public:
        ShowTrueHP();
        virtual ~ShowTrueHP();

        void onPatchUI() override;

        void onConfigLoad(const Config& cfg) override;
        void onConfigSave(Config& cfg) override;

    private:
        // float __fastcall GetInterfaceLifeDamaged(core::IParameter* this)
        static float __fastcall hookGetInterfaceLifeDamaged(void* self);

        bool m_enabled;
        bool m_isAvailable;
        std::unique_ptr<FunctionHook> m_hook;

        void apply();
    };
}

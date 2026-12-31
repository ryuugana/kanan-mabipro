#pragma once

#include <cstdint>
#include <memory>

#include <FunctionHook.hpp>
#include <Patch.hpp>

#include "PatchMod.hpp"

namespace kanan {
    // Lets the Dice Tossing skill throw dice much farther away.
    //
    // 700.2 x64: core::CSkillDiceThrowing::GetSkillUsable (Skill.dll) is hooked with a C++
    // __fastcall detour. While the mod is on, the skill description's range field (SSkillDesc +
    // 0x68) is set to our distance for the duration of the call, so the game's own range test
    // and the range it hands back to the cursor/indicator both see it.
    class FarDiceThrow : public PatchMod {
    public:
        FarDiceThrow();
        virtual ~FarDiceThrow();

        void onFrame() override;
        void onPatchUI() override;

        void onConfigLoad(const Config& cfg) override;
        void onConfigSave(Config& cfg) override;

    private:
        // core::ESkillProcessType __fastcall GetSkillUsable(CSkillDiceThrowing* this /*rcx*/,
        //     SSkillContext& ctx /*rdx*/, unsigned __int64 /*r8*/, ECursorType* /*r9*/,
        //     float* outRange /*[rsp+0x28]*/)
        static int __fastcall hookGetSkillUsable(void* self, void* ctx, uint64_t param2, void* cursorType, float* outRange);

        bool m_isEnabled;
        bool m_isReady;
        // Whether Skill.dll has been looked at once it was loaded (then a miss is final).
        bool m_isSettled;
        std::unique_ptr<FunctionHook> m_hook;

        bool resolve();
        void apply();
    };
}

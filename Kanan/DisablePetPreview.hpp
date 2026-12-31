#pragma once

#include <atomic>
#include <memory>

#include <FunctionHook.hpp>

#include "Mod.hpp"

namespace kanan {
    // Stops the pet tab's 3D pet previews (the large one and the small per-pet ones) from being
    // drawn while a pet is out, so the pet isn't rendered twice.
    class DisablePetPreview : public Mod {
    public:
        DisablePetPreview();
        virtual ~DisablePetPreview();

        std::string getName() override { return "Disable Pet Preview"; }

        void onUI() override;

        void onConfigLoad(const Config& cfg) override;
        void onConfigSave(Config& cfg) override;

    private:
        // Whether a pet was seen among the characters the client updates in the last second.
        static bool isPetOut();

        // Whether to leave the previews undrawn.
        static bool shouldSkip();

        // The portrait renderer's two add entries (large and small preview), which the pet tab
        // calls with the pet every frame. x64: rcx = this (CCharacter*), rdx = character,
        // r8 = name (const esl::CStringT*), xmm3 = value (large only).
        static void __fastcall addPreview(void* self, void* character, void* target, float value);
        static void __fastcall addPreviewSmall(void* self, void* character, void* target);

        bool m_isEnabled;
        bool m_isForced;
        std::unique_ptr<FunctionHook> m_hook;
        std::unique_ptr<FunctionHook> m_smallHook;
        std::atomic<bool> m_isSkipping{ false };
    };
}

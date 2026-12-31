#pragma once

#include <cstdint>
#include <memory>

#include "Mod.hpp"
#include "FunctionHook.hpp"

namespace kanan {
    // 700.2 x64 (Pleione.dll) pleione::CVisualKeyboardView (RTTI .?AVCVisualKeyboardView@pleione@@).
    // Offsets verified against the corpus (ctor 0x18050f110 = fields +0x200..+0x228 and the 9 child
    // pointers, layout builder FUN_180510256 = children +0x1b8..+0x1f8 and mode +0x20c, child-event
    // handler 0x18050fb02 = which child is the edit box / submit button / shift keys):
    //   +0x1a0  parent view (the view that opened the keyboard)
    //   +0x1b8  input box (edit control; its text is the CString at control+0x28)
    //   +0x1c0  button (localized text PLI_WindowVisualKeyboard.3)
    //   +0x1c8  "<- BACK" button
    //   +0x1d0  button (PLI_WindowVisualKeyboard.4)
    //   +0x1d8  OK / submit button (PLI_WindowVisualKeyboard.5; click sends msg 0x55C / 0x56F)
    //   +0x1e0  cancel / close button (PLI_WindowVisualKeyboard.6)
    //   +0x1e8  left shift key, +0x1f0 right shift key, +0x1f8 layer toggle key (feature 0x85)
    //   +0x200  u8 flag passed to the builder (0 = ID-field keyboard, 1 = password-field keyboard
    //           of CLoginView; written to msg 0x55C as u8)
    //   +0x20c  u32 mode passed to the builder (0 = CLoginView/login, 1..3 = CVisualLockView,
    //           4/5 = CVideoUploaderView)
    // vtable 0x180910628 (78 entries): slot 0 = dtor 0x180511f20, slot 5 = key handler 0x18050f746,
    // slot 43 = child-event handler 0x18050fb02. There is no vtable slot 90 (606.1's vtable had 78
    // entries too), and no "OnPostCreate" string/virtual exists in 700.2 Pleione.dll.
    class SecondaryPassword : public Mod {
    public:
        SecondaryPassword();

        void onUI() override;

        void onConfigLoad(const Config& cfg) override;
        void onConfigSave(Config& cfg) override;

    private:
        bool m_isEnabled{ false };
        bool m_isSetup{};
        char savedPassword[60]{};
        std::unique_ptr<FunctionHook> m_buildHook{};

        // Post-hook of the keyboard layout builder (Pleione FUN_180510256):
        //   undefined4 __fastcall build(view /*rcx*/, parent /*rdx*/, CStringT* initialText /*r8*/,
        //                              uint8 flag /*r9b*/, int mode /*[rsp+0x28]*/)
        static std::uint32_t __fastcall hookedKeyboardBuilt(void* view, void* parent, void* initialText,
            std::uint32_t flag, std::uint32_t mode);
        void setup();
        void onKeyboardBuilt(void* view);
    };
}

#include <imgui.h>
#include <cstring>
#include <string>

#include <Windows.h>

#include <Scan.hpp>
#include <FunctionHook.hpp>

#include "Log.hpp"
#include "SecondaryPassword.hpp"

using namespace std;

namespace kanan {
    namespace {
        // 700.2 x64 (Pleione.dll): the routine that builds a visual keyboard view after its
        // constructor (FUN_180510256, 0x180510256, 3288 bytes):
        //   undefined4 __fastcall build(CVisualKeyboardView* view /*rcx*/, CVisualKeyboardView* parent /*rdx*/,
        //                               CStringT* initialText /*r8*/, uint8 flag /*r9b*/, int mode /*[rsp+20]*/)
        // It is called by the only three keyboard creators in the client: CLoginView's event handler
        // (0x180516b6e: mode 0, flag 0 = ID-field keyboard / flag 1 = password-field keyboard),
        // CVisualLockView's handler (0x1804ff5f1: modes 1..3) and CVideoUploaderView's handler
        // (0x1804bf188: mode 4 flag 0, mode 5 flag 1). When it returns, the view holds the input edit
        // box (+0x1b8), the OK/submit button (+0x1d8), the cancel button (+0x1e0) and its mode
        // (+0x20c) / flag (+0x200) - i.e. the post-create state the old mod reached through the
        // (never existing) vtable[90] OnPostCreate hook.
        // Pattern: function prologue + `sub rsp, 4d0h; lea rbp,[rsp+80h]; mov qword ptr [rbp+448h],-2;
        // test rdx,rdx; je`. Verified: 1 hit in the 700.2 Pleione.dll image @0x180510256.
        constexpr auto keyboardBuildPattern =
            "55 41 57 41 56 41 54 56 57 53 48 81 EC D0 04 00 00 48 8D AC 24 80 00 00 00 "
            "48 C7 85 48 04 00 00 FE FF FF FF 48 85 D2 0F 84";

        // CVisualKeyboardView field offsets (see SecondaryPassword.hpp for the evidence).
        constexpr uintptr_t vkInputBoxOffset = 0x1b8;
        constexpr uintptr_t vkOkButtonOffset = 0x1d8;
        constexpr uintptr_t vkFlagOffset = 0x200;
        constexpr uintptr_t vkModeOffset = 0x20c;

        // Only the CLoginView keyboard is the login / secondary-password keyboard (mode 0). The
        // flag (+0x200) distinguishes the two CLoginView fields: 0 = the ID field's keyboard,
        // 1 = the password field's keyboard (the 0x402 login message sends [0x1c0] then [0x1c8],
        // and the build call for [0x1c8] passes r9b = 1). We only fill the password-field keyboard.
        constexpr uint32_t vkModeLogin = 0;
        constexpr uint8_t vkFlagPasswordField = 1;

        // CVisualKeyboardView vtable (0x180910628) slots used by the client itself.
        constexpr size_t vtableSlotChildEvent = 43; // 0x18050fb02 child-event handler
        constexpr size_t vtableSlotSetText = 13;    // edit control: *(vtable + 0x68), used by the keyboard's own backspace/char handlers

        constexpr uint32_t eventChildClick = 0x0f;  // event id for a button click (handler arg 2)
        constexpr uintptr_t controlIdOffset = 0x0c; // uint32 control id inside a child window object

        // ESL.dll (x64 mangling): esl::CStringT<wchar_t,...> ctor(const wchar_t*) / dtor.
        // Exports: 0x180001C4A / 0x180001C9C.
        constexpr auto eslWideCtorName = "??0?$CStringT@_WVunicode_string_trait@esl@@Vunicode_string_implement@2@@esl@@QEAA@PEB_W@Z";
        constexpr auto eslWideDtorName = "??1?$CStringT@_WVunicode_string_trait@esl@@Vunicode_string_implement@2@@esl@@QEAA@XZ";

        using EslCStringCtorFn = void*(__fastcall*)(void* self, const wchar_t* text);
        using EslCStringDtorFn = void(__fastcall*)(void* self);
        using BuildKeyboardFn = uint32_t(__fastcall*)(void* view, void* parent, void* initialText,
            uint32_t flag, uint32_t mode);
        using SetTextFn = void(__fastcall*)(void* control, void* text);
        using ChildEventFn = bool(__fastcall*)(void* view, int eventId, uint64_t param3, uint64_t* param4);
    }

    static SecondaryPassword* g_secondaryPassword{ nullptr };
    static bool g_secondaryPasswordAutoLogin;
    static int g_secondaryPasswordAutoConfirm_tries { 0 };
    static EslCStringCtorFn g_eslWideCtor{ nullptr };
    static EslCStringDtorFn g_eslWideDtor{ nullptr };

    SecondaryPassword::SecondaryPassword()
        : m_isEnabled{ false },
        m_buildHook{}
    {
        g_secondaryPassword = this;
    }

    void SecondaryPassword::setup()
    {
        if (m_isSetup) {
            return;
        }

        m_isSetup = true;

        log("[SecondaryPassword] Entering setup...");

        auto ctor = scan("Pleione.dll", keyboardBuildPattern);
        if (!ctor)
        {
            log("[SecondaryPassword] Failed to find pleione::CVisualKeyboardView layout builder (FUN_180510256)");
            return;
        }
        log("[SecondaryPassword] Found pleione::CVisualKeyboardView layout builder: %p", (void*)*ctor);

        auto esl = GetModuleHandleA("ESL.dll");
        if (esl != nullptr)
        {
            g_eslWideCtor = reinterpret_cast<EslCStringCtorFn>(GetProcAddress(esl, eslWideCtorName));
            g_eslWideDtor = reinterpret_cast<EslCStringDtorFn>(GetProcAddress(esl, eslWideDtorName));
        }
        if (g_eslWideCtor == nullptr || g_eslWideDtor == nullptr)
        {
            log("[SecondaryPassword] Failed to resolve esl::CStringT<wchar_t> ctor/dtor in ESL.dll");
            return;
        }

        m_buildHook = make_unique<FunctionHook>(*ctor, (uintptr_t)&SecondaryPassword::hookedKeyboardBuilt);
        if (!m_buildHook->isValid())
        {
            log("[SecondaryPassword] Failed to hook the keyboard layout builder");
            m_buildHook.reset();
            return;
        }

        log("[SecondaryPassword] Hooked CVisualKeyboardView builder (mode %u = login keyboard)", vkModeLogin);
        log("[SecondaryPassword] Leaving setup...");
    }

    uint32_t __fastcall SecondaryPassword::hookedKeyboardBuilt(void* view, void* parent, void* initialText,
        uint32_t flag, uint32_t mode)
    {
        auto self = g_secondaryPassword;
        auto orig = (self != nullptr && self->m_buildHook) ? (BuildKeyboardFn)self->m_buildHook->getOriginal() : nullptr;

        uint32_t result = 0;
        if (orig != nullptr)
        {
            result = orig(view, parent, initialText, flag, mode);
        }

        if (self != nullptr && self->m_isEnabled && view != nullptr)
        {
            self->onKeyboardBuilt(view);
        }

        return result;
    }

    void SecondaryPassword::onKeyboardBuilt(void* view)
    {
        __try
        {
            auto mode = *(uint32_t*)((uintptr_t)view + vkModeOffset);
            auto flag = *(uint8_t*)((uintptr_t)view + vkFlagOffset);
            auto inputBox = *(void**)((uintptr_t)view + vkInputBoxOffset);
            auto okButton = *(void**)((uintptr_t)view + vkOkButtonOffset);

            log("[SecondaryPassword] Keyboard built: mode=%u flag=%u inputBox=%p okButton=%p",
                mode, flag, inputBox, okButton);

            if (mode != vkModeLogin || flag != vkFlagPasswordField)
            {
                return;
            }
            if (inputBox == nullptr || okButton == nullptr || savedPassword[0] == '\0')
            {
                return;
            }

            // Convert the saved password (UTF-8 from the config) to wide chars.
            wchar_t widePassword[60]{};
            auto converted = MultiByteToWideChar(CP_UTF8, 0, savedPassword, -1, widePassword, 60);
            if (converted <= 0)
            {
                converted = MultiByteToWideChar(CP_ACP, 0, savedPassword, -1, widePassword, 60);
            }
            if (converted <= 0)
            {
                return;
            }

            // Build an esl::CStringT<wchar_t> with ESL's exported ctor, hand it to the edit
            // control's text virtual (same call the client makes for backspace/char input), then
            // release it.
            uint64_t eslString[4]{}; // esl::CStringT<wchar_t,...> is one pointer; give it headroom.
            g_eslWideCtor(eslString, widePassword);

            auto editVtable = *(void***)inputBox;
            auto setText = reinterpret_cast<SetTextFn>(editVtable[vtableSlotSetText]);
            if (setText != nullptr)
            {
                setText(inputBox, eslString);
            }

            g_eslWideDtor(eslString);

            if (g_secondaryPasswordAutoLogin && g_secondaryPasswordAutoConfirm_tries == 0)
            {
                g_secondaryPasswordAutoConfirm_tries++;

                // Same path as clicking the OK button: the view's child-event handler (vtable slot 43)
                // with event 0xf and the OK button's control id.
                uint64_t eventArg[2]{};
                eventArg[0] = *(uint32_t*)((uintptr_t)okButton + controlIdOffset);

                auto viewVtable = *(void***)view;
                auto childEvent = reinterpret_cast<ChildEventFn>(viewVtable[vtableSlotChildEvent]);
                if (childEvent != nullptr)
                {
                    log("[SecondaryPassword] Auto-confirming the secondary password");
                    childEvent(view, eventChildClick, 0, eventArg);
                }
            }
        }
        __except (EXCEPTION_EXECUTE_HANDLER)
        {
            log("[SecondaryPassword] Exception while filling the keyboard");
        }
    }

    void SecondaryPassword::onUI() {
        if (ImGui::CollapsingHeader("Second Password")) {
            ImGui::TextWrapped(
                "Auto inputs second password for you. "
                "NOTE: You must restart the game after enabling or disabling this mod for it take effect."
            );
            ImGui::Spacing();
            ImGui::Checkbox("Enable Secondary Password", &m_isEnabled);
            ImGui::Checkbox("Enable Secondary Password Auto Login", &g_secondaryPasswordAutoLogin);
            ImGui::InputText("Password:", savedPassword, 60, ImGuiInputTextFlags_Password);
        }
    }

    void SecondaryPassword::onConfigLoad(const Config& cfg) {
        m_isEnabled = cfg.get<bool>("SecondaryPassword.Enabled").value_or(false);

        auto pass = cfg.get("SecondaryPassword.Password").value_or("");
        auto len = pass.length();
        len = len < 59 ? len : 59;
        pass.copy(savedPassword, len, 0);
        savedPassword[len] = 0;

        if (m_isEnabled) setup();

        g_secondaryPasswordAutoLogin = cfg.get<bool>("SecondaryPassword.AutoLogin.Enabled").value_or(false);
    }

    void SecondaryPassword::onConfigSave(Config& cfg) {
        cfg.set<bool>("SecondaryPassword.Enabled", m_isEnabled);
        cfg.set("SecondaryPassword.Password", savedPassword);
        cfg.set<bool>("SecondaryPassword.AutoLogin.Enabled", g_secondaryPasswordAutoLogin);
    }
}

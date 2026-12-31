#include <imgui.h>
#include <sstream>
#include <iomanip>

#include <Scan.hpp>

#include "Log.hpp"
#include "SecondaryPassword.hpp"
#include "String.hpp"


using namespace std;

namespace kanan {
    static SecondaryPassword* g_secondaryPassword{ nullptr };
    static bool g_secondaryPasswordAutoLogin;
    static int g_secondaryPasswordAutoConfirm_tries { 0 };

    SecondaryPassword::SecondaryPassword()
        : m_isEnabled{ false },
        password{ nullptr },
        savedPassword{ 0 },
        m_setCVisualKeyboardViewOnPostCreateHook{},
        m_CStringAllocate{}
    {
        g_secondaryPassword = this;
    }

    string SecondaryPassword::wstringToHex(wstring input)
    {
        return memoryToHex(&input[0], input.length() * 2);
    }

    string SecondaryPassword::memoryToHex(void *p, int size)
    {
        std::ostringstream result;
        result << std::internal << std::setfill('0') << std::hex << std::uppercase;
        auto buffer = reinterpret_cast<const uint8_t*>(p);
        for (auto i = 0; i < size; ++i)
            result << setw(2) << (int)buffer[i];
        return result.str();
    }

    bool SecondaryPassword::InitCStrings()
    {
        // TODO(x64): the old code scanned client.exe for L"&#xD;" and chased two `E8` calls to the
        // client's CString allocator. In 700.2 that wide string lives in ESL.dll (0x180098e8c,
        // xref 0x1800105aa) and x64 has no `push imm32` string references / that call shape.
        // Build the password CString with esl::CStringT<wchar_t> (or the game's CString ctor)
        // instead; until then CStringConstructor cannot allocate.
        return false;
    }

    CString* SecondaryPassword::CStringConstructor(wchar_t* str)
    {
        if (m_CStringAllocate == nullptr) {
            return nullptr;
        }

        auto len = wcslen(str);
        CString* result = m_CStringAllocate((int)len + 1);
        if(result)
        {
            wcsncpy_s((wchar_t*)&result->buffer[0], len + 1, str, len + 1);
            result->length = len;
        }
        return result;
    }

    void SecondaryPassword::setup() 
    {
        if (m_isSetup) {
            return;
        }

        m_isSetup = true;

        log("[SecondaryPassword] Entering setup...");

        // 700.2 x64: pleione::CVisualKeyboardView constructor (the mode-7 / secondary password
        // keyboard) = Pleione.dll FUN_18050f110 (0x18050f110, 493 bytes). It inlines the wide
        // string L"code.interface.PLI_WindowVisualKeyboard.7" (now at 0x180910904 in Pleione.dll;
        // client.exe has neither of the old strings any more) and writes its vtable with
        // `lea rax,[rip+disp]; mov [rsi],rax` at ctor+0x25 (0x18050f135).
        constexpr auto visualKeyboardCtorPattern = "55 56 48 81 EC 98 00 00 00 48 8D AC 24 80 00 00 00 0F 29 75 00";
        constexpr uintptr_t vtableLeaOffset = 0x25;

        auto ctor = scan("Pleione.dll", visualKeyboardCtorPattern);
        if (!ctor)
        {
            log("[SecondaryPassword] Failed to get pleione::CVisualKeyboardView constructor");
            return;
        }
        log("[SecondaryPassword] Found pleione::CVisualKeyboardView constructor: %p", (void*)*ctor);

        uintptr_t cVisualKeyboardViewVtable = 0;
        if (*(uint8_t*)(*ctor + vtableLeaOffset) == 0x48 && *(uint8_t*)(*ctor + vtableLeaOffset + 1) == 0x8D)
        {
            cVisualKeyboardViewVtable = *ctor + vtableLeaOffset + 7 +
                (uintptr_t)(intptr_t)(*(int32_t*)(*ctor + vtableLeaOffset + 3));
        }
        log("[SecondaryPassword] pleione::CVisualKeyboardView vtable: %p", (void*)cVisualKeyboardViewVtable);

        // TODO(x64): the old code hooked vtable[90] (CVisualKeyboardView::OnPostCreate) and, for
        // Mode == 7, filled view->inputBox and enabled view->okButton (see the commented-out body
        // described on hookedCVisualKeyboardViewOnPostCreate). The 700.2 vtable (0x180910628) has
        // only 78 entries, so slot 90 is past its end (it was already out of range in 606.1). The
        // view's own overrides are slots 0 (deleting dtor 0x180511f20), 5 (0x18050f746, key
        // handler) and 43 (0x18050fb02, child-event handler). OnPostCreate - or a replacement hook
        // point: the mode-7 ctor above, the factory FUN_180510256, or the slot-43 event handler -
        // and the view's Mode / inputBox / okButton offsets still have to be derived (see G6.md).
        // Until then the hook is not installed and the mod only logs its anchors:
        //
        //   m_setCVisualKeyboardViewOnPostCreateHook = make_unique<FunctionHook>(
        //       cVisualKeyboardViewVtable[90], (uintptr_t)&SecondaryPassword::hookedCVisualKeyboardViewOnPostCreate);

        log("[SecondaryPassword] Leaving setup...");
    }

    // TODO(x64): not wired up - see setup(). Old x86 flow: call the original OnPostCreate, then
    // for Mode == 7 (secondary password keyboard), savedPassword non-empty and !isFirstUse:
    //   convert savedPassword to a wide CString (CStringConstructor -> m_CStringAllocate),
    //   view->inputBox->SetTitle(&password), view->okButton->SetEnable(true) and, with
    //   AutoLogin on the first try, view->okButton->OnMouseLButtonDown/Up(0, 0, true).
    // Kept as a stub so the port can be finished once the hook point and the offsets are known.
    void SecondaryPassword::hookedCVisualKeyboardViewOnPostCreate(CVisualKeyboardView* view, uint32_t EDX, int metaData) {
        (void)view;
        (void)EDX;
        (void)metaData;
        log("[SecondaryPassword] OnPostCreate hook called (unimplemented x64 stub)");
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

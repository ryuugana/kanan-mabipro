#include "UnicodeClipboard.hpp"

#include <cstdint>
#include <cstring>
#include <cwchar>
#include <string>

#include <Windows.h>
#include <imgui.h>

#include <Scan.hpp>

#include "Log.hpp"
#include "MenuLocalization.hpp"

namespace kanan {
    namespace {
        // x64: member functions are the plain x64 convention (rcx = this, then rdx, r8, ...).
        using SetClipboardFn = void(*)(void* thisPtr, const void* text);
        using GetClipboardFn = void*(*)(void* thisPtr, void* outStr);
        using StringDefaultCtorFn = void*(*)(void* str);
        using StringAssignFn = void*(*)(void* str, const wchar_t* text);
        using StringContentFn = const wchar_t*(*)(const void* str);

        UnicodeClipboard* g_unicodeClipboard{ nullptr };
        SetClipboardFn g_origSetClipboard{ nullptr };
        GetClipboardFn g_origGetClipboard{ nullptr };
        StringDefaultCtorFn g_stringDefaultCtor{ nullptr };
        StringAssignFn g_stringAssign{ nullptr };
        StringContentFn g_stringContent{ nullptr };

        // 700.2: the HWND of the window that owns the clipboard text is at +0x488 (606.1: +0x484).
        constexpr uintptr_t kHwndOffset = 0x488;

        void hookedSetClipboard(void* thisPtr, const void* text) {
            if (g_unicodeClipboard == nullptr || !g_unicodeClipboard->isEnabled() ||
                text == nullptr || g_stringContent == nullptr)
            {
                g_origSetClipboard(thisPtr, text);
                return;
            }

            const wchar_t* wide = g_stringContent(text);
            if (wide == nullptr || wide[0] == L'\0') {
                return;
            }

            const size_t len = wcslen(wide);
            const HWND hwnd = (thisPtr != nullptr)
                ? *reinterpret_cast<const HWND*>(reinterpret_cast<uintptr_t>(thisPtr) + kHwndOffset)
                : nullptr;

            if (!OpenClipboard(hwnd)) {
                return;
            }

            EmptyClipboard();

            const size_t bytes = (len + 1) * sizeof(wchar_t);
            HGLOBAL hMem = GlobalAlloc(GMEM_MOVEABLE, bytes);
            if (hMem != nullptr) {
                void* dst = GlobalLock(hMem);
                if (dst != nullptr) {
                    memcpy(dst, wide, bytes);
                    GlobalUnlock(hMem);
                    // Windows takes ownership of hMem on success; only free on failure.
                    if (SetClipboardData(CF_UNICODETEXT, hMem) == nullptr) {
                        GlobalFree(hMem);
                    }
                }
                else {
                    GlobalFree(hMem);
                }
            }

            CloseClipboard();
        }

        void* hookedGetClipboard(void* thisPtr, void* outStr) {
            if (g_unicodeClipboard == nullptr || !g_unicodeClipboard->isEnabled() ||
                outStr == nullptr || g_stringDefaultCtor == nullptr || g_stringAssign == nullptr)
            {
                return g_origGetClipboard(thisPtr, outStr);
            }

            // Always construct the caller's return CStringW first.
            g_stringDefaultCtor(outStr);

            const HWND hwnd = (thisPtr != nullptr)
                ? *reinterpret_cast<const HWND*>(reinterpret_cast<uintptr_t>(thisPtr) + kHwndOffset)
                : nullptr;

            if (!OpenClipboard(hwnd)) {
                return outStr;
            }

            HANDLE hUni = GetClipboardData(CF_UNICODETEXT);
            if (hUni != nullptr) {
                const auto* wide = static_cast<const wchar_t*>(GlobalLock(hUni));
                if (wide != nullptr) {
                    g_stringAssign(outStr, wide);
                    GlobalUnlock(hUni);
                }
            }
            else {
                // Fallback for legacy apps that only place ANSI CF_TEXT on the clipboard.
                HANDLE hAnsi = GetClipboardData(CF_TEXT);
                if (hAnsi != nullptr) {
                    const auto* ansi = static_cast<const char*>(GlobalLock(hAnsi));
                    if (ansi != nullptr) {
                        int needed = MultiByteToWideChar(CP_ACP, 0, ansi, -1, nullptr, 0);
                        if (needed > 1) {
                            std::wstring wideBuf(static_cast<size_t>(needed - 1), L'\0');
                            if (MultiByteToWideChar(CP_ACP, 0, ansi, -1, wideBuf.data(), needed) > 0) {
                                g_stringAssign(outStr, wideBuf.c_str());
                            }
                        }
                        GlobalUnlock(hAnsi);
                    }
                }
            }

            CloseClipboard();
            return outStr;
        }
    }

    UnicodeClipboard::UnicodeClipboard()
        : PatchMod{ "Unicode Clipboard",
            "Fixes copy-pasting Korean, Japanese, Chinese, and other Unicode text in-game instead of turning into '???'." }
    {
        g_unicodeClipboard = this;

        auto esl = GetModuleHandleA("ESL.dll");
        if (esl != nullptr) {
            // x64 manglings (700.2, ESL.dll): default ctor 0x18000CB1C, assign from wchar_t* 0x180003A9A,
            // GetSafeContent 0x180002E7E.
            g_stringDefaultCtor = reinterpret_cast<StringDefaultCtorFn>(GetProcAddress(esl,
                "??0?$CStringT@_WVunicode_string_trait@esl@@Vunicode_string_implement@2@@esl@@QEAA@XZ"));
            g_stringAssign = reinterpret_cast<StringAssignFn>(GetProcAddress(esl,
                "??4?$CStringT@_WVunicode_string_trait@esl@@Vunicode_string_implement@2@@esl@@QEAAAEAV01@PEB_W@Z"));
            g_stringContent = reinterpret_cast<StringContentFn>(GetProcAddress(esl,
                "?GetSafeContent@?$CStringT@_WVunicode_string_trait@esl@@Vunicode_string_implement@2@@esl@@QEBAPEB_WXZ"));
        }

        // 700.2 (x64), Pleione.dll. The ANSI clipboard set/get: a CString of the text, the owner's
        // HWND at +0x488, and the esl::win32 clipboard wrappers. Old x86 patterns (6A ? B8 ... 8B F1 8B 4D 08)
        // were __EH_prolog frames; the x64 functions are plain frame-pointer prologues:
        //   set: 0x180112342 (functions\180112342_FUN_180112342.c, 228 bytes)
        //   get: 0x18010F0A8 (functions\18010f0a8_FUN_18010f0a8.c, 147 bytes)
        auto setAddr = scan("Pleione.dll",
            "55 56 57 53 48 83 EC 38 48 8D 6C 24 30 48 C7 45 00 FE FF FF FF 48 89 D7 48 89 CE 48 89 D1 FF 15 ? ? ? ? "
            "85 C0 0F 84 ? ? ? ? FF 15 ? ? ? ? 48 8D 4D F8 48 89 FA 41 89 C0 E8 ? ? ? ? 48 8B 8E 88 04 00 00 FF 15");
        auto getAddr = scan("Pleione.dll",
            "55 56 48 83 EC 38 48 8D 6C 24 30 48 C7 45 00 FE FF FF FF 48 89 CE 48 89 55 F8 48 89 D1 FF 15 ? ? ? ? "
            "48 8B 8E 88 04 00 00 FF 15 ? ? ? ? 84 C0 74");

        if (!setAddr || !getAddr || g_stringDefaultCtor == nullptr || g_stringAssign == nullptr || g_stringContent == nullptr) {
            log("[UnicodeClipboard] Failed to locate clipboard functions or ESL string helpers.");
            return;
        }

        m_setHook = std::make_unique<FunctionHook>(*setAddr, reinterpret_cast<uintptr_t>(&hookedSetClipboard));
        m_getHook = std::make_unique<FunctionHook>(*getAddr, reinterpret_cast<uintptr_t>(&hookedGetClipboard));

        if (!m_setHook->isValid() || !m_getHook->isValid()) {
            log("[UnicodeClipboard] Failed to hook Pleione clipboard functions.");
            m_setHook.reset();
            m_getHook.reset();
            return;
        }

        g_origSetClipboard = reinterpret_cast<SetClipboardFn>(m_setHook->getOriginal());
        g_origGetClipboard = reinterpret_cast<GetClipboardFn>(m_getHook->getOriginal());

        // TODO(x64): the optional edit-box paste patch is not ported. Its x86 pattern
        // ("8B 46 14 2B CA C1 E8 16 51 A8 01 74 ? 8B 4D 08 8D 45 ? 50 FF 15", inside
        // functions\63c0ef2c of the 606.1 Pleione.dll) has no counterpart found in 700.2, so
        // over-length pastes into single-line edit boxes can still be truncated. m_editTruncPatch
        // stays at address 0, which apply() treats as "no patch".
        log("[UnicodeClipboard] Couldn't find the edit box paste code; long pastes may be truncated");

        m_isAvailable = true;
        log("[UnicodeClipboard] Hooked SetClipboard at %p and GetClipboard at %p", (void*)*setAddr, (void*)*getAddr);
    }

    UnicodeClipboard::~UnicodeClipboard() {
        undoPatch(m_editTruncPatch);
        m_setHook.reset();
        m_getHook.reset();
        g_unicodeClipboard = nullptr;
    }

    void UnicodeClipboard::apply() {
        if (!m_isAvailable || m_editTruncPatch.address == 0) {
            return;
        }

        if (m_enabled) {
            patch(m_editTruncPatch);
        }
        else {
            undoPatch(m_editTruncPatch);
        }
    }

    void UnicodeClipboard::onPatchUI() {
        if (!m_isAvailable) {
            return;
        }

        markLastPatchUILocalized();

        const char* locName = trModName(m_patchName);
        if (getMenuLanguage() != MenuLanguage::English && locName != m_patchName.c_str()) {
            std::string label = std::string(locName) + "###" + m_patchName;
            if (ImGui::Checkbox(label.c_str(), &m_enabled)) {
                apply();
            }
        }
        else {
            if (ImGui::Checkbox(m_patchName.c_str(), &m_enabled)) {
                apply();
            }
        }

        const char* locDesc = trModDesc(m_patchName, m_tooltip);
        if (locDesc != nullptr && locDesc[0] != '\0' && ImGui::IsItemHovered()) {
            ImGui::BeginTooltip();
            ImGui::PushTextWrapPos(ImGui::GetFontSize() * 24.0f);
            ImGui::TextUnformatted(locDesc);
            ImGui::PopTextWrapPos();
            ImGui::EndTooltip();
        }
    }

    void UnicodeClipboard::onConfigLoad(const Config& cfg) {
        m_enabled = cfg.get<bool>("UnicodeClipboard.Enabled").value_or(true);
        apply();
    }

    void UnicodeClipboard::onConfigSave(Config& cfg) {
        cfg.set<bool>("UnicodeClipboard.Enabled", m_enabled);
    }
}

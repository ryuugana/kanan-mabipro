#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include <Windows.h>

#include <FunctionHook.hpp>
#include <Scan.hpp>

#include "ItemTooltip.hpp"
#include "Log.hpp"

using namespace std;

namespace kanan {
    namespace {
        // Pleione.dll, the end of pleione::CItem::GetToolTipString (the item description builder;
        // the same function Show Item ID patches). Whatever the item is, it finishes with six
        // calls to the tooltip helpers, each "mov rcx,rdi / mov rdx,rsi / call rel32":
        //   _MakeCollectionBookToolTip, _MakePersonalShopLicenseToolTip, _MakePersonalShopToolTip,
        //   _MakeCampToolTip, _MakeSupportItemToolTip, _MakeJobItemToolTip
        // (606.1 x86: "push ebx; mov ecx,edi; call" - 11 bytes per call in x64, was 8).
        // The fourth, _MakeCampToolTip(item, text*), is called only from here, so it is hooked:
        // it runs once per description, after everything the game writes for the item's own
        // stats, and the text added after it lands at the end of the description. 700.2:
        // caller FUN_1803ca8e6, pattern hits at 0x1803cb3bc, the Camp call is FUN_1803da6c2.
        // The tail after the six calls is "mov rcx,rdi; call [rip+..]; test eax,eax; jle" (was
        // "mov ebx,[..]"), still unique.
        constexpr auto tooltipTailPattern =
            "48 89 F9 48 89 F2 E8 ? ? ? ? 48 89 F9 48 89 F2 E8 ? ? ? ? 48 89 F9 48 89 F2 E8 ? ? ? ? "
            "48 89 F9 48 89 F2 E8 ? ? ? ? 48 89 F9 48 89 F2 E8 ? ? ? ? 48 89 F9 48 89 F2 E8 ? ? ? ? "
            "48 89 F9 FF 15 ? ? ? ? 85 C0 7E";
        // The fourth call's E8, from the start of the pattern (3 blocks of 11 bytes + the 6-byte
        // "mov rcx,rdi; mov rdx,rsi" of the fourth).
        constexpr uintptr_t campCallOffset = 3 * 11 + 6;

        // x64 __fastcall: rcx = core::IItem*, rdx = esl::CStringT<wchar_t,..>* (the description).
        using CampTooltipFn = void(__fastcall*)(void* item, void* text);
        // esl::CStringT<wchar_t>::operator+=(const wchar_t*)
        using AppendFn = void*(__fastcall*)(void* text, const wchar_t* add);

        unique_ptr<FunctionHook> g_hook;
        AppendFn g_append{ nullptr };
        bool g_tried{ false };

        vector<ItemTooltip::Section>& sections() {
            static vector<ItemTooltip::Section> all;
            return all;
        }

        void appendSections(void* item, void* text) {
            wstring all;

            for (auto& section : sections()) {
                try {
                    auto added = section(item);

                    if (!added.empty()) {
                        all += added;
                    }
                }
                catch (...) {
                    // A section that fails leaves its text out; the description is still the game's.
                }
            }

            if (!all.empty()) {
                g_append(text, all.c_str());
            }
        }

        // Guarded: a game structure that isn't what a section expects must not take the game down.
        bool appendSectionsSafely(void* item, void* text) {
            __try {
                appendSections(item, text);
                return true;
            }
            __except (EXCEPTION_EXECUTE_HANDLER) {
                return false;
            }
        }

        void __fastcall campTooltip(void* item, void* text) {
            if (g_hook == nullptr) {
                return;
            }

            ((CampTooltipFn)g_hook->getOriginal())(item, text);

            if (item != nullptr && text != nullptr && g_append != nullptr && !sections().empty()) {
                static bool reportedFailure{ false };

                if (!appendSectionsSafely(item, text) && !reportedFailure) {
                    reportedFailure = true;
                    log("[ItemTooltip] A section crashed while building an item description; it was skipped.");
                }
            }
        }

        void install() {
            if (g_tried) {
                return;
            }

            g_tried = true;

            auto esl = GetModuleHandleA("ESL.dll");

            if (esl != nullptr) {
                // x64 mangling of esl::CStringT<wchar_t>::operator+=(const wchar_t*) (700.2).
                g_append = (AppendFn)GetProcAddress(esl,
                    "??Y?$CStringT@_WVunicode_string_trait@esl@@Vunicode_string_implement@2@@esl@@QEAAAEAV01@PEB_W@Z");
            }

            if (g_append == nullptr) {
                log("[ItemTooltip] Failed to find esl::CStringT::operator+=");
                return;
            }

            auto found = scan("Pleione.dll", tooltipTailPattern);

            if (!found) {
                log("[ItemTooltip] Failed to find the end of the item description code");
                return;
            }

            auto call = *found + campCallOffset;

            if (*(uint8_t*)call != 0xE8) {
                log("[ItemTooltip] The item description code is not as expected, not hooking.");
                return;
            }

            auto target = call + 5 + *(int32_t*)(call + 1);

            g_hook = make_unique<FunctionHook>(target, (uintptr_t)&campTooltip);

            if (!g_hook->isValid()) {
                log("[ItemTooltip] Failed to hook %p", (void*)target);
                g_hook.reset();
                return;
            }

            log("[ItemTooltip] Hooked the item description tail at %p", (void*)target);
        }
    }

    void ItemTooltip::add(const Section& section) {
        install();
        sections().push_back(section);
    }

    bool ItemTooltip::isAvailable() {
        return g_hook != nullptr;
    }
}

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
        // Pleione.dll, the end of pleione::CItem::GetToolTipString (the item description builder; the
        // same function Show Item ID patches). Whatever the item is, it finishes with these calls,
        // each "push [param_1] / mov ecx, item / call":
        //   _MakeCollectionBookToolTip, _MakePersonalShopLicenseToolTip, _MakePersonalShopToolTip,
        //   _MakeCampToolTip, _MakeSupportItemToolTip, _MakeJobItemToolTip
        // 603.3 had an extra 3-byte `ret 4` stub call between _MakeSupportItemToolTip and
        // _MakeJobItemToolTip; 603.4 no longer calls it. The fourth, _MakeCampToolTip(item, string*),
        // is called only from here, so it is hooked: it runs once per description, after everything
        // the game writes for the item's own stats, and the text added after it lands at the end of
        // the description. The first call is at +3, past "mov edi, [ebp+70h]" (the string being
        // built).
        constexpr auto tooltipTailPattern =
            "57 8B CB E8 ? ? ? ? 57 8B CB E8 ? ? ? ? 57 8B CB E8 ? ? ? ? 57 8B CB E8 ? ? ? ? "
            "57 8B CB E8 ? ? ? ? 57 8B CB E8 ? ? ? ? 8B 3D";
        // The fourth call's E8, from the start of the pattern.
        constexpr uintptr_t campCallOffset = 3 * 8 + 3;

        using CampTooltipFn = void(__thiscall*)(void* item, void* text);
        // esl::CStringT<wchar_t>::operator+=(const wchar_t*)
        using AppendFn = void*(__thiscall*)(void* text, const wchar_t* add);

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

        void __fastcall campTooltip(void* item, void* edx, void* text) {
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
                g_append = (AppendFn)GetProcAddress(esl,
                    "??Y?$CStringT@_WVunicode_string_trait@esl@@Vunicode_string_implement@2@@esl@@QAEAAV01@PB_W@Z");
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

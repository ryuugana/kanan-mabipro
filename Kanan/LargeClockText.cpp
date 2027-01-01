#include <cwchar>
#include <cstring>
#include <limits>

#include <imgui.h>

#include <Scan.hpp>

#include "Log.hpp"
#include "LargeClockText.hpp"

namespace kanan {
    // Reserved at startup next to the low-loaded game modules (see KananInit.cpp).
    void* allocateNearPermanent(size_t size);
}


using namespace std;

namespace kanan {
    // 700.2 x64 client (Pleione.dll), CGameClockView::UpdateWindow, where the clock's text is
    // formatted with the wide format string L"{1}:{2} {0} ":
    //   ...
    //   lea     rdx, [rip+disp32]          ; -> "{1}:{2} {0} "
    //   lea     rcx, [rbp-0x18]            ; local esl::CStringT<wchar_t>
    //   call    qword ptr [rip+...]        ; esl::CStringT<wchar_t>::CStringT(const wchar_t*)
    //   lea     rcx, [rbp+0x18]
    //   lea     rdx, [rbp-0x18]
    //   call    qword ptr [rip+...]        ; esl::CFormatter::Build
    // (the old x86 build pushed the format with "push imm32"). The x64 operand is a RIP-relative
    // displacement, so the patch rewrites that 4-byte disp32 to point at our own format string:
    // disp = newFormat - (leaAddress + 7). Our string must land within +/-2 GB of Pleione.dll; if
    // it doesn't, the patch is refused (logged) and the mod stays off.
    namespace {
        // Keeps the language-branch prefix so the pattern is unique (the two other format
        // branches use the same tail shape): hit = 0x180623360 in 700.2.
        constexpr auto clockPattern =
            "48 8B 9E A8 01 00 00 48 8D 4D 18 83 F8 02 0F 85 ? ? ? ? FF 15 ? ? ? ? "
            "48 8D 15 ? ? ? ? 48 8D 4D E8 FF 15 ? ? ? ? 48 8D 4D 18 48 8D 55 E8";
        constexpr uintptr_t formatLeaOffset = 0x1a;       // "48 8D 15 disp32" inside the pattern
        constexpr uintptr_t formatDispOffset = 0x1d;      // its disp32 (7-byte instruction: +3)
        constexpr auto originalFormat = L"{1}:{2} {0} ";
    }

    static const wchar_t g_largeClockFormat[] = L"<large>{1}:{2} {0} </large>";

    // The format string has to be reachable with a 32-bit RIP-relative displacement from the
    // clock code. Kanan's own module (version.dll) is loaded at 0x7FFE..., far out of reach of
    // the low-loaded game modules, so keep a copy next to the game code instead.
    static wchar_t* allocateNearWideString(const wchar_t* s, uintptr_t target) {
        // 701.1: the low address space is full by now - use the pool reserved at startup.
        if (auto mem = kanan::allocateNearPermanent((wcslen(s) + 1) * sizeof(wchar_t))) {
            memcpy(mem, s, (wcslen(s) + 1) * sizeof(wchar_t));
            return (wchar_t*)mem;
        }

        SYSTEM_INFO si{};
        GetSystemInfo(&si);

        const uintptr_t granularity = si.dwAllocationGranularity ? si.dwAllocationGranularity : 0x10000;
        const uintptr_t reach = 0x7FFF0000;
        const uintptr_t lowLimit = target > reach ? target - reach : 0x10000;
        const uintptr_t highLimit = target + reach;
        const uintptr_t base = target & ~(granularity - 1);
        const size_t bytes = (wcslen(s) + 1) * sizeof(wchar_t);

        for (uintptr_t addr = base; addr >= lowLimit; addr -= granularity) {
            if (auto mem = VirtualAlloc((LPVOID)addr, 0x1000, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE)) {
                memcpy(mem, s, bytes);
                return (wchar_t*)mem;
            }

            if (addr < granularity) {
                break;
            }
        }

        for (uintptr_t addr = base + granularity; addr < highLimit; addr += granularity) {
            if (auto mem = VirtualAlloc((LPVOID)addr, 0x1000, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE)) {
                memcpy(mem, s, bytes);
                return (wchar_t*)mem;
            }
        }

        return nullptr;
    }

    // Kept free of C++ objects so the SEH guard can protect it.
    static bool isOriginalFormat(const wchar_t* format) {
        __try {
            return format != nullptr && wcscmp(format, originalFormat) == 0;
        }
        __except (EXCEPTION_EXECUTE_HANDLER) {
            return false;
        }
    }

    LargeClockText::LargeClockText()
        : PatchMod{ "Large Clock Text", "" },
        m_isEnabled{ false },
        m_isReady{ false },
        m_patch{}
    {
        log("[LargeClockText] Entering constructor...");

        auto address = scan("Pleione.dll", clockPattern);

        if (!address) {
            log("[LargeClockText] Failed to find the clock format");
            log("[LargeClockText] Leaving constructor");
            return;
        }

        auto leaAddress = *address + formatLeaOffset;
        auto dispAddress = *address + formatDispOffset;
        auto leaEnd = leaAddress + 7;
        auto format = (const wchar_t*)(leaEnd + *(const int32_t*)dispAddress);

        if (!isOriginalFormat(format)) {
            log("[LargeClockText] The clock format at %p isn't the one expected", (void*)dispAddress);
            log("[LargeClockText] Leaving constructor");
            return;
        }

        // The new string must be reachable with a 32-bit RIP-relative displacement.
        auto newFormat = (uintptr_t)allocateNearWideString(g_largeClockFormat, leaEnd);

        if (newFormat == 0) {
            log("[LargeClockText] Failed to allocate the clock text near Pleione.dll");
            log("[LargeClockText] Leaving constructor");
            return;
        }

        auto delta = (int64_t)newFormat - (int64_t)leaEnd;

        if (delta < std::numeric_limits<int32_t>::min() || delta > std::numeric_limits<int32_t>::max()) {
            log("[LargeClockText] The new clock format is out of reach of the clock code (%p vs %p)", (void*)newFormat, (void*)leaEnd);
            log("[LargeClockText] Leaving constructor");
            return;
        }

        auto disp = (uint32_t)(int32_t)delta;

        m_patch.address = dispAddress;
        m_patch.bytes = {
            (int16_t)(disp & 0xFF), (int16_t)((disp >> 8) & 0xFF),
            (int16_t)((disp >> 16) & 0xFF), (int16_t)((disp >> 24) & 0xFF)
        };
        m_isReady = true;

        log("[LargeClockText] Found the clock format at %p", (void*)dispAddress);
        log("[LargeClockText] Leaving constructor");
    }

    void LargeClockText::apply() {
        if (!m_isReady) {
            return;
        }

        log("[LargeClockText] Toggling %s", m_isEnabled ? "on" : "off");

        if (m_isEnabled) {
            patch(m_patch);
        }
        else {
            undoPatch(m_patch);
        }
    }

    void LargeClockText::onPatchUI() {
        if (!m_isReady) {
            return;
        }

        if (ImGui::Checkbox("Large Clock Text", &m_isEnabled)) {
            apply();
        }

        if (ImGui::IsItemHovered()) {
            ImGui::SetTooltip("Shows the in-game clock in large text.\nThe text can get cut off.");
        }
    }

    void LargeClockText::onConfigLoad(const Config& cfg) {
        m_isEnabled = cfg.get<bool>("LargeClockText.Enabled").value_or(false);

        if (m_isEnabled) {
            apply();
        }
    }

    void LargeClockText::onConfigSave(Config& cfg) {
        cfg.set<bool>("LargeClockText.Enabled", m_isEnabled);
    }
}

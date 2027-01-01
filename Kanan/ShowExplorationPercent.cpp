#include <cstdint>
#include <cstdio>
#include <cstring>
#include <cwchar>

#include <intrin.h>

#include <imgui.h>

#include <Scan.hpp>

#include "Log.hpp"
#include "ShowExplorationPercent.hpp"

namespace kanan {
    // Reserved at startup next to the low-loaded game modules (see KananInit.cpp).
    void* allocateNearPermanent(size_t size);
}


namespace kanan {
    //
    // Character window, exploration level line (Pleione.dll, 700.2 x64), inside FUN_180425b4a:
    //
    //   18042713f  mov r12, [rdi+0x258]                 ; the text widget
    //   180427146  test r12, r12 / je                   ; not there yet?
    //   18042714f  call CLocalizer::Instance()
    //   180427158  lea rdx, [rip+disp]  -> L"code.interface.window.character.explo_level"   <- ours
    //   18042715f  lea rcx, [rbp+0x220]                 ; key CStringT
    //   180427166  call CStringT(wchar_t const*)
    //   18042716c  lea rdx, [rbp+0xd8]                  ; the CFormatter
    //   180427173  lea r8,  [rbp+0x220]                 ; key
    //   18042717a  mov rcx, r14                         ; localizer
    //   18042717d  call CLocalizer::GetLocalText
    //   180427183  mov rcx, rsi                         ; the character's parameters
    //   180427186  call [IParameterBase2::GetExploLevel]                       <- hooked
    //   18042718c  lea rcx, [rbp+0xd8]
    //   180427193  mov edx, eax
    //   180427195  call [esl::CFormatter::operator<<(unsigned short)]           <- hooked
    //   18042719b  ...                                  ; text -> [r12+0x68] (set text)
    //
    // As in AstralWorld, the localizer gives back unknown text as-is, so our text becomes the format:
    // {0} is the percentage we insert first, {1} is the level the game inserts afterwards.
    //
    // The old x86 mod patched a `push imm32` (5 bytes) to our text and replaced the 6-byte IAT call
    // with `90 E8` to a naked stub that called GetExploExpPercent, formatted the percent, fed it to
    // the CFormatter and tail-jumped to GetExploLevel. Here the text load is a 7-byte RIP-relative
    // `lea` (disp32 re-pointed at our text near Pleione) and the two calls are intercepted through
    // hooks on the ESL / Standard exports themselves, keyed on the return address inside the block.
    constexpr auto exploBlockPattern =
        "4C 8B A7 58 02 00 00 4D 85 E4 0F 84 ? ? ? ? FF 15 ? ? ? ? 49 89 C6 48 8D 15 ? ? ? ? "
        "48 8D 8D 20 02 00 00 FF 15 ? ? ? ? 48 8D 95 D8 00 00 00 4C 8D 85 20 02 00 00 4C 89 F1 "
        "FF 15 ? ? ? ? 48 89 F1 FF 15 ? ? ? ? 48 8D 8D D8 00 00 00 89 C2 FF 15";

    constexpr uintptr_t kTextLeaOffset = 0x19;         // 0x180427158: lea rdx,[rip+disp32]
    constexpr uintptr_t kGetExploLevelCallOffset = 0x47; // 0x180427186: call [GetExploLevel]
    constexpr uintptr_t kInsertCallOffset = 0x56;      // 0x180427195: call [CFormatter::operator<<(G)]

    using GetExploExpPercentFn = float(__fastcall*)(void* parameters);
    using InsertTextFn = void* (__fastcall*)(void* formatter, const wchar_t* text);
    using InsertUShortFn = void* (__fastcall*)(void* formatter, unsigned short value);
    using GetExploLevelFn = unsigned short(__fastcall*)(void* parameters);

    static wchar_t g_explorationText[]{ L"Expl Lv{1} {0}%" };
    static wchar_t* g_explorationTextNear{ nullptr };
    static wchar_t g_percentText[16]{};

    static GetExploExpPercentFn g_getExploExpPercent{ nullptr };  // core::IParameter::GetExploExpPercent() const
    static InsertTextFn g_insertText{ nullptr };                  // esl::CFormatter::operator<<(wchar_t const*)

    // Return addresses inside FUN_180425b4a (block + 0x4D / block + 0x5C).
    static uintptr_t g_levelCallReturn{ 0 };
    static uintptr_t g_levelInsertReturn{ 0 };
    static void* g_lastParameters{ nullptr };

    static ShowExplorationPercent* g_mod{ nullptr };

    // Allocates a page within +-2 GB of TARGET, so a RIP-relative reference from TARGET's module
    // can reach it.
    static void* allocateNear(uintptr_t target, size_t size, DWORD protection) {
        // 701.1: the low address space is full by now - use the pool reserved at startup.
        if (auto mem = kanan::allocateNearPermanent(size)) {
            return mem;
        }

        SYSTEM_INFO si{};
        GetSystemInfo(&si);

        const uintptr_t granularity = si.dwAllocationGranularity ? si.dwAllocationGranularity : 0x10000;
        const uintptr_t reach = 0x7FFF0000;
        const uintptr_t lowLimit = target > reach ? target - reach : 0x10000;
        const uintptr_t highLimit = target + reach;
        const uintptr_t base = target & ~(granularity - 1);

        for (uintptr_t addr = base; addr >= lowLimit; addr -= granularity) {
            if (auto mem = VirtualAlloc((LPVOID)addr, size, MEM_RESERVE | MEM_COMMIT, protection)) {
                return mem;
            }

            if (addr < granularity) {
                break;
            }
        }

        for (uintptr_t addr = base + granularity; addr < highLimit; addr += granularity) {
            if (auto mem = VirtualAlloc((LPVOID)addr, size, MEM_RESERVE | MEM_COMMIT, protection)) {
                return mem;
            }
        }

        return nullptr;
    }

    // The function an `FF 15 disp32` call goes through the IAT to.
    static uintptr_t iatCallTarget(uintptr_t call) {
        if (*(uint8_t*)call != 0xFF || *(uint8_t*)(call + 1) != 0x15) {
            return 0;
        }

        auto slot = call + 6 + *(int32_t*)(call + 2);

        return *(uintptr_t*)slot;
    }

    static void addDword(std::vector<int16_t>& bytes, uint32_t value) {
        for (int i = 0; i < 4; ++i) {
            bytes.push_back((int16_t)((value >> (i * 8)) & 0xFF));
        }
    }

    void* __fastcall ShowExplorationPercent::hookLevelInsert(void* formatter, unsigned short level) {
        auto self = g_mod;

        if (self == nullptr || self->m_levelInsertHook == nullptr) {
            return formatter;
        }

        auto original = (decltype(hookLevelInsert)*)self->m_levelInsertHook->getOriginal();

        // Insert the percentage before the level, only for the exploration line's own insertion.
        if (self->m_isEnabled && g_insertText != nullptr && g_getExploExpPercent != nullptr &&
            (uintptr_t)_ReturnAddress() == g_levelInsertReturn) {
            auto parameters = g_lastParameters;

            g_lastParameters = nullptr;

            if (parameters != nullptr) {
                swprintf_s(g_percentText, L"%.1f", g_getExploExpPercent(parameters) * 100.0);
                g_insertText(formatter, g_percentText);
            }
        }

        return original(formatter, level);
    }

    unsigned short __fastcall ShowExplorationPercent::hookGetExploLevel(void* parameters) {
        auto self = g_mod;

        if (self == nullptr || self->m_getExploLevelHook == nullptr) {
            return 0;
        }

        auto original = (decltype(hookGetExploLevel)*)self->m_getExploLevelHook->getOriginal();

        // Remember the parameters the exploration line calls GetExploLevel on; the operator<< call
        // right after it uses the same object for the percentage.
        if (self->m_isEnabled && (uintptr_t)_ReturnAddress() == g_levelCallReturn) {
            g_lastParameters = parameters;
        }

        return original(parameters);
    }

    ShowExplorationPercent::ShowExplorationPercent()
        : PatchMod{ "Show Exploration Percent", "" },
        m_isEnabled{ false },
        m_isReady{ false },
        m_textPatch{},
        m_levelInsertHook{},
        m_getExploLevelHook{}
    {
        g_mod = this;

        auto esl = GetModuleHandleA("ESL.dll");
        auto standard = GetModuleHandleA("Standard.dll");

        auto getExploLevel = standard ? (uintptr_t)GetProcAddress(standard, "?GetExploLevel@IParameterBase2@core@@QEBAGXZ") : 0;
        g_getExploExpPercent = standard ? (GetExploExpPercentFn)GetProcAddress(standard,
            "?GetExploExpPercent@IParameter@core@@QEBAMXZ") : nullptr;
        auto insertUShort = esl ? (uintptr_t)GetProcAddress(esl, "??6CFormatter@esl@@QEAAAEAV01@G@Z") : 0;
        g_insertText = esl ? (InsertTextFn)GetProcAddress(esl, "??6CFormatter@esl@@QEAAAEAV01@PEB_W@Z") : nullptr;

        if (getExploLevel == 0 || g_getExploExpPercent == nullptr || insertUShort == 0 || g_insertText == nullptr) {
            log("[ShowExplorationPercent] Failed to find the game functions it needs.");
            return;
        }

        auto address = scan("Pleione.dll", exploBlockPattern);

        if (!address) {
            log("[ShowExplorationPercent] Failed to find the exploration level text.");
            return;
        }

        const auto block = *address;
        const auto textSite = block + kTextLeaOffset;
        const auto levelCallSite = block + kGetExploLevelCallOffset;
        const auto insertCallSite = block + kInsertCallOffset;

        if (*(uint8_t*)textSite != 0x48 || *(uint8_t*)(textSite + 1) != 0x8D) {
            log("[ShowExplorationPercent] Exploration level text is not as expected, not patching.");
            return;
        }

        const auto keyText = (const wchar_t*)(textSite + 7 + *(int32_t*)(textSite + 3));

        if (keyText == nullptr || wcscmp(keyText, L"code.interface.window.character.explo_level") != 0 ||
            iatCallTarget(levelCallSite) != getExploLevel || iatCallTarget(insertCallSite) != insertUShort) {
            log("[ShowExplorationPercent] Exploration level text is not as expected, not patching.");
            return;
        }

        // Our text, where the game's lea can reach it.
        g_explorationTextNear = (wchar_t*)allocateNear(block, 0x1000, PAGE_READWRITE);

        if (g_explorationTextNear == nullptr) {
            log("[ShowExplorationPercent] Failed to allocate the exploration text near Pleione.dll");
            return;
        }

        wcscpy_s(g_explorationTextNear, 0x1000 / sizeof(wchar_t), g_explorationText);

        const auto rel = (intptr_t)g_explorationTextNear - (intptr_t)(textSite + 7);

        if (rel < -0x7FFF0000 || rel > 0x7FFF0000) {
            log("[ShowExplorationPercent] The exploration text (%p) is out of reach of %p",
                (void*)g_explorationTextNear, (void*)textSite);
            return;
        }

        log("[ShowExplorationPercent] Found exploration level text at %p", (void*)block);

        // lea rdx,[rip+disp32] -> our text.
        m_textPatch.address = textSite + 3;
        addDword(m_textPatch.bytes, (uint32_t)(int32_t)rel);

        g_levelCallReturn = block + kGetExploLevelCallOffset + 6;
        g_levelInsertReturn = block + kInsertCallOffset + 6;

        m_getExploLevelHook = std::make_unique<FunctionHook>(getExploLevel, (uintptr_t)&ShowExplorationPercent::hookGetExploLevel);
        m_levelInsertHook = std::make_unique<FunctionHook>(insertUShort, (uintptr_t)&ShowExplorationPercent::hookLevelInsert);

        if (!m_getExploLevelHook->isValid() || !m_levelInsertHook->isValid()) {
            log("[ShowExplorationPercent] Failed to hook GetExploLevel / CFormatter::operator<<(unsigned short)");
            m_getExploLevelHook.reset();
            m_levelInsertHook.reset();
            return;
        }

        m_isReady = true;
    }

    ShowExplorationPercent::~ShowExplorationPercent() {
        if (m_levelInsertHook != nullptr) {
            m_levelInsertHook->remove();
        }

        if (m_getExploLevelHook != nullptr) {
            m_getExploLevelHook->remove();
        }

        g_mod = nullptr;
    }

    void ShowExplorationPercent::apply() {
        if (!m_isReady) {
            return;
        }

        log("[ShowExplorationPercent] Toggling %s", m_isEnabled ? "on" : "off");

        if (m_isEnabled) {
            patch(m_textPatch);
        }
        else {
            undoPatch(m_textPatch);
        }
    }

    void ShowExplorationPercent::onPatchUI() {
        if (!m_isReady) {
            return;
        }

        if (ImGui::Checkbox("Show Exploration Percent", &m_isEnabled)) {
            apply();
        }

        if (ImGui::IsItemHovered()) {
            ImGui::SetTooltip("Shows how far you are towards your next exploration level in the character window.");
        }
    }

    void ShowExplorationPercent::onConfigLoad(const Config& cfg) {
        m_isEnabled = cfg.get<bool>("ShowExplorationPercent.Enabled").value_or(false);

        if (m_isEnabled) {
            apply();
        }
    }

    void ShowExplorationPercent::onConfigSave(Config& cfg) {
        cfg.set<bool>("ShowExplorationPercent.Enabled", m_isEnabled);
    }
}

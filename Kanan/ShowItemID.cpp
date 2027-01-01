#include <cstdint>
#include <cstdio>
#include <cstring>
#include <cwchar>

#include <imgui.h>

#include <Scan.hpp>

#include "Log.hpp"
#include "ShowItemID.hpp"

namespace kanan {
    // Reserved at startup next to the low-loaded game modules (see KananInit.cpp).
    void* allocateNearPermanent(size_t size);
}


namespace kanan {
    //
    // Item description builder (Pleione.dll, 700.2 x64): FUN_1803ca8e6 (3906 bytes, 15 callers):
    //
    //   __int64 __fastcall FUN_1803ca8e6(IItem* item /*rcx*/, CString* out /*rdx*/, void* a3 /*r8*/,
    //                                    int a4 /*r9d*/)
    //
    //   +0x00  push rbp / push r15 / push r14 / push r13 / ...        <- hooked at the entry to
    //   ...                                                              remember the item's id
    //   +0x2C  mov rdi, rcx                          (item is kept in RDI for the whole body)
    //   ...
    //   +0x4D7 mov rcx, rbp / call [CStringT::~CStringT]
    //   +0x4E0 lea rdx, [rip+disp]  -> L"<color=1>" (0x180896aa0)     <- our text points here
    //   +0x4ED mov r12, [CStringT::operator+=] / mov rcx, rsi / call r12
    //
    // (Old 606.1: entry pattern hit the function start with ECX = the item and the text pattern hit
    //  fn+0x4B4 with `<color=1>` pushed 5 bytes later; the stack slots moved from +68h to the
    //  registers above.)
    //
    // The item ID is the value core::IItem::GetDBClassId returns: 700.2 = `mov eax,[rcx+0x14]; ret`
    // (Standard.dll ?GetDBClassId@IItem@core@@QEBAKXZ), old x86 = [item+0Ch].
    constexpr auto entryPattern =
        "55 41 57 41 56 41 55 41 54 56 57 53 48 81 EC ? ? ? ? 48 8D AC 24 ? ? ? ? 48 C7 45 ? FE FF FF FF 45 89 CF 4D 89 C6 48 89 D6 48 89 CF 48 8B 0D ? ? ? ? 4C 89 C2 E8 ? ? ? ?";

    // call [CStringT::~CStringT] / lea rdx,[rip+disp] <color=1> / mov r12,[CStringT::operator+=] /
    // mov rcx,rsi / call r12   (match + 9 = the lea)
    constexpr auto textPattern = "48 89 E9 FF 15 ? ? ? ? 48 8D 15 ? ? ? ? 4C 8B 25 ? ? ? ? 48 89 F1 41 FF D4";

    constexpr uintptr_t kDbClassIdOffset = 0x14;
    constexpr size_t kItemTextCount = 64;

    static uint32_t g_itemId{ 0 };
    static const wchar_t* g_originalText{ nullptr };   // the game's L"<color=1>"
    static wchar_t* g_itemText{ nullptr };             // near Pleione, the lea at the text site points here

    static ShowItemID* g_mod{ nullptr };

    // Allocates a page within +-2 GB of TARGET with the given protection, so a RIP-relative
    // reference from TARGET's module can reach it.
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

    static void addDword(std::vector<int16_t>& bytes, uint32_t value) {
        for (int i = 0; i < 4; ++i) {
            bytes.push_back((int16_t)((value >> (i * 8)) & 0xFF));
        }
    }

    uintptr_t __fastcall ShowItemID::hookItemDescription(void* item, void* out, void* a3, int a4) {
        auto self = g_mod;

        if (self == nullptr || self->m_hook == nullptr) {
            return 0;
        }

        auto original = (decltype(hookItemDescription)*)self->m_hook->getOriginal();

        if (self->m_isEnabled && item != nullptr && g_itemText != nullptr) {
            g_itemId = *(uint32_t*)((uintptr_t)item + kDbClassIdOffset);
            swprintf_s(g_itemText, kItemTextCount, L"\nItem ID: %u%s", g_itemId,
                g_originalText != nullptr ? g_originalText : L"<color=1>");
        }

        return original(item, out, a3, a4);
    }

    ShowItemID::ShowItemID()
        : PatchMod{ "Show Item ID", "" },
        m_isEnabled{ false },
        m_isReady{ false },
        m_textPatch{},
        m_hook{}
    {
        g_mod = this;

        // 700.2: the builder's entry (0x1803ca8e6) and the `<color=1>` lea inside it (0x1803cadc6).
        auto entry = scan("Pleione.dll", entryPattern);
        auto text = scan("Pleione.dll", textPattern);

        if (!entry || !text) {
            log("[ShowItemID] Failed to find the item description code (%p %p).",
                (void*)entry.value_or(0), (void*)text.value_or(0));
            return;
        }

        auto entryAddress = *entry;
        auto textSite = *text + 9;              // the `lea rdx,[rip+disp32]` of L"<color=1>"

        if (*(uint8_t*)textSite != 0x48 || *(uint8_t*)(textSite + 1) != 0x8D) {
            log("[ShowItemID] Item description text site is not as expected at %p, not patching.", (void*)textSite);
            return;
        }

        g_originalText = (const wchar_t*)(textSite + 7 + *(int32_t*)(textSite + 3));

        if (textSite < entryAddress || textSite - entryAddress > 0x1000 || g_originalText == nullptr ||
            wcscmp(g_originalText, L"<color=1>") != 0) {
            log("[ShowItemID] Item description code is not as expected, not patching.");
            return;
        }

        // The buffer the game's `<color=1>` load points at. It is written on every described item
        // (the hook below), so it has to live within +-2 GB of Pleione for the lea's disp32.
        g_itemText = (wchar_t*)allocateNear(entryAddress, 0x1000, PAGE_READWRITE);

        if (g_itemText == nullptr) {
            log("[ShowItemID] Failed to allocate the item text near Pleione.dll");
            return;
        }

        wcscpy_s(g_itemText, 0x1000 / sizeof(wchar_t), L"<color=1>");

        auto rel = (intptr_t)g_itemText - (intptr_t)(textSite + 7);

        if (rel < -0x7FFF0000 || rel > 0x7FFF0000) {
            log("[ShowItemID] The item text buffer (%p) is out of reach of %p", (void*)g_itemText, (void*)textSite);
            return;
        }

        m_hook = std::make_unique<FunctionHook>(entryAddress, (uintptr_t)&ShowItemID::hookItemDescription);

        if (!m_hook->isValid()) {
            log("[ShowItemID] Failed to hook the item description code at %p", (void*)entryAddress);
            return;
        }

        log("[ShowItemID] Found item description code at %p and %p", (void*)entryAddress, (void*)textSite);

        // lea rdx,[rip+disp32] -> our buffer
        m_textPatch.address = textSite + 3;
        addDword(m_textPatch.bytes, (uint32_t)(int32_t)rel);

        m_isReady = true;
    }

    ShowItemID::~ShowItemID() {
        if (m_hook != nullptr) {
            m_hook->remove();
        }

        g_mod = nullptr;
    }

    void ShowItemID::apply() {
        if (!m_isReady) {
            return;
        }

        log("[ShowItemID] Toggling %s", m_isEnabled ? "on" : "off");

        if (m_isEnabled) {
            patch(m_textPatch);
        }
        else {
            undoPatch(m_textPatch);
        }
    }

    void ShowItemID::onPatchUI() {
        if (!m_isReady) {
            return;
        }

        if (ImGui::Checkbox("Show Item ID", &m_isEnabled)) {
            apply();
        }

        if (ImGui::IsItemHovered()) {
            ImGui::SetTooltip("Shows the item's ID number in item descriptions.");
        }
    }

    void ShowItemID::onConfigLoad(const Config& cfg) {
        m_isEnabled = cfg.get<bool>("ShowItemID.Enabled").value_or(false);

        if (m_isEnabled) {
            apply();
        }
    }

    void ShowItemID::onConfigSave(Config& cfg) {
        cfg.set<bool>("ShowItemID.Enabled", m_isEnabled);
    }
}

#include <climits>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <cwchar>

#include <imgui.h>

#include <Scan.hpp>

#include "Log.hpp"
#include "ShowPoisonDurability.hpp"

namespace kanan {
    // Reserved at startup next to the low-loaded game modules (see KananInit.cpp).
    void* allocateNearPermanent(size_t size);
}


namespace kanan {
    using GetPoisonDurabilityFn = unsigned long(__fastcall*)(void* item);
    using IsPoisonedFn = bool(__fastcall*)(void* item);

    static GetPoisonDurabilityFn g_getPoisonDurability{ nullptr };
    static wchar_t* g_poisonText{ nullptr };          // near Pleione; the description's `</color>` points here
    static constexpr size_t kPoisonTextCount = 256;
    static constexpr const wchar_t* kDefaultPoisonText = L"</color>";

    static unsigned long g_poisonTextDurability{ ULONG_MAX };

    static ShowPoisonDurability* g_mod{ nullptr };

    // 700.2 x64 item description builder (Pleione.dll FUN_1803ca8e6). Two copies of the poison block:
    //   test al,al / je / mov rcx,rdi / call [IItem::IsPoisoned] / test al,al / je /
    //   lea rdx,"<color=6>" / mov rcx,rsi / call [CStringT::operator+=] / ...
    //   ... / lea rdx,"</color>" / mov rcx,rsi / call [CStringT::operator+=]
    // Old x86: `mov ecx,[ebp+68h]` etc. and the literal was pushed (`68 imm32`) 0x22 bytes after the
    // start of the block; here the literal is a `lea rdx,[rip+disp32]` and sits at +0x2E (copy 1,
    // 0x1803cab2e) or +0x2D (copy 2, 0x1803cad9f). Both point at the same L"</color>" (0x180896180).
    constexpr auto poisonBlockPattern =
        "84 C0 74 ? 48 89 F9 FF 15 ? ? ? ? 84 C0 74 ? 48 8D 15 ? ? ? ? 48 89 F1 FF 15 ? ? ? ?";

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

    bool __fastcall ShowPoisonDurability::hookIsPoisoned(void* item) {
        auto self = g_mod;

        if (self == nullptr || self->m_isPoisonedHook == nullptr) {
            return false;
        }

        auto original = (decltype(hookIsPoisoned)*)self->m_isPoisonedHook->getOriginal();

        // IsPoisoned runs for every poison check in the game, so only format when the value changes.
        if (self->m_enabled && item != nullptr && g_getPoisonDurability != nullptr && g_poisonText != nullptr) {
            __try {
                const unsigned long durability = g_getPoisonDurability(item);

                if (durability != g_poisonTextDurability) {
                    g_poisonTextDurability = durability;
                    swprintf_s(g_poisonText, kPoisonTextCount, L"\n\nPoison Durability: %lu/100%s", durability, kDefaultPoisonText);
                }
            }
            __except (EXCEPTION_EXECUTE_HANDLER) {
            }
        }

        return original(item);
    }

    ShowPoisonDurability::ShowPoisonDurability()
        : PatchMod{ "Show Poison Durability", "Shows how much poison durability is left on poisoned items." },
        m_enabled{ false },
        m_isAvailable{ false },
        m_patches{},
        m_isPoisonedHook{}
    {
        log("[ShowPoisonDurability] Entering constructor...");

        g_mod = this;

        auto standard = GetModuleHandleA("Standard.dll");
        auto isPoisoned = standard ? (uintptr_t)GetProcAddress(standard, "?IsPoisoned@IItem@core@@QEBA_NXZ") : 0;
        auto getItemPoison = standard ? (uintptr_t)GetProcAddress(standard, "?GetItemPoison@IItem@core@@QEBAGXZ") : 0;
        g_getPoisonDurability = standard
            ? (GetPoisonDurabilityFn)GetProcAddress(standard, "?GetItemPotionPoisonDurability@IItem@core@@QEBAKXZ")
            : nullptr;

        // 700.2 IsPoisoned: sub rsp,0x28 / call GetItemPoison / test ax,ax / setne al / add rsp,0x28 / ret
        const bool isPoisonedAsExpected = isPoisoned != 0 && *(uint8_t*)(isPoisoned) == 0x48 &&
            *(uint8_t*)(isPoisoned + 1) == 0x83 && *(uint8_t*)(isPoisoned + 2) == 0xEC &&
            *(uint8_t*)(isPoisoned + 3) == 0x28 && *(uint8_t*)(isPoisoned + 4) == 0xE8 &&
            (getItemPoison == 0 || isPoisoned + 9 + *(int32_t*)(isPoisoned + 5) == getItemPoison);

        if (!isPoisonedAsExpected || g_getPoisonDurability == nullptr) {
            log("[ShowPoisonDurability] Failed to find IItem::IsPoisoned or it has unexpected code.");
            log("[ShowPoisonDurability] Leaving constructor.");
            return;
        }

        m_isPoisonedHook = std::make_unique<FunctionHook>(isPoisoned, (uintptr_t)&ShowPoisonDurability::hookIsPoisoned);

        if (!m_isPoisonedHook->isValid()) {
            log("[ShowPoisonDurability] Failed to hook IItem::IsPoisoned at %p", (void*)isPoisoned);
            log("[ShowPoisonDurability] Leaving constructor.");
            return;
        }

        // The item description adds "`</color>`" right after the poison line. There are two copies of
        // this code (AstralWorld patched only the second one); patch both.
        std::vector<uintptr_t> colorSites{};

        auto address = scan("Pleione.dll", poisonBlockPattern);

        while (address) {
            const auto hit = *address;
            uintptr_t site = 0;

            // The `</color>` lea is 0x2E (copy 1) or 0x2D (copy 2) bytes in: try both and keep the
            // one that really loads L"</color>".
            for (auto offset : { 0x2Eu, 0x2Du }) {
                const auto candidate = hit + offset;

                if (*(uint8_t*)candidate != 0x48 || *(uint8_t*)(candidate + 1) != 0x8D ||
                    *(uint8_t*)(candidate + 2) != 0x15) {
                    continue;
                }

                auto text = (const wchar_t*)(candidate + 7 + *(int32_t*)(candidate + 3));

                if (text != nullptr && wcscmp(text, L"</color>") == 0) {
                    site = candidate;
                    break;
                }
            }

            if (site != 0) {
                colorSites.emplace_back(site);
                log("[ShowPoisonDurability] Found an item description at %p", (void*)site);
            }
            else {
                log("[ShowPoisonDurability] Unexpected code at %p, skipping it.", (void*)hit);
            }

            address = scan("Pleione.dll", hit + 1, poisonBlockPattern);
        }

        if (colorSites.empty()) {
            log("[ShowPoisonDurability] Failed to find the item description.");
            log("[ShowPoisonDurability] Leaving constructor.");
            return;
        }

        g_poisonText = (wchar_t*)allocateNear(colorSites.front(), 0x1000, PAGE_READWRITE);

        if (g_poisonText == nullptr) {
            log("[ShowPoisonDurability] Failed to allocate the poison text near Pleione.dll.");
            log("[ShowPoisonDurability] Leaving constructor.");
            return;
        }

        wcscpy_s(g_poisonText, 0x1000 / sizeof(wchar_t), kDefaultPoisonText);

        for (auto site : colorSites) {
            const auto rel = (intptr_t)g_poisonText - (intptr_t)(site + 7);

            if (rel < -0x7FFF0000 || rel > 0x7FFF0000) {
                log("[ShowPoisonDurability] The poison text buffer (%p) is out of reach of %p", (void*)g_poisonText, (void*)site);
                continue;
            }

            Patch p{};
            p.address = site + 3;   // the disp32 of `lea rdx,[rip+disp32]`
            p.bytes = {
                (int16_t)((uint32_t)rel & 0xFF),
                (int16_t)(((uint32_t)rel >> 8) & 0xFF),
                (int16_t)(((uint32_t)rel >> 16) & 0xFF),
                (int16_t)(((uint32_t)rel >> 24) & 0xFF)
            };
            m_patches.emplace_back(p);
        }

        m_isAvailable = m_patches.size() == colorSites.size() && !m_patches.empty();

        if (!m_isAvailable) {
            log("[ShowPoisonDurability] Failed to find the item description.");
        }

        log("[ShowPoisonDurability] Leaving constructor.");
    }

    ShowPoisonDurability::~ShowPoisonDurability() {
        if (m_isPoisonedHook != nullptr) {
            m_isPoisonedHook->remove();
        }

        g_mod = nullptr;
    }

    void ShowPoisonDurability::apply() {
        if (!m_isAvailable) {
            return;
        }

        log("[ShowPoisonDurability] Toggling %s", m_enabled ? "on" : "off");

        for (auto& p : m_patches) {
            if (m_enabled) {
                patch(p);
            }
            else {
                undoPatch(p);
            }
        }
    }

    void ShowPoisonDurability::onPatchUI() {
        if (!m_isAvailable) {
            return;
        }

        if (ImGui::Checkbox("Show Poison Durability", &m_enabled)) {
            apply();
        }

        if (ImGui::IsItemHovered()) {
            ImGui::SetTooltip("Shows how much poison durability is left on poisoned items.");
        }
    }

    void ShowPoisonDurability::onConfigLoad(const Config& cfg) {
        m_enabled = cfg.get<bool>("ShowPoisonDurability.Enabled").value_or(false);

        if (m_enabled) {
            apply();
        }
    }

    void ShowPoisonDurability::onConfigSave(Config& cfg) {
        cfg.set<bool>("ShowPoisonDurability.Enabled", m_enabled);
    }
}

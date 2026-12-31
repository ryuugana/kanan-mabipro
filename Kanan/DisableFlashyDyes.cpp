#include <imgui.h>

#include <cstdint>
#include <memory>

#include <FunctionHook.hpp>
#include <Scan.hpp>

#include "Log.hpp"
#include "DisableFlashyDyes.hpp"

using namespace std;

namespace kanan {
    // 700.2 x64: the function that copies an item's three dye colours into an appearance slot
    // (old 606.1 Pleione FUN_6394b4fc, 593 bytes, 8 callers), now Pleione.dll 0x180210DB8, 827 bytes,
    // 9 callers (same body: stride 0x38 slot, SItemDBDesc::IsUsingC4Layer, CMessage 0x5AB with a
    // 5000 ms PostScheduled, and param_6 - the colour pointer - is passed on to later builders, so
    // the colours are changed in place where they are read, like the old hook did).
    //   ctor: base = rcx, param_2 = edx, param_3 = r8, param_4 = r9d,
    //         param_5 (byte) = [rsp+28h], param_6 (uint32_t* colours) = [rsp+30h], ...
    // Inside it, the colour copy is:
    //   180210E9A: 8B 01                 mov eax,[rcx]
    //   180210E9C: 41 89 44 24 14        mov [r12+14h],eax     ; slot+24h  (was slot+1Ch in 606.1)
    //   180210EA1: 8B 41 04              mov eax,[rcx+4]
    //   180210EA4: 41 89 44 24 18        mov [r12+18h],eax     ; slot+28h  (was slot+20h)
    //   180210EA9: 8B 41 08              mov eax,[rcx+8]
    //   180210EAC: 41 89 44 24 1C        mov [r12+1Ch],eax     ; slot+2Ch  (was slot+24h)
    // The whole 827-byte function is hooked at its entry instead of the copy (the copy's first
    // instruction is only 2 bytes, too short for a jump, and x64 has no inline asm trampolines).
    static constexpr auto setAppearancePattern =
        "55 41 57 41 56 41 55 41 54 56 57 53 48 81 EC A8 00 00 00 48 8D AC 24 80 00 00 00 48 C7 45 20 FE FF FF FF 44 89 CE 44 89 C7 89 D3 49 89 CE E8 ? ? ? ? 48 85 C0 0F 84 ? ? ? ?";

    using SetAppearanceFn = void(*)(void* base, int a2, uint64_t a3, int a4, uint8_t a5,
        uint32_t* colors, uint64_t a7, void* a8, uint8_t a9, uint64_t a10);

    static DisableFlashyDyes* g_mod{ nullptr };
    static unique_ptr<FunctionHook> g_hook;

    DisableFlashyDyes::DisableFlashyDyes()
        : PatchMod{ "Disable Flashy Dyes", "Shows flashy dyes on worn equipment as their plain color." },
        m_enabled{ false }
    {
        g_mod = this;

        auto address = scan("Pleione.dll", setAppearancePattern);

        if (address) {
            log("[DisableFlashyDyes] Found address %p", (void*)*address);

            g_hook = make_unique<FunctionHook>(*address, (uintptr_t)&DisableFlashyDyes::hookedSetAppearance);

            if (!g_hook->isValid()) {
                log("[DisableFlashyDyes] Failed to hook %p", (void*)*address);
                g_hook.reset();
                m_hasFailingPatch = true;
            }
        }
        else {
            log("[DisableFlashyDyes] Failed to find address.");
            m_hasFailingPatch = true;
        }
    }

    DisableFlashyDyes::~DisableFlashyDyes() {
        if (g_mod == this) {
            g_mod = nullptr;
        }
    }

    // A colour whose top two bits are 01 (top byte 40h-7Fh) is flashy. Flashy colours get their top
    // byte replaced with 10h, keeping the RGB.
    // AstralWorld tested 40000000h <= colour <= 7F000000h, which missed top byte 7Fh with any RGB.
    void DisableFlashyDyes::hookedSetAppearance(void* base, int a2, uint64_t a3, int a4, uint8_t a5,
        uint32_t* colors, uint64_t a7, void* a8, uint8_t a9, uint64_t a10)
    {
        auto orig = (SetAppearanceFn)(g_hook != nullptr ? g_hook->getOriginal() : 0);

        if (orig == nullptr) {
            return;
        }

        if (g_mod != nullptr && g_mod->m_enabled && colors != nullptr) {
            for (int i = 0; i < 3; ++i) {
                auto color = colors[i];

                if ((color & 0x80000000u) == 0 && (color & 0x40000000u) != 0) {
                    colors[i] = (color & 0x00FFFFFFu) | 0x10000000u;
                }
            }
        }

        orig(base, a2, a3, a4, a5, colors, a7, a8, a9, a10);
    }

    void DisableFlashyDyes::onPatchUI() {
        if (g_hook == nullptr) {
            return;
        }

        if (ImGui::Checkbox("Disable Flashy Dyes", &m_enabled)) {
            apply();
        }

        if (ImGui::IsItemHovered()) {
            ImGui::SetTooltip("Shows flashy dyes on worn equipment as their plain color.\nChanges show on equipment loaded after turning this on.");
        }
    }

    void DisableFlashyDyes::onConfigLoad(const Config& cfg) {
        m_enabled = cfg.get<bool>("DisableFlashyDyes.Enabled").value_or(false);

        if (m_enabled) {
            apply();
        }
    }

    void DisableFlashyDyes::onConfigSave(Config& cfg) {
        cfg.set<bool>("DisableFlashyDyes.Enabled", m_enabled);
    }

    void DisableFlashyDyes::apply() {
        if (g_hook == nullptr) {
            return;
        }

        // The hook stays installed; m_enabled decides whether hookedSetAppearance rewrites colours.
        log("[DisableFlashyDyes] Toggling %s", m_enabled ? "on" : "off");
    }
}

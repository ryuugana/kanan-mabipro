#include <Scan.hpp>
#include <FunctionHook.hpp>

#include <memory>

#include "Log.hpp"
#include <imgui.h>
#include "DisableFlashy.h"

using namespace std;

namespace kanan {
    // 700.2 x64: core::IItem::GetColor(unsigned long) in Standard.dll, export
    // ?GetColor@IItem@core@@QEBAKK@Z (RVA 0x1F9BA2). The whole function is 7 bytes and the pattern is
    // unique in Standard.dll:
    //   89 D0            mov eax,edx
    //   8B 44 81 18      mov eax,dword ptr [rcx+rax*4+18h]   ; colour array moved 10h -> 18h
    //   C3               ret
    // (The no-arg IItem::GetColor() right before it, 0x1801F9B9C, also returns this+18h.)
    // Note: 8B 44 81 10 still occurs twice in Standard.dll but in unrelated classes
    // (SItemEgoInfo::GetExpInt, ICombat::GetSplashRadius) - do not use that as the anchor.
    static constexpr auto getColorPattern = "89 D0 8B 44 81 18 C3";

    static DisableFlashy* g_mod{ nullptr };
    static unique_ptr<FunctionHook> g_getColorHook;

    DisableFlashy::DisableFlashy()
        : PatchMod{ "Disable Inventory Flashy", "" },
        m_choice{ false }
    {
        g_mod = this;

        // Disable Flashy for items in inventory and on ground
        auto address = scan("Standard.dll", getColorPattern);

        if (address) {
            log("Got Disable Flashy %p", (void*)*address);

            g_getColorHook = make_unique<FunctionHook>(*address, (uintptr_t)&DisableFlashy::hookedGetColor);

            if (!g_getColorHook->isValid()) {
                log("Failed to hook Disable Flashy at %p", (void*)*address);
                g_getColorHook.reset();
                m_hasFailingPatch = true;
            }
        }
        else {
            log("Failed to find Disable Flashy address.");
            m_hasFailingPatch = true;
        }
    }

    DisableFlashy::~DisableFlashy() {
        if (g_mod == this) {
            g_mod = nullptr;
        }
    }

    // x64 __fastcall: this = rcx (IItem*), index = edx; returns the colour dword in eax.
    uint32_t DisableFlashy::hookedGetColor(void* self, uint32_t index) {
        auto orig = (uint32_t(*)(void*, uint32_t))(g_getColorHook != nullptr ? g_getColorHook->getOriginal() : 0);
        uint32_t hexColorCode = orig != nullptr ? orig(self, index) : 0;

        if (g_mod != nullptr && g_mod->m_choice) {
            // Flashy: top byte 40h-7Fh (top two bits 01). Clear the top byte and use 10h instead,
            // keeping the RGB (same as the old asm hook).
            if ((hexColorCode >> 30) == 1) {
                hexColorCode = (hexColorCode & 0x0FFFFFFFu) | 0x10000000u;
            }
        }

        return hexColorCode;
    }

    //-----------------------------------------------------------------------------
    // UI Functions

    void DisableFlashy::onPatchUI() {
        if (g_getColorHook == nullptr) {
            return;
        }

        if (ImGui::Checkbox("Disable Inventory Flashy", &m_choice)) {
            apply();
        }
        if (ImGui::IsItemHovered()) {
            ImGui::SetTooltip("Disables flashy effect for items in inventory\nWith Show True Durability's item colors on, the color codes it shows are the plain colors");
        }
    }

    void DisableFlashy::onConfigLoad(const Config& cfg) {
        m_choice = cfg.get<bool>("DisableFlashy.Choice").value_or(false);

        if (m_choice != 0) {
            apply();
        }
    }

    void DisableFlashy::onConfigSave(Config& cfg) {
        cfg.set<bool>("DisableFlashy.Choice", m_choice);
    }

    void DisableFlashy::apply() {
        if (g_getColorHook == nullptr) {
            return;
        }

        // The hook stays installed; m_choice decides whether hookedGetColor rewrites the colour.
        log("Disable Flashy %s", m_choice ? "on" : "off");
    }
}

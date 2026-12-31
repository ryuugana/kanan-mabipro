#include <cstring>
#include <memory>

#include <Windows.h>
#include <imgui.h>

#include <FunctionHook.hpp>

#include "Log.hpp"
#include "ShowTrueHP.hpp"

namespace kanan {
    // 700.2 x64 (Standard.dll):
    //   core::IParameter::GetInterfaceLifeDamaged
    //     ?GetInterfaceLifeDamaged@IParameter@core@@UEAAMXZ       VA 0x18019C03C
    //       18019C049  call 0x18003e49e      ; IParameterBase2::GetLifeDamaged -> xmm6
    //       18019C054  call 0x18003e5f0      ; IParameterBase2::GetLifeMax
    //       18019C059  F3 0F 5D C6  minss xmm0, xmm6
    //   core::IParameterBase2::GetLifeDamaged
    //     ?GetLifeDamaged@IParameterBase2@core@@QEAAMXZ           VA 0x18003E49E
    //   core::IParameterBase2::GetLifeMax
    //     ?GetLifeMax@IParameterBase2@core@@QEAAMXZ               VA 0x18003E5F0
    // 606.1 patched the GetLifeMax call inside GetInterfaceLifeDamaged to point at a stub that
    // loaded GetLifeDamaged's field ([esi+0x140]). 700.2 has no such tail load (GetLifeDamaged
    // returns its value in xmm0 and caches it at +0x1F8, flag +0x1FC), so instead the whole
    // GetInterfaceLifeDamaged is hooked: while enabled it returns GetLifeDamaged's value, which is
    // what min(GetLifeDamaged, GetLifeDamaged) amounts to.
    namespace {
        constexpr auto getInterfaceLifeDamagedName = "?GetInterfaceLifeDamaged@IParameter@core@@UEAAMXZ";
        constexpr auto getLifeDamagedName = "?GetLifeDamaged@IParameterBase2@core@@QEAAMXZ";
        constexpr auto getLifeMaxName = "?GetLifeMax@IParameterBase2@core@@QEAAMXZ";

        // Shape of GetInterfaceLifeDamaged + the GetLifeDamaged call the hook must find inside it
        // (the export is the entry; these are the offsets the code checks below):
        //   +0x0D  E8 <rel32>  call GetLifeDamaged
        //   +0x18  E8 <rel32>  call GetLifeMax
        //   +0x1D  F3 0F 5D C6 minss xmm0, xmm6
        constexpr uintptr_t callLifeDamagedOffset = 0x0D;
        constexpr uintptr_t callLifeMaxOffset = 0x18;
        constexpr uintptr_t minOffset = 0x1D;
    }

    using FloatGetterFn = float(__fastcall*)(void* self);

    static ShowTrueHP* g_showTrueHP{ nullptr };
    static FloatGetterFn g_getLifeDamaged{ nullptr };

    static uintptr_t callTarget(uintptr_t call) {
        return call + 5 + *(int32_t*)(call + 1);
    }

    float __fastcall ShowTrueHP::hookGetInterfaceLifeDamaged(void* self) {
        auto mod = g_showTrueHP;

        if (mod == nullptr || mod->m_hook == nullptr) {
            return 0.0f;
        }

        if (mod->m_enabled && g_getLifeDamaged != nullptr) {
            return g_getLifeDamaged(self);
        }

        return ((FloatGetterFn)mod->m_hook->getOriginal())(self);
    }

    ShowTrueHP::ShowTrueHP()
        : PatchMod{ "Show True HP", "Shows your real maximum HP instead of the capped value." },
        m_enabled{ false },
        m_isAvailable{ false },
        m_hook{}
    {
        log("[ShowTrueHP] Entering constructor...");

        auto standard = GetModuleHandleA("Standard.dll");
        auto getInterfaceLifeDamaged = standard ? (uintptr_t)GetProcAddress(standard, getInterfaceLifeDamagedName) : 0;
        g_getLifeDamaged = standard ? (FloatGetterFn)GetProcAddress(standard, getLifeDamagedName) : nullptr;
        auto getLifeMax = standard ? (uintptr_t)GetProcAddress(standard, getLifeMaxName) : 0;

        if (getInterfaceLifeDamaged == 0 || g_getLifeDamaged == nullptr || getLifeMax == 0) {
            log("[ShowTrueHP] Failed to find the HP functions.");
            log("[ShowTrueHP] Leaving constructor.");
            return;
        }

        // GetInterfaceLifeDamaged: call GetLifeDamaged ... mov rcx, self / call GetLifeMax /
        // minss xmm0, xmm6.
        auto callLifeDamaged = getInterfaceLifeDamaged + callLifeDamagedOffset;
        auto callLifeMax = getInterfaceLifeDamaged + callLifeMaxOffset;
        auto minss = getInterfaceLifeDamaged + minOffset;

        if (*(uint8_t*)callLifeDamaged != 0xE8 || callTarget(callLifeDamaged) != (uintptr_t)g_getLifeDamaged ||
            *(uint8_t*)callLifeMax != 0xE8 || callTarget(callLifeMax) != getLifeMax ||
            memcmp((const void*)minss, "\xF3\x0F\x5D\xC6", 4) != 0) {
            log("[ShowTrueHP] Unexpected code in the HP functions, not patching.");
            log("[ShowTrueHP] Leaving constructor.");
            return;
        }

        g_showTrueHP = this;
        m_hook = std::make_unique<FunctionHook>(getInterfaceLifeDamaged, (uintptr_t)&ShowTrueHP::hookGetInterfaceLifeDamaged);

        if (!m_hook->isValid()) {
            log("[ShowTrueHP] Failed to hook GetInterfaceLifeDamaged at %p", (void*)getInterfaceLifeDamaged);
            m_hook.reset();
            g_showTrueHP = nullptr;
            log("[ShowTrueHP] Leaving constructor.");
            return;
        }

        m_isAvailable = true;

        log("[ShowTrueHP] Hooked the HP call at %p (GetLifeDamaged %p)", (void*)getInterfaceLifeDamaged, (void*)g_getLifeDamaged);
        log("[ShowTrueHP] Leaving constructor.");
    }

    ShowTrueHP::~ShowTrueHP() {
        if (g_showTrueHP == this) {
            g_showTrueHP = nullptr;
        }
    }

    void ShowTrueHP::apply() {
        if (!m_isAvailable) {
            return;
        }

        log("[ShowTrueHP] Toggling %s", m_enabled ? "on" : "off");
    }

    void ShowTrueHP::onPatchUI() {
        if (!m_isAvailable) {
            return;
        }

        if (ImGui::Checkbox("Show True HP", &m_enabled)) {
            apply();
        }

        if (ImGui::IsItemHovered()) {
            ImGui::SetTooltip("Shows your real maximum HP instead of the capped value.");
        }
    }

    void ShowTrueHP::onConfigLoad(const Config& cfg) {
        m_enabled = cfg.get<bool>("ShowTrueHP.Enabled").value_or(false);

        if (m_enabled) {
            apply();
        }
    }

    void ShowTrueHP::onConfigSave(Config& cfg) {
        cfg.set<bool>("ShowTrueHP.Enabled", m_enabled);
    }
}

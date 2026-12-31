#include <imgui.h>

#include <Scan.hpp>

#include "Log.hpp"
#include "FreezeTimeOfDay.hpp"

using namespace std;

namespace kanan {
    static FreezeTimeOfDay* g_freezeTimeOfDay{ nullptr };

    // 700.2 x64: the setter is pleione::CAtmosphere::SetSkyTime(float) in Renderer2.dll (the
    // MabiPro client keeps the game code in the DLLs; client.exe is only a launcher).
    //   1800b52f4  48 8b 01              mov rax, [rcx]        ; this->something (env data)
    //   1800b52f7  f3 0f 11 48 18        movss [rax+0x18], xmm1 ; 0xC in the old x86 build
    //   1800b52fc  c3                    ret
    // Also exported by Renderer2.dll as ?SetSkyTime@CAtmosphere@pleione@@QEAAXM@Z.
    static constexpr auto setSkyTimePattern = "48 8B 01 F3 0F 11 48 18 C3";

    FreezeTimeOfDay::FreezeTimeOfDay()
        : m_isEnabled{ false },
        m_timeOfDay{ 0.0f },
        m_setTimeOfDayHook{}
    {
        log("[FreezeTimeOfDay] Entering constructor...");

        g_freezeTimeOfDay = this;

        auto address = scan("Renderer2.dll", setSkyTimePattern);

        if (address) {
            log("[FreezeTimeOfDay] Found address for SetSkyTime %p", (void*)*address);

            m_setTimeOfDayHook = make_unique<FunctionHook>(*address, (uintptr_t)&FreezeTimeOfDay::hookedSetTimeOfDay);

            if (m_setTimeOfDayHook->isValid()) {
                log("[FreezeTimeOfDay] Hooked SetSkyTime");
            }
            else {
                log("[FreezeTimeOfDay] Failed to hook SetSkyTime");
            }
        }
        else {
            log("[FreezeTimeOfDay] Failed to find address for SetSkyTime");
        }

        log("[FreezeTimeOfDay] Leaving constructor");
    }

    FreezeTimeOfDay::~FreezeTimeOfDay() {
        if (m_setTimeOfDayHook != nullptr) {
            m_setTimeOfDayHook->remove();
        }

        g_freezeTimeOfDay = nullptr;
    }

    void FreezeTimeOfDay::onUI() {
        if (m_setTimeOfDayHook == nullptr || !m_setTimeOfDayHook->isValid()) {
            return;
        }

        if (ImGui::CollapsingHeader("Freeze Time Of Day")) {
            ImGui::TextWrapped("Freezes the time of day at whatever value you want.");
            ImGui::Spacing();
            ImGui::Checkbox("Is Enabled", &m_isEnabled);
            ImGui::SliderFloat("Time Of Day", &m_timeOfDay, 0.0f, 24.0f, "%.1f");
        }
    }

    void FreezeTimeOfDay::onConfigLoad(const Config& cfg) {
        m_isEnabled = cfg.get<bool>("FreezeTimeOfDay.Enabled").value_or(false);
        m_timeOfDay = cfg.get<float>("FreezeTimeOfDay.Time").value_or(0.0f);
    }

    void FreezeTimeOfDay::onConfigSave(Config& cfg) {
        cfg.set<bool>("FreezeTimeOfDay.Enabled", m_isEnabled);
        cfg.set<float>("FreezeTimeOfDay.Time", m_timeOfDay);
    }

    // x64 hook: object (this = CAtmosphere*) in RCX, timeOfDay (float) in XMM1.
    int FreezeTimeOfDay::hookedSetTimeOfDay(uintptr_t object, float timeOfDay) {
        auto orig = (decltype(hookedSetTimeOfDay)*)g_freezeTimeOfDay->m_setTimeOfDayHook->getOriginal();

        if (g_freezeTimeOfDay->m_isEnabled) {
            return orig(object, g_freezeTimeOfDay->m_timeOfDay / 24.0f);
        }

        return orig(object, timeOfDay);
    }
}

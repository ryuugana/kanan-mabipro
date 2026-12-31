#include <algorithm>
#include <cstring>
#include <memory>

#include <Windows.h>
#include <imgui.h>

#include <FunctionHook.hpp>

#include "Log.hpp"
#include "ModifyRenderDistance.hpp"

using namespace std;

namespace kanan {
    // 700.2 x64 (Renderer2.dll): pleione::camera::SetProjectionDesc, export
    //   ?SetProjectionDesc@camera@pleione@@QEAAXMMM@Z
    //   VA 0x18000CB5E, 125 bytes:
    //   18000CB5E  56                 push rsi
    //   18000CB5F  48 83 EC 20        sub rsp, 0x20
    //   18000CB63  48 89 CE           mov rsi, rcx
    //   18000CB66  F3 0F 11 49 38     movss dword ptr [rcx+0x38], xmm1   ; near
    //   18000CB6B  F3 0F 11 51 3C     movss dword ptr [rcx+0x3C], xmm2   ; far
    //   18000CB70  0F 28 C2           movaps xmm0, xmm2
    //   18000CB73  F3 0F 5C C1        subss xmm0, xmm1
    //   18000CB77  F3 0F 5E D0        divss xmm2, xmm0
    //   18000CB7B  F3 0F 11 51 58     movss dword ptr [rcx+0x58], xmm2
    //   18000CB9F  F3 0F 11 59 40     movss dword ptr [rcx+0x40], xmm3   ; fov
    //   ... (also stores the derived +0x4C/+0x50/+0x54 depth values)
    // 606.1 stored the far distance at camera +0x3C too (fld dword ptr [ebp+0Ch] / fstp dword
    // ptr [esi+3Ch] at +0x0D), so the camera layout of this field is unchanged.
    // The old x86 mod overwrote the far store with a 6-byte jump; on x64 the function keeps the
    // far distance in no register we can patch in place (xmm2 is reused for the derived values),
    // so it is hooked instead: our far distance is passed as the far argument, which also makes
    // the depth values derived from it (+0x40/+0x4C/+0x50/+0x54/+0x58) consistent with it.
    namespace {
        constexpr auto setProjectionDescName = "?SetProjectionDesc@camera@pleione@@QEAAXMMM@Z";
        // The first 20 bytes of the function (the two stores and the start of the far/near
        // ratio). Verified: 1 hit in the 700.2 Renderer2.dll at 0x18000CB5E.
        constexpr auto setProjectionDescPattern =
            "56 48 83 EC 20 48 89 CE F3 0F 11 49 38 F3 0F 11 51 3C 0F 28 C2 F3 0F 5C C1";
        constexpr int defaultDistance = 15000;
        constexpr int minDistance = 5000;
        constexpr int maxDistance = 100000;
    }

    using SetProjectionDescFn = void(__fastcall*)(void* self, float nearZ, float farZ, float fov);

    static ModifyRenderDistance* g_mod{ nullptr };
    static float g_renderDistance{ (float)defaultDistance };

    void __fastcall ModifyRenderDistance::hookSetProjectionDesc(void* self, float nearZ, float farZ, float fov) {
        auto mod = g_mod;

        if (mod == nullptr || mod->m_hook == nullptr) {
            return;
        }

        auto original = (SetProjectionDescFn)mod->m_hook->getOriginal();

        if (original == nullptr) {
            return;
        }

        original(self, nearZ, mod->m_isEnabled ? g_renderDistance : farZ, fov);
    }

    ModifyRenderDistance::ModifyRenderDistance()
        : m_isEnabled{ false },
        m_distance{ defaultDistance },
        m_isReady{ false },
        m_hook{}
    {
        log("[ModifyRenderDistance] Entering constructor...");

        auto renderer = GetModuleHandleA("Renderer2.dll");
        auto setProjectionDesc = renderer != nullptr ? (uintptr_t)GetProcAddress(renderer, setProjectionDescName) : 0;

        if (setProjectionDesc == 0) {
            log("[ModifyRenderDistance] Failed to find pleione::camera::SetProjectionDesc");
            log("[ModifyRenderDistance] Leaving constructor");
            return;
        }

        // Check the bytes at the export are the ones the hook expects.
        const uint8_t expected[] = { 0x56, 0x48, 0x83, 0xEC, 0x20, 0x48, 0x89, 0xCE, 0xF3, 0x0F, 0x11, 0x49, 0x38,
                                     0xF3, 0x0F, 0x11, 0x51, 0x3C, 0x0F, 0x28, 0xC2, 0xF3, 0x0F, 0x5C, 0xC1 };

        if (memcmp((const void*)setProjectionDesc, expected, sizeof(expected)) != 0) {
            log("[ModifyRenderDistance] The camera code at %p isn't the one expected", (void*)setProjectionDesc);
            log("[ModifyRenderDistance] Leaving constructor");
            return;
        }

        g_mod = this;
        m_hook = make_unique<FunctionHook>(setProjectionDesc, (uintptr_t)&ModifyRenderDistance::hookSetProjectionDesc);

        if (!m_hook->isValid()) {
            log("[ModifyRenderDistance] Failed to hook the camera's far distance at %p", (void*)setProjectionDesc);
            m_hook.reset();
            g_mod = nullptr;
            log("[ModifyRenderDistance] Leaving constructor");
            return;
        }

        m_isReady = true;

        log("[ModifyRenderDistance] Found the camera's far distance at %p (camera +0x3C)", (void*)setProjectionDesc);
        log("[ModifyRenderDistance] Leaving constructor");
    }

    ModifyRenderDistance::~ModifyRenderDistance() {
        if (g_mod == this) {
            g_mod = nullptr;
        }
    }

    void ModifyRenderDistance::apply() {
        if (!m_isReady) {
            return;
        }

        m_distance = clamp(m_distance, minDistance, maxDistance);
        g_renderDistance = (float)m_distance;

        if (m_isEnabled) {
            // The hook is always in place and reads m_isEnabled, so the next projection update
            // (every frame) uses our distance.
            log("[ModifyRenderDistance] Render distance set to %d", m_distance);
        }
        else {
            log("[ModifyRenderDistance] Render distance set back to the game's");
        }
    }

    void ModifyRenderDistance::onUI() {
        if (!m_isReady) {
            return;
        }

        if (ImGui::TreeNode("Render Distance")) {
            ImGui::TextWrapped("Sets how far away the game draws the world.");
            ImGui::Spacing();

            auto changed = ImGui::Checkbox("Enabled##ModifyRenderDistance", &m_isEnabled);

            changed |= ImGui::SliderInt("Distance##ModifyRenderDistance", &m_distance, minDistance, maxDistance);

            if (changed) {
                apply();
            }

            ImGui::TextDisabled("After turning it off, the game's distance may only come back after a restart.");
            ImGui::TreePop();
        }
    }

    void ModifyRenderDistance::onConfigLoad(const Config& cfg) {
        m_isEnabled = cfg.get<bool>("ModifyRenderDistance.Enabled").value_or(false);
        m_distance = clamp(cfg.get<int>("ModifyRenderDistance.Distance").value_or(defaultDistance), minDistance, maxDistance);

        if (m_isEnabled) {
            apply();
        }
    }

    void ModifyRenderDistance::onConfigSave(Config& cfg) {
        cfg.set<bool>("ModifyRenderDistance.Enabled", m_isEnabled);
        cfg.set<int>("ModifyRenderDistance.Distance", m_distance);
    }
}

#include <imgui.h>

#include "Kanan.hpp"
#include <cmath>

#include "FieldOfView.hpp"
#include "GroundDrawing.hpp"
#include "Log.hpp"

namespace kanan {
    // 700.2 x64: MSVC member ABI has this in RCX and the float in XMM1 (which is what
    // camera::SetFieldOfView reads: cvtss2sd xmm0, xmm1). __fastcall keeps the float as the
    // second declared parameter, so it lands in XMM1.
    using SetFieldOfViewFn = void(__fastcall*)(void* camera, float fov);

    static SetFieldOfViewFn g_setFieldOfView{ nullptr };

    // The fov field in pleione::camera (+0x40 in 700.2: near/far/fov are +0x38/+0x3C/+0x40, same
    // offsets as 605.0). Read from the game's own camera::GetFieldOfView (700.2: `F3 0F 10 41 40`
    // = movss xmm0,[rcx+0x40]; ret) when it can be, so a moved camera layout is followed; 0x40 is
    // the fallback.
    constexpr uintptr_t defaultFovOffset = 0x40;
    static uintptr_t g_fovOffset{ defaultFovOffset };
    static bool g_isSettled{ false };
    static bool g_waitLogged{ false };

    // Renderer2.dll is loaded by the game around when Kanan starts, so the export may not be there at
    // construction: onFrame looks again until it is.
    static void resolve() {
        if (g_isSettled) {
            return;
        }

        auto renderer = GetModuleHandleA("Renderer2.dll");

        if (renderer == nullptr) {
            if (!g_waitLogged) {
                g_waitLogged = true;
                log("[FieldOfView] Renderer2.dll isn't loaded yet; waiting for it to set up");
            }

            return;
        }

        g_isSettled = true;
        // 700.2 x64 mangling: QAE -> QEAA / QBE -> QEBA. Verified in Renderer2.dll's export table
        // (0x18000B262 and 0x18000AF36).
        g_setFieldOfView = (SetFieldOfViewFn)GetProcAddress(renderer, "?SetFieldOfView@camera@pleione@@QEAAXM@Z");

        auto getFieldOfView = (const uint8_t*)GetProcAddress(renderer, "?GetFieldOfView@camera@pleione@@QEBAMXZ");

        // 700.2 x64: F3 0F 10 41 xx = movss xmm0, dword ptr [rcx+xx]; ret.
        // (x86 was D9 41 xx = fld dword ptr [ecx+xx].)
        if (getFieldOfView != nullptr) {
            if (getFieldOfView[0] == 0xF3 && getFieldOfView[1] == 0x0F && getFieldOfView[2] == 0x10 &&
                getFieldOfView[3] == 0x41) {
                g_fovOffset = getFieldOfView[4];
            }
            else if (getFieldOfView[0] == 0xD9 && getFieldOfView[1] == 0x41) {
                g_fovOffset = getFieldOfView[2];
            }
        }

        if (g_setFieldOfView == nullptr) {
            log("[FieldOfView] Failed to find pleione::camera::SetFieldOfView");
        }
        else {
            log("[FieldOfView] Ready (fov at +0x%X)", (uint32_t)g_fovOffset);
        }
    }

    FieldOfView::FieldOfView()
        : m_fov{ 45.0f },
        m_isEnabled{ false }
    {
        resolve();
    }

    void FieldOfView::onFrame() {
        if (!g_isSettled) {
            resolve();
        }

        if (!m_isEnabled || g_setFieldOfView == nullptr) {
            return;
        }

        // The camera the main 3D view draws with, through the game's own scene (Reusing the lookup
        // the ground drawing already does). The old chain (CRenderer::camera -> CCameraState) is
        // from an older client and in 605.0 its fov pointer landed in unrelated memory, which is
        // what crashed the login screen when this was on.
        auto camera = ground::mainCamera();

        if (camera == nullptr) {
            return;
        }

        if (fabs(*(float*)((char*)camera + g_fovOffset) - m_fov) > 0.001f) {
            g_setFieldOfView(camera, m_fov);
        }
    }

    void FieldOfView::onUI() {
        if (ImGui::TreeNode("Field Of View")) {
            ImGui::Checkbox("Enable Field Of View", &m_isEnabled);
            ImGui::SliderFloat("FOV", &m_fov, 10.0f, 120.0f, "%.0f");
            if (ImGui::Button("Reset")) {
                m_fov = 45.0f;
            }
            ImGui::TreePop();
        }
    }

    void FieldOfView::onConfigLoad(const Config& cfg) {
        m_fov = cfg.get<float>("FieldOfView.FOV").value_or(45.0f);
        m_isEnabled = cfg.get<bool>("FieldOfView.Enabled").value_or(m_isEnabled);
    }

    void FieldOfView::onConfigSave(Config& cfg) {
        cfg.set<float>("FieldOfView.FOV", m_fov);
        cfg.set<bool>("FieldOfView.Enabled", m_isEnabled);
    }
}

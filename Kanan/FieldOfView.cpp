#include <imgui.h>

#include "Kanan.hpp"
#include <cmath>

#include "FieldOfView.hpp"
#include "GroundDrawing.hpp"
#include "Log.hpp"

namespace kanan {
    using SetFieldOfViewFn = void(__thiscall*)(void* camera, float fov);

    static SetFieldOfViewFn g_setFieldOfView{ nullptr };

    // 605.0: the fov field in pleione::camera (Renderer2 camera::GetFieldOfView returns it).
    constexpr uintptr_t fovOffset = 0x40;

    FieldOfView::FieldOfView()
        : m_fov{ 45.0f }
    {
        if (auto renderer = GetModuleHandleA("Renderer2.dll")) {
            g_setFieldOfView = (SetFieldOfViewFn)GetProcAddress(renderer, "?SetFieldOfView@camera@pleione@@QAEXM@Z");
        }
    }

    void FieldOfView::onFrame() {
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

        if (fabs(*(float*)((char*)camera + fovOffset) - m_fov) > 0.001f) {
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

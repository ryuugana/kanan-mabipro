#include <algorithm>
#include <memory>

#include <imgui.h>

#include <FunctionHook.hpp>
#include <Scan.hpp>

#include "Log.hpp"
#include "ModifyZoomLimit.hpp"

namespace kanan {
    namespace {
        // 700.2 x64 (Renderer2.dll): the quarter-view camera constructor
        // ??0CQuaterViewCamera@pleione@@QEAA@XZ = 0x1800dd8e4 (152 bytes) ends with
        //   movss xmm1, [rip+..]       ; 200.0f  (min zoom distance)
        //   movss xmm2, [rip+..]       ; 3000.0f (max zoom distance)
        //   mov rcx, [rbp-8]
        //   call pleione::CCamera::SetZoomLimit (FUN_1800dc280, 42 bytes: (this, min, max))
        //   mov rax, [rbp-8]; add rsp, 38h; pop rsi; pop rbp; ret
        // The x86 mod redirected the FLD of the max-distance constant to its own float. x64 uses
        // a RIP-relative movss whose disp32 only reaches +-2 GB, so we instead hook
        // CCamera::SetZoomLimit (its only caller is this constructor) and replace the max argument.
        constexpr auto zoomLimitPattern = "F3 0F 10 15 ? ? ? ? 48 8B 4D F8 E8 ? ? ? ? 48 8B 45 F8 48 83 C4 38 5E 5D C3";
        constexpr uintptr_t callRelOffset = 13; // rel32 of the `E8` at pattern + 0xC; target = addr + 17 + rel

        static float g_zoomLimit{ 15000.0f };
        static bool g_isEnabled{ false };
        static std::unique_ptr<FunctionHook> g_setZoomLimitHook{};

        using SetZoomLimitFn = void(__fastcall*)(void* camera, float minZoom, float maxZoom);

        static void __fastcall hookedSetZoomLimit(void* camera, float minZoom, float maxZoom) {
            auto orig = (SetZoomLimitFn)g_setZoomLimitHook->getOriginal();

            if (orig == nullptr) {
                return;
            }

            if (g_isEnabled) {
                maxZoom = g_zoomLimit;
            }

            orig(camera, minZoom, maxZoom);
        }
    }

    static constexpr int MIN_LIMIT = 1;
    static constexpr int MAX_LIMIT = 50000;

    ModifyZoomLimit::ModifyZoomLimit()
        : m_isEnabled{ false },
        m_limit{ 15000 },
        m_isReady{ false }
    {
        auto address = scan("Renderer2.dll", zoomLimitPattern);

        if (!address) {
            log("[ModifyZoomLimit] Failed to find the camera zoom limit.");
            return;
        }

        // Make sure the match is inside the quarter-view camera constructor (exported).
        auto renderer = GetModuleHandleA("Renderer2.dll");
        auto ctor = (uintptr_t)GetProcAddress(renderer, "??0CQuaterViewCamera@pleione@@QEAA@XZ");

        if (ctor == 0 || *address < ctor || *address > ctor + 0x100) {
            log("[ModifyZoomLimit] Zoom limit code is not where it was expected (%p, ctor %p), not patching.", (void*)*address, (void*)ctor);
            return;
        }

        const auto setZoomLimit = *address + 17 + (uintptr_t)(intptr_t)(*(int32_t*)(*address + callRelOffset));

        log("[ModifyZoomLimit] Found zoom limit code at %p (SetZoomLimit %p)", (void*)*address, (void*)setZoomLimit);

        g_setZoomLimitHook = std::make_unique<FunctionHook>(setZoomLimit, (uintptr_t)&hookedSetZoomLimit);
        m_isReady = g_setZoomLimitHook->isValid();

        log("[ModifyZoomLimit] %s the zoom limit setter at %p", m_isReady ? "Hooked" : "Failed to hook", (void*)setZoomLimit);
    }

    void ModifyZoomLimit::apply() {
        if (!m_isReady) {
            return;
        }

        m_limit = std::clamp(m_limit, MIN_LIMIT, MAX_LIMIT);
        g_zoomLimit = (float)m_limit;
        g_isEnabled = m_isEnabled;

        log("[ModifyZoomLimit] Max zoom distance %s (limit %d)", m_isEnabled ? "set" : "restored", m_limit);
    }

    void ModifyZoomLimit::onUI() {
        if (!m_isReady) {
            return;
        }

        if (ImGui::TreeNode("Zoom Limit")) {
            bool changed = ImGui::Checkbox("Change Max Zoom Distance", &m_isEnabled);

            changed |= ImGui::InputInt("Max Zoom Distance", &m_limit, 500, 5000);

            ImGui::TextWrapped("How far the camera can zoom out (1 to 50000). The game's normal limit is 3000.");
            // The value is only read when the game creates a camera (CResourceMgr::NewCamera), not every frame.
            ImGui::TextWrapped("The game only reads this when it sets up the camera. If you don't see a difference, change channels or log in again.");

            if (ImGui::Button("Reset")) {
                m_limit = 15000;
                changed = true;
            }

            if (changed) {
                apply();
            }

            ImGui::TreePop();
        }
    }

    void ModifyZoomLimit::onConfigLoad(const Config& cfg) {
        m_isEnabled = cfg.get<bool>("ModifyZoomLimit.Enabled").value_or(false);
        m_limit = cfg.get<int>("ModifyZoomLimit.Limit").value_or(15000);

        if (m_isEnabled) {
            apply();
        }
    }

    void ModifyZoomLimit::onConfigSave(Config& cfg) {
        cfg.set<bool>("ModifyZoomLimit.Enabled", m_isEnabled);
        cfg.set<int>("ModifyZoomLimit.Limit", m_limit);
    }
}

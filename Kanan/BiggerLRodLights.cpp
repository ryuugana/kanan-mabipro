#include <cstdint>
#include <cstdio>
#include <memory>
#include <vector>

#include <imgui.h>

#include <FunctionHook.hpp>
#include <Scan.hpp>

#include "BiggerLRodLights.hpp"
#include "Log.hpp"

namespace kanan {
    // The light value the L-Rod's vertex modifier reads (+0x24 of the detection state on x64).
    // It becomes the per-vertex glow, so multiplying it makes the light brighter.
    static float g_lrodLightScale{ 1.0f };

    // Scale applied to the glow mesh's vertices. Read on every call, so the slider takes effect
    // immediately.
    static float g_lrodMeshScale{ 3.0f };

    // Vertices of the buffer the modifier was last given, and the positions they started with. The
    // game hands the modifier the same buffer every frame, so the scale is applied to these saved
    // positions rather than to whatever is in the buffer now (which would compound every frame).
    static void* g_lrodMeshArray{ nullptr };
    static int g_lrodMeshCount{ 0 };
    static std::vector<float> g_lrodMeshPositions;
    static float g_lrodMeshCentre[3]{ 0.0f, 0.0f, 0.0f };

    // 700.2 x64 targets (Pleione.dll):
    //   0x18030986e  float get_light_value(state*)      FUN_18030986e (49 bytes)
    //   0x18018e1d2  void lrod_vertex_modifier(self, idPair, vertices, count)  FUN_18018e1d2 (171 bytes)
    using LightValueFn = float(__fastcall*)(void* state);
    using MeshModifierFn = void(__fastcall*)(void* self, void* idPair, void* vertices, uint32_t count);

    static std::unique_ptr<FunctionHook> g_lightValueHook{};
    static std::unique_ptr<FunctionHook> g_meshHook{};
    static LightValueFn g_origLightValue{ nullptr };
    static MeshModifierFn g_origMeshModifier{ nullptr };
    static uintptr_t g_lrodLightValueAddr{ 0 };
    static uintptr_t g_lrodMeshAddr{ 0 };

    // Replaces the return path of the light value getter: multiplies the value the getter
    // returns (xmm0) by the brightness scale. The expired path returns 0.0f, which stays 0.
    static float __fastcall hookedLRodLightValue(void* state) {
        float value = g_origLightValue != nullptr ? g_origLightValue(state) : 0.0f;
        return value * g_lrodLightScale;
    }

    // Grows the light by scaling the positions of the vertices the L-Rod's vertex modifier is given,
    // around the middle of the mesh so the light expands where it is instead of drifting away from
    // the rod. Vertices are 0x18 bytes: x, y, z (positions at +0), colour/glow at +0x0C, then UVs.
    static void scaleLRodGlowMesh(void* object, void* vertices, int vertexCount) {
        const auto scale = g_lrodMeshScale;

        if (object == nullptr || vertices == nullptr || vertexCount <= 0 || vertexCount > 200000 || scale == 1.0f) {
            return;
        }

        auto v = static_cast<float*>(vertices);
        auto count = static_cast<size_t>(vertexCount);

        if (vertices != g_lrodMeshArray || vertexCount != g_lrodMeshCount) {
            g_lrodMeshPositions.resize(count * 3);

            for (size_t i = 0; i < count; ++i) {
                g_lrodMeshPositions[i * 3 + 0] = v[i * 6 + 0];
                g_lrodMeshPositions[i * 3 + 1] = v[i * 6 + 1];
                g_lrodMeshPositions[i * 3 + 2] = v[i * 6 + 2];
            }

            g_lrodMeshCentre[0] = 0.0f;
            g_lrodMeshCentre[1] = 0.0f;
            g_lrodMeshCentre[2] = 0.0f;

            for (size_t i = 0; i < count; ++i) {
                g_lrodMeshCentre[0] += g_lrodMeshPositions[i * 3 + 0];
                g_lrodMeshCentre[1] += g_lrodMeshPositions[i * 3 + 1];
                g_lrodMeshCentre[2] += g_lrodMeshPositions[i * 3 + 2];
            }

            g_lrodMeshCentre[0] /= (float)count;
            g_lrodMeshCentre[1] /= (float)count;
            g_lrodMeshCentre[2] /= (float)count;

            g_lrodMeshArray = vertices;
            g_lrodMeshCount = vertexCount;
        }

        for (size_t i = 0; i < count; ++i) {
            for (int c = 0; c < 3; ++c) {
                const auto original = g_lrodMeshPositions[i * 3 + c];
                v[i * 6 + c] = g_lrodMeshCentre[c] + (original - g_lrodMeshCentre[c]) * scale;
            }
        }
    }

    // Hook on the L-Rod's vertex modifier (Pleione 0x18018e1d2): scales the mesh positions, then
    // lets the game write the per-vertex glow colour as usual.
    static void __fastcall hookedLRodGlowMesh(void* self, void* idPair, void* vertices, uint32_t vertexCount) {
        if (vertexCount <= 200000) {
            scaleLRodGlowMesh(self, vertices, (int)vertexCount);
        }

        if (g_origMeshModifier != nullptr) {
            g_origMeshModifier(self, idPair, vertices, vertexCount);
        }
    }

    BiggerLRodLights::BiggerLRodLights()
        : PatchMod{ "Bigger L-Rod Lights", "Makes the light the L-Rod gives off when it detects an artifact much bigger." },
        m_enabled{ false },
        m_isAvailable{ false },
        m_size{ 3.0f },
        m_brightness{ 1.0f },
        m_brightnessPatch{},
        m_sizePatch{}
    {
        log("[BiggerLRodLights] Entering constructor...");

        // The light value getter, 700.2 x64 (Pleione.dll 0x18030986e):
        //   push rsi / sub rsp,20 / mov rsi,rcx / call [rip+..] (stdapi_GetGlobalTime)
        //   movss xmm1,[rsi+0x24] / mov ecx,0x7d0 / ... / add rcx,[rsi+0x28] / cmp rax,rcx /
        //   ja +3 / movaps xmm0,xmm1 / ret
        auto valueSite = scan("Pleione.dll", "56 48 83 EC 20 48 89 CE FF 15 ? ? ? ? F3 0F 10 4E 24");

        // The L-Rod's vertex modifier, 700.2 x64 (Pleione.dll 0x18018e1d2):
        //   push rsi / push rdi / push rbx / sub rsp,30 / movaps [rsp+20],xmm6 /
        //   test rdx,rdx / sete al / test r8,r8 / sete cl / or cl,al / test r9d,r9d / ...
        auto meshSite = scan("Pleione.dll",
            "56 57 53 48 83 EC 30 0F 29 74 24 20 48 85 D2 0F 94 C0 4D 85 C0 0F 94 C1 08 C1 45 85 C9");

        bool ok = true;

        if (!valueSite) {
            log("[BiggerLRodLights] Failed to find the L-Rod light value.");
            ok = false;
        }
        else {
            log("[BiggerLRodLights] Found the L-Rod light value at %p", (void*)*valueSite);
        }

        if (!meshSite) {
            log("[BiggerLRodLights] Failed to find the L-Rod glow mesh.");
            ok = false;
        }
        else {
            log("[BiggerLRodLights] Found the L-Rod glow mesh at %p", (void*)*meshSite);
        }

        m_isAvailable = ok;
        g_lrodLightValueAddr = valueSite ? *valueSite : 0;
        g_lrodMeshAddr = meshSite ? *meshSite : 0;

        log("[BiggerLRodLights] Leaving constructor.");
    }

    void BiggerLRodLights::apply() {
        if (!m_isAvailable) {
            return;
        }

        g_lrodLightScale = m_brightness;
        g_lrodMeshScale = m_size;

        log("[BiggerLRodLights] Toggling %s", m_enabled ? "on" : "off");

        if (m_enabled) {
            if (!g_lightValueHook && g_lrodLightValueAddr != 0) {
                auto hook = std::make_unique<FunctionHook>(g_lrodLightValueAddr, (uintptr_t)&hookedLRodLightValue);
                if (hook->isValid()) {
                    g_origLightValue = (LightValueFn)hook->getOriginal();
                    g_lightValueHook = std::move(hook);
                }
                else {
                    log("[BiggerLRodLights] Failed to hook the L-Rod light value.");
                }
            }

            if (!g_meshHook && g_lrodMeshAddr != 0) {
                auto hook = std::make_unique<FunctionHook>(g_lrodMeshAddr, (uintptr_t)&hookedLRodGlowMesh);
                if (hook->isValid()) {
                    g_origMeshModifier = (MeshModifierFn)hook->getOriginal();
                    g_meshHook = std::move(hook);
                }
                else {
                    log("[BiggerLRodLights] Failed to hook the L-Rod glow mesh.");
                }
            }
        }
        else {
            g_meshHook.reset();
            g_lightValueHook.reset();
            g_origLightValue = nullptr;
            g_origMeshModifier = nullptr;

            // Let the next enable capture the mesh fresh.
            g_lrodMeshArray = nullptr;
            g_lrodMeshCount = 0;
        }
    }

    void BiggerLRodLights::onPatchUI() {
        if (!m_isAvailable) {
            return;
        }

        if (ImGui::Checkbox("Bigger L-Rod Lights", &m_enabled)) {
            apply();
        }

        if (ImGui::IsItemHovered()) {
            ImGui::SetTooltip("Makes the light the L-Rod gives off when it detects an artifact much bigger.");
        }

        if (m_enabled) {
            // Both are read every time the rod renders, so there is nothing to re-patch on a change.
            if (ImGui::SliderFloat("Light size", &m_size, 1.0f, 10.0f, "%.1fx")) {
                g_lrodMeshScale = m_size;
            }

            if (ImGui::IsItemHovered()) {
                ImGui::SetTooltip("How far the light spreads from the rod. 1x is the normal light.");
            }

            if (ImGui::SliderFloat("Light brightness", &m_brightness, 1.0f, 10.0f, "%.1fx")) {
                g_lrodLightScale = m_brightness;
            }

            if (ImGui::IsItemHovered()) {
                ImGui::SetTooltip("How bright the light is. 1x is the normal brightness.");
            }
        }
    }

    void BiggerLRodLights::onConfigLoad(const Config& cfg) {
        m_size = cfg.get<float>("BiggerLRodLights.Size").value_or(3.0f);

        // Older builds only had the brightness value, under "Scale".
        m_brightness = cfg.get<float>("BiggerLRodLights.Brightness")
            .value_or(cfg.get<float>("BiggerLRodLights.Scale").value_or(1.0f));

        m_enabled = cfg.get<bool>("BiggerLRodLights.Enabled").value_or(false);

        if (m_enabled) {
            apply();
        }
    }

    void BiggerLRodLights::onConfigSave(Config& cfg) {
        cfg.set<float>("BiggerLRodLights.Size", m_size);
        cfg.set<float>("BiggerLRodLights.Brightness", m_brightness);
        cfg.set<bool>("BiggerLRodLights.Enabled", m_enabled);
    }
}

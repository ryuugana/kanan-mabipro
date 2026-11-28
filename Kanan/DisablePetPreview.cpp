#include <cstdint>

#include <Windows.h>

#include <imgui.h>

#include <Scan.hpp>

#include "CharacterHook.hpp"
#include "DisablePetPreview.hpp"
#include "Kanan.hpp"
#include "Log.hpp"

using namespace std;

namespace kanan {
    static DisablePetPreview* g_mod{ nullptr };

    // The portrait renderer's two add entries (Pleione), both __thiscall with the character to
    // draw and the render target's name. The pet tab calls them every frame: the large preview
    // first, then the small per-pet one.
    constexpr auto previewAdd = "6A 0C B8 ? ? ? ? E8 ? ? ? ? 8B F1 D9 45 10 51 51 D9 5C 24 04 8B CC";
    constexpr auto previewAddSmall = "6A 10 B8 ? ? ? ? E8 ? ? ? ? 8B F1 D9 EE 51 51 D9 5C 24 04 8B CC";

    // core::ICharacter::IsPet.
    using IsPet = bool(__thiscall*)(void* character);
    static IsPet g_isPet{ nullptr };
    // When a pet was last seen among the characters the client updates.
    static uint32_t g_lastPetSeen{ 0 };

    static bool isPetCharacter(void* character) {
        if (g_isPet == nullptr || character == nullptr) {
            return false;
        }

        __try {
            return g_isPet(character);
        }
        __except (EXCEPTION_EXECUTE_HANDLER) {
            return false;
        }
    }

    bool DisablePetPreview::isPetOut() {
        return g_lastPetSeen != 0 && (int32_t)(GetTickCount() - g_lastPetSeen) < 1000;
    }

    // With Force everything is left undrawn; otherwise only while a pet is out.
    bool DisablePetPreview::shouldSkip() {
        return g_mod != nullptr && g_mod->m_isEnabled && (g_mod->m_isForced || isPetOut());
    }

    void __fastcall DisablePetPreview::addPreview(void* self, uintptr_t edx, void* character, void* target, float value) {
        if (shouldSkip()) {
            g_mod->m_isSkipping = true;
            return;
        }

        g_mod->m_isSkipping = false;

        auto original = (decltype(addPreview)*)g_mod->m_hook->getOriginal();

        original(self, edx, character, target, value);
    }

    void __fastcall DisablePetPreview::addPreviewSmall(void* self, uintptr_t edx, void* character, void* target) {
        if (shouldSkip()) {
            return;
        }

        auto original = (decltype(addPreviewSmall)*)g_mod->m_smallHook->getOriginal();

        original(self, edx, character, target);
    }

    DisablePetPreview::DisablePetPreview()
        : m_isEnabled{ false },
        m_isForced{ false },
        m_hook{},
        m_smallHook{}
    {
        log("[DisablePetPreview] Entering constructor...");

        g_mod = this;

        if (auto standard = GetModuleHandleA("Standard.dll")) {
            g_isPet = (IsPet)GetProcAddress(standard, "?IsPet@ICharacter@core@@QBE_NXZ");
        }

        if (g_isPet == nullptr) {
            log("[DisablePetPreview] Failed to find ICharacter::IsPet");
        }

        // Pets are seen through the per-character update, which covers every character the client
        // draws, the summoned pet among them.
        if (!addCharacterUpdateCallback([](uintptr_t character) {
            if (isPetCharacter((void*)character)) {
                g_lastPetSeen = GetTickCount();
            }
        })) {
            log("[DisablePetPreview] Failed to watch the characters");
        }

        if (auto add = scan("Pleione.dll", previewAdd)) {
            m_hook = make_unique<FunctionHook>(*add, (uintptr_t)&DisablePetPreview::addPreview);

            log("[DisablePetPreview] %s the preview add %p", m_hook->isValid() ? "Hooked" : "Failed to hook", (void*)*add);
        }
        else {
            log("[DisablePetPreview] Failed to find the preview add");
        }

        if (auto add = scan("Pleione.dll", previewAddSmall)) {
            m_smallHook = make_unique<FunctionHook>(*add, (uintptr_t)&DisablePetPreview::addPreviewSmall);

            log("[DisablePetPreview] %s the small preview add %p", m_smallHook->isValid() ? "Hooked" : "Failed to hook", (void*)*add);
        }
        else {
            log("[DisablePetPreview] Failed to find the small preview add");
        }

        log("[DisablePetPreview] Leaving constructor...");
    }

    DisablePetPreview::~DisablePetPreview() {
        if (m_smallHook != nullptr) {
            m_smallHook->remove();
        }

        if (m_hook != nullptr) {
            m_hook->remove();
        }

        g_mod = nullptr;
    }

    void DisablePetPreview::onUI() {
        if (m_hook == nullptr || !m_hook->isValid()) {
            return;
        }

        if (ImGui::TreeNode("Disable Pet Preview")) {
            ImGui::TextWrapped("Stops the pet tab drawing its pet previews while a pet is out, so"
                " the pet isn't rendered twice.");
            ImGui::Spacing();
            ImGui::Checkbox("Enabled##DisablePetPreview", &m_isEnabled);
            ImGui::Checkbox("Force##DisablePetPreview", &m_isForced);
            ImGui::TextDisabled("Force leaves them undrawn even when no pet is out.");

            ImGui::TreePop();
        }
    }

    void DisablePetPreview::onConfigLoad(const Config& cfg) {
        m_isEnabled = cfg.get<bool>("DisablePetPreview.Enabled").value_or(false);
        m_isForced = cfg.get<bool>("DisablePetPreview.Force").value_or(false);
    }

    void DisablePetPreview::onConfigSave(Config& cfg) {
        cfg.set<bool>("DisablePetPreview.Enabled", m_isEnabled);
        cfg.set<bool>("DisablePetPreview.Force", m_isForced);
    }
}

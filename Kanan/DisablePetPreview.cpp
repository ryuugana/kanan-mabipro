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

    // 700.2 (x64): the portrait renderer's two add entries (Pleione.dll), both CCharacter methods
    // with the character to draw and the render target's name. The pet tab calls them every frame:
    // the large preview first, then the small per-pet one.
    //
    //   small add  FUN_1801c106a (0x1801C106A): pushes {character, name, 0.0f} into the vector at
    //              CCharacter+0x88 (old x86 +0x70).
    //   large add  FUN_1801c1174 (0x1801C1174): pushes {character, name, value} into the vector at
    //              CCharacter+0x90 (old x86 +0x74), value in xmm3.
    //
    // Both patterns are 1-of-1 in 700.2 Pleione.dll. The old x86 patterns
    // (6A ? B8 ? ? ? ? E8 ... 8B F1 D9 45 10 51 51 D9 5C 24 04 8B CC) no longer exist in x64.
    constexpr auto previewAdd =
        "55 41 56 56 57 53 48 83 EC 60 48 8D 6C 24 60 0F 29 75 F0 48 C7 45 E8 FE FF FF FF "
        "0F 28 F3 48 89 D6 48 8B B9 90 00 00 00 48 8D 5D E0 48 89 D9 4C 89 C2 FF 15 ? ? ? ?";
    constexpr auto previewAddSmall =
        "55 41 56 56 57 53 48 83 EC 50 48 8D 6C 24 50 48 C7 45 F8 FE FF FF FF "
        "48 89 D6 48 8B B9 88 00 00 00 48 8D 5D F0 48 89 D9 4C 89 C2 FF 15 ? ? ? ?";

    // core::ICharacter::IsPet. 700.2 mangles it as ?IsPet@ICharacter@core@@QEBA_NXZ (x64 mangling:
    // QBE -> QEBA); the old QBE spelling no longer resolves.
    using IsPet = bool(__fastcall*)(void* character);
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

    // x64 member ABI: rcx = this (CCharacter*), rdx = character, r8 = name (const esl::CStringT*),
    // xmm3 = value for the large add. No edx/this split, so the old dummy `edx` argument is gone.
    void __fastcall DisablePetPreview::addPreview(void* self, void* character, void* target, float value) {
        if (shouldSkip()) {
            g_mod->m_isSkipping = true;
            return;
        }

        g_mod->m_isSkipping = false;

        auto original = (decltype(addPreview)*)g_mod->m_hook->getOriginal();

        original(self, character, target, value);
    }

    void __fastcall DisablePetPreview::addPreviewSmall(void* self, void* character, void* target) {
        if (shouldSkip()) {
            return;
        }

        auto original = (decltype(addPreviewSmall)*)g_mod->m_smallHook->getOriginal();

        original(self, character, target);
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
            g_isPet = (IsPet)GetProcAddress(standard, "?IsPet@ICharacter@core@@QEBA_NXZ");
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

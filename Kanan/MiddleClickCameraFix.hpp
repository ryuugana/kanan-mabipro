#pragma once

#include <vector>

#include <Patch.hpp>

#include "PatchMod.hpp"

namespace kanan {
    // Fixes Pleione's middle-click and right-click camera/input interference symmetrically so
    // neither button stops, blocks, or interferes with the other when one is in use:
    // 1. Stops CGlobalConsole::OnMouseMButtonRepeat, OnMouseMButtonDblClk, OnMouseRButtonRepeat,
    //    and OnMouseRButtonDblClk from calling CWindowMgr::LoseFocus() (which closes open context
    //    menus and defocuses UI windows while holding or double-clicking either button).
    // 2. Fixes CGlobalConsole::OnMouseRButtonRepeat reading the MButton target instead of the
    //    RButton target (605.0: [state+0x584] -> [state+0x578]).
    // 3. Keeps UI hover active in CGlobalConsole::CheckPickingChange while either middle-click or
    //    right-click is held on the world (leaving left-click drag untouched).
    // 4. Keeps cursor updates active in CGlobalConsole::ControlCursor while either middle-click or
    //    right-click is held (leaving left-click drag untouched).
    // 5. Leaves Pleione's per-button camera rotation flags ([state+0] for MButton, [state+1] for
    //    RButton) completely independent so pressing or releasing either button never stops the
    //    other button's camera rotation or UI/NPC interactions.
    class MiddleClickCameraFix : public PatchMod {
    public:
        MiddleClickCameraFix();
        ~MiddleClickCameraFix();

        bool isAvailable() const override { return m_isAvailable; }
        int getQuickEnabledState() const override { return m_isAvailable ? (m_enabled ? 1 : 0) : -1; }

        void onPatchUI() override;

        void onConfigLoad(const Config& cfg) override;
        void onConfigSave(Config& cfg) override;

        bool isEnabled() const { return m_enabled; }

    private:
        void apply();

        bool m_enabled{ true };
        bool m_isAvailable{ false };
        std::vector<Patch> m_patches;
    };
}

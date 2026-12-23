#include "MiddleClickCameraFix.hpp"

#include <string>

#include <imgui.h>

#include <Scan.hpp>

#include "Log.hpp"
#include "MenuLocalization.hpp"

namespace kanan {
    MiddleClickCameraFix::MiddleClickCameraFix()
        : PatchMod{ "Middle-Click Rotate Right-Click Fix",
            "Prevents holding middle-click to rotate the camera from blocking right-click menus or UI clicks, while preserving normal right-click behavior." }
    {
        // 1. CGlobalConsole::OnMouseMButtonRepeat: NOP CWindowMgr::LoseFocus() so holding
        //    middle-click doesn't repeatedly close open context menus or defocus UI windows.
        if (auto addr = scan("Pleione.dll",
            "56 8B C8 FF 92 80 00 00 00 8B 0D ? ? ? ? E8 ? ? ? ? 5E C2 08 00"))
        {
            Patch p{};
            p.address = *addr + 9;
            p.bytes = { 0x90, 0x90, 0x90, 0x90, 0x90, 0x90, 0x90, 0x90, 0x90, 0x90, 0x90 };
            m_patches.push_back(std::move(p));
        }

        // 2. CGlobalConsole::OnMouseMButtonDblClk: NOP CWindowMgr::LoseFocus().
        if (auto addr = scan("Pleione.dll",
            "51 8B C8 FF 52 7C 8B 0D ? ? ? ? E8 ? ? ? ? 8D 8E A8 05 00 00"))
        {
            Patch p{};
            p.address = *addr + 6;
            p.bytes = { 0x90, 0x90, 0x90, 0x90, 0x90, 0x90, 0x90, 0x90, 0x90, 0x90, 0x90 };
            m_patches.push_back(std::move(p));
        }

        // 3. CGlobalConsole::OnMouseRButtonRepeat: fix Pleione bug reading MButton target (0x5ac)
        //    instead of RButton target (0x5a0), while keeping RButton's normal LoseFocus() intact
        //    so right-click dragging still unfocuses the chat input box as expected.
        if (auto addr = scan("Pleione.dll",
            "56 8B F1 8B 86 AC 05 00 00 48 74 34 FF B6 D4 05 00 00"))
        {
            Patch p{};
            p.address = *addr + 5;
            p.bytes = { 0xA0 };
            m_patches.push_back(std::move(p));
        }

        // 4. CGlobalConsole::CheckPickingChange: keep UI/world hover active while middle-click
        //    (0x5a8/0x5ac) is held so right-click can still target menus/NPCs/UI (RButton/LButton untouched).
        if (auto addr = scan("Pleione.dll",
            "80 BE A8 05 00 00 00 74 08 39 96 AC 05 00 00 75 11 80 BE 9C 05 00 00 00 74 0C 39 96 A0 05 00 00 74 04"))
        {
            Patch mHover{};
            mHover.address = *addr + 15;
            mHover.bytes = { 0x90, 0x90 };
            m_patches.push_back(std::move(mHover));
        }

        // 5. CGlobalConsole::ControlCursor: don't freeze cursor updates while middle-click
        //    (0x5a8) is held (RButton/LButton untouched).
        if (auto addr = scan("Pleione.dll",
            "38 9E A8 05 00 00 0F 85 ? ? ? ? 38 9E 9C 05 00 00 0F 85 ? ? ? ?"))
        {
            Patch mCursor{};
            mCursor.address = *addr + 6;
            mCursor.bytes = { 0x90, 0x90, 0x90, 0x90, 0x90, 0x90 };
            m_patches.push_back(std::move(mCursor));
        }

        m_isAvailable = !m_patches.empty();
        if (m_isAvailable) {
            log("[MiddleClickCameraFix] Ready (%zu patches).", m_patches.size());
        }
        else {
            log("[MiddleClickCameraFix] Failed to locate Pleione mouse/camera patterns.");
        }
    }

    MiddleClickCameraFix::~MiddleClickCameraFix() {
        for (auto& p : m_patches) {
            undoPatch(p);
        }
    }

    void MiddleClickCameraFix::apply() {
        if (!m_isAvailable) {
            return;
        }

        for (auto& p : m_patches) {
            if (m_enabled) {
                patch(p);
            }
            else {
                undoPatch(p);
            }
        }
    }

    void MiddleClickCameraFix::onPatchUI() {
        if (!m_isAvailable) {
            return;
        }

        markLastPatchUILocalized();

        const char* locName = trModName(m_patchName);
        if (getMenuLanguage() != MenuLanguage::English && locName != m_patchName.c_str()) {
            std::string label = std::string(locName) + "###" + m_patchName;
            if (ImGui::Checkbox(label.c_str(), &m_enabled)) {
                apply();
            }
        }
        else {
            if (ImGui::Checkbox(m_patchName.c_str(), &m_enabled)) {
                apply();
            }
        }

        const char* locDesc = trModDesc(m_patchName, m_tooltip);
        if (locDesc != nullptr && locDesc[0] != '\0' && ImGui::IsItemHovered()) {
            ImGui::BeginTooltip();
            ImGui::PushTextWrapPos(ImGui::GetFontSize() * 24.0f);
            ImGui::TextUnformatted(locDesc);
            ImGui::PopTextWrapPos();
            ImGui::EndTooltip();
        }
    }

    void MiddleClickCameraFix::onConfigLoad(const Config& cfg) {
        m_enabled = cfg.get<bool>("MiddleClickCameraFix.Enabled").value_or(true);
        apply();
    }

    void MiddleClickCameraFix::onConfigSave(Config& cfg) {
        cfg.set<bool>("MiddleClickCameraFix.Enabled", m_enabled);
    }
}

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
        std::string missing;

        auto missed = [&missing](const char* site) {
            if (!missing.empty()) {
                missing += ", ";
            }
            missing += site;
        };

        // 1. CGlobalConsole::OnMouseMButtonRepeat: NOP CWindowMgr::LoseFocus() so holding
        //    middle-click doesn't repeatedly close open context menus or defocus UI windows.
        if (auto addr = scan("Pleione.dll",
            "56 8B C8 FF 92 ? ? ? ? 8B 0D ? ? ? ? E8 ? ? ? ? 5E C2 08 00"))
        {
            Patch p{};
            p.address = *addr + 9;
            p.bytes = { 0x90, 0x90, 0x90, 0x90, 0x90, 0x90, 0x90, 0x90, 0x90, 0x90, 0x90 };
            m_patches.push_back(std::move(p));
        }
        else {
            missed("OnMouseMButtonRepeat");
        }

        // 2. CGlobalConsole::OnMouseMButtonDblClk: NOP CWindowMgr::LoseFocus().
        //    605.0: the console sub-object moved 0x1C0 -> 0x198 (lea ecx, [esi+0x198] around the call).
        if (auto addr = scan("Pleione.dll",
            "51 8B C8 FF 52 ? 8B 0D ? ? ? ? E8 ? ? ? ? 8D 8E ? ? 00 00"))
        {
            Patch p{};
            p.address = *addr + 6;
            p.bytes = { 0x90, 0x90, 0x90, 0x90, 0x90, 0x90, 0x90, 0x90, 0x90, 0x90, 0x90 };
            m_patches.push_back(std::move(p));
        }
        else {
            missed("OnMouseMButtonDblClk");
        }

        // 3. CGlobalConsole::OnMouseRButtonRepeat: fix Pleione bug reading the MButton target
        //    instead of the RButton target, while keeping RButton's normal LoseFocus() intact
        //    so right-click dragging still unfocuses the chat input box as expected.
        //    605.0: MButton target 0x5AC -> 0x584, RButton target 0x5A0 -> 0x578.
        //    606.1: Pleione reads [esi+0x578] (the RButton target) itself, so the 0x78 write is a
        //    no-op there; the scan wildcards the moved target offset low byte (0x84 / 0x78, same
        //    0x05 page) and the cursor push offsets.
        if (auto addr = scan("Pleione.dll",
            "56 8B F1 8B 86 ? 05 00 00 48 74 ? FF B6 ? 05 00 00 8B 0D ? ? ? ? FF B6 ? 05 00 00 E8 ? ? ? ? 85 C0 74 ? 8B 10 81 C6 98 01 00 00 56 8B C8 FF 52 70"))
        {
            Patch p{};
            p.address = *addr + 5;
            p.bytes = { 0x78 };
            m_patches.push_back(std::move(p));
        }
        else {
            missed("OnMouseRButtonRepeat");
        }

        // 4. CGlobalConsole::CheckPickingChange: keep UI/world hover active while middle-click
        //    is held so right-click can still target menus/NPCs/UI (RButton/LButton untouched).
        //    605.0: fields moved (5A8/5AC -> 580/584, 59C/5A0 -> 574/578) and the compare is now
        //    cmp dword [esi+..], 1, so the jne that gets NOP'd sits at +16. Unchanged in 606.1.
        if (auto addr = scan("Pleione.dll",
            "80 BE ? ? 00 00 00 74 ? 83 BE ? ? 00 00 01 75 ? 80 BE ? ? 00 00 00 74 ? 83 BE ? ? 00 00 01 74 ?"))
        {
            Patch mHover{};
            mHover.address = *addr + 16;
            mHover.bytes = { 0x90, 0x90 };
            m_patches.push_back(std::move(mHover));
        }
        else {
            missed("CheckPickingChange");
        }

        // 5. CGlobalConsole::ControlCursor: don't freeze cursor updates while middle-click
        //    is held (RButton/LButton untouched).
        //    605.0: fields moved (5A8 -> 580, 59C -> 574). Unchanged in 606.1.
        if (auto addr = scan("Pleione.dll",
            "38 9E ? ? 00 00 0F 85 ? ? ? ? 38 9E ? ? 00 00 0F 85 ? ? ? ? 83 BE ? ? 00 00 01"))
        {
            Patch mCursor{};
            mCursor.address = *addr + 6;
            mCursor.bytes = { 0x90, 0x90, 0x90, 0x90, 0x90, 0x90 };
            m_patches.push_back(std::move(mCursor));
        }
        else {
            missed("ControlCursor");
        }

        m_isAvailable = !m_patches.empty();
        if (m_isAvailable) {
            if (missing.empty()) {
                log("[MiddleClickCameraFix] Ready (%zu patches).", m_patches.size());
            }
            else {
                log("[MiddleClickCameraFix] Ready (%zu/5 patches), missing: %s.", m_patches.size(), missing.c_str());
            }
        }
        else {
            log("[MiddleClickCameraFix] Failed to locate Pleione mouse/camera patterns (missing: %s).", missing.c_str());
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

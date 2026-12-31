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

        // 700.2 x64 client: all five sites are in Pleione.dll's CGlobalConsole mouse/cursor
        // handlers (vtable 0x1808642c8, same 19-slot order as the old x86 builds). The handlers
        // are __fastcall (rcx = CGlobalConsole*) and the console's button-state fields moved
        // with the x64 layout: pairs at +0x720/+0x724, +0x72c/+0x730, +0x738/+0x73c (were
        // +0x568..+0x588), console lookup key +0x768 (was +0x5a0), sub-object +0x310 (was
        // +0x198), CWindowMgr::LoseFocus() = FUN_180110466 (was FUN_638a621a).

        // 1. CGlobalConsole::OnMouseMButtonRepeat (vtable slot 8, FUN_180010acc, 0x180010acc):
        //    NOPs CWindowMgr::LoseFocus() so holding middle-click doesn't repeatedly close open
        //    context menus or defocus UI windows. The call is the function's tail jmp
        //    "E9 rel32" -> LoseFocus at pattern + 0x43; turning it into "ret" keeps the epilogue
        //    (add rsp,0x20; pop rsi is at +0x3e..+0x42, right before it).
        if (auto addr = scan("Pleione.dll",
            "56 48 83 EC 20 48 89 CE 48 8B 0D ? ? ? ? 48 8B 96 68 07 00 00 E8 ? ? ? ? 48 85 C0 74 ? 48 81 C6 10 03 00 00 4C 8B 00 48 89 C1 48 89 F2 41 FF 90 00 01 00 00 48 8B 0D ? ? ? ? 48 83 C4 20 5E E9"))
        {
            if (*(uint8_t*)(*addr + 0x43) == 0xE9) {
                Patch p{};
                p.address = *addr + 0x43;
                p.bytes = { 0xC3, 0x90, 0x90, 0x90, 0x90 }; // ret + 4 nops
                m_patches.push_back(std::move(p));
            }
            else {
                missed("OnMouseMButtonRepeat");
            }
        }
        else {
            missed("OnMouseMButtonRepeat");
        }

        // 2. CGlobalConsole::OnMouseMButtonDblClk (vtable slot 7, FUN_180010a54, 0x180010a54):
        //    NOPs "mov rcx,[rip+..]; call LoseFocus" (12 bytes at pattern + 0x34) so
        //    double-clicking middle button doesn't defocus; the pair-C state record that follows
        //    keeps running (same as the old build).
        if (auto addr = scan("Pleione.dll",
            "56 48 83 EC 20 48 89 CE 48 8B 0D ? ? ? ? 48 8B 96 68 07 00 00 E8 ? ? ? ? 48 85 C0 74 ? 48 8D 96 10 03 00 00 4C 8B 00 48 89 C1 41 FF 90 F8 00 00 00 48 8B 0D ? ? ? ? E8 ? ? ? ? 8B 86 A0 03 00 00"))
        {
            if (*(uint8_t*)(*addr + 0x34) == 0x48 && *(uint8_t*)(*addr + 0x3B) == 0xE8) {
                Patch p{};
                p.address = *addr + 0x34;
                p.bytes = { 0x90, 0x90, 0x90, 0x90, 0x90, 0x90, 0x90, 0x90, 0x90, 0x90, 0x90, 0x90 };
                m_patches.push_back(std::move(p));
            }
            else {
                missed("OnMouseMButtonDblClk");
            }
        }
        else {
            missed("OnMouseMButtonDblClk");
        }

        // 3. CGlobalConsole::OnMouseRButtonRepeat (vtable slot 12, FUN_180010cfc, 0x180010cfc):
        //    fixes Pleione's bug reading the MButton target instead of the RButton target. The
        //    field read is "cmp dword ptr [rcx+0x730], 1" (83 B9 30 07 00 00 01); the low byte
        //    of the displacement is at pattern + 7. 0x730 is the RButton state pair's kind dword
        //    in 700.2, so the read is already the RButton target and writing 0x30 is the faithful
        //    (no-op) equivalent of the old 0x78 write. (Writing 0x24 would read +0x724, the
        //    MButton pair, i.e. re-introduce the bug - don't.)
        if (auto addr = scan("Pleione.dll",
            "56 48 83 EC 20 83 B9 30 07 00 00 01 75 ? 48 83 C4 20 5E C3 48 89 CE 48 8B 0D ? ? ? ? 48 8B 96 68 07 00 00 E8 ? ? ? ? 48 85 C0 74 ? 48 81 C6 10 03 00 00 4C 8B 00 48 89 C1 48 89 F2 41 FF 90 E0 00 00 00"))
        {
            if (*(uint8_t*)(*addr + 5) == 0x83 && *(uint8_t*)(*addr + 7) == 0x30) {
                Patch p{};
                p.address = *addr + 7;
                p.bytes = { 0x30 };
                m_patches.push_back(std::move(p));
            }
            else {
                missed("OnMouseRButtonRepeat");
            }
        }
        else {
            missed("OnMouseRButtonRepeat");
        }

        // 4. CGlobalConsole::CheckPickingChange (FUN_1800143fe, 0x1800143fe): keeps UI/world
        //    hover active while middle-click is held so right-click can still target
        //    menus/NPCs/UI (RButton/LButton pairs untouched). The NOP'd jump is the pair-C
        //    "jne" after "cmp dword [rsi+0x73c], 1": pattern hits at 0x180014449 (pair C byte
        //    compare), the jne sits at pattern + 16.
        if (auto addr = scan("Pleione.dll",
            "80 BE 38 07 00 00 01 75 ? 83 BE 3C 07 00 00 01 75 ?"))
        {
            if (*(uint8_t*)(*addr + 16) == 0x75) {
                Patch mHover{};
                mHover.address = *addr + 16;
                mHover.bytes = { 0x90, 0x90 };
                m_patches.push_back(std::move(mHover));
            }
            else {
                missed("CheckPickingChange");
            }
        }
        else {
            missed("CheckPickingChange");
        }

        // 5. CGlobalConsole::ControlCursor (FUN_180010694, 0x180010694): doesn't freeze cursor
        //    updates while middle-click is held (RButton/LButton untouched). Pattern hits at
        //    0x1800106fc (pair-C byte compare "cmp byte [rsi+0x738], 0"); the early-return jne
        //    after it is at pattern + 7.
        if (auto addr = scan("Pleione.dll",
            "80 BE 38 07 00 00 00 75 ? 80 BE 2C 07 00 00 00 74 ?"))
        {
            if (*(uint8_t*)(*addr + 7) == 0x75) {
                Patch mCursor{};
                mCursor.address = *addr + 7;
                mCursor.bytes = { 0x90, 0x90 };
                m_patches.push_back(std::move(mCursor));
            }
            else {
                missed("ControlCursor");
            }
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

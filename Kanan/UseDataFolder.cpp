#include <cstdint>

#include <imgui.h>

#include <Scan.hpp>

#include "Log.hpp"
#include "UseDataFolder.hpp"

using namespace std;

namespace kanan {
    UseDataFolder::UseDataFolder()
        : m_isEnabled{ false },
        m_fileSystem{ 0 },
        m_setLookUpOrder{ nullptr }
    {
        log("[UseDataFolder] Entering constructor...");

        auto esl = GetModuleHandleA("ESL.dll");

        if (esl == nullptr) {
            log("[UseDataFolder] ESL.dll is not loaded");
            log("[UseDataFolder] Leaving constructor.");
            return;
        }

        // 700.2 (x64): esl::CFileSystem is a global object in ESL.dll's .data (700.2: ESL+0x1612A0).
        // The old client.exe scan (mov ecx, <addr>; call ...; cmp byte [ebx+13h],0) was for the
        // monolithic x86 client and matches nothing in 606.1 or 700.2. The object is found from
        // ESL's init code that starts the file system:
        //   48 8D 0D xx xx xx xx   lea  rcx, [rip+disp]      -> the CFileSystem object
        //   48 89 F2               mov  rdx, rsi             (esl_init_desc)
        //   E8 xx xx xx xx         call CFileSystem::StartUp
        //   80 7E 12 01            cmp  byte ptr [rsi+12h], 1
        auto address = scan("ESL.dll", "48 8D 0D ? ? ? ? 48 89 F2 E8 ? ? ? ? 80 7E 12 01");

        if (address) {
            auto lea = *address;
            auto target = lea + 7 + (intptr_t)*(const int32_t*)(lea + 3);

            // Make sure this really is CFileSystem::StartUp being called.
            auto callSite = lea + 10;
            auto startUp = (uintptr_t)GetProcAddress(esl, "?StartUp@CFileSystem@esl@@AEAAXAEBUesl_init_desc@2@@Z");
            auto callTarget = (uintptr_t)callSite + 5 + (intptr_t)*(const int32_t*)(callSite + 1);

            if (startUp != 0 && callTarget == startUp) {
                m_fileSystem = target;

                log("[UseDataFolder] Got address of CFileSystem %p", (void*)m_fileSystem);
            }
            else {
                log("[UseDataFolder] Unexpected code at %p, not using it as CFileSystem.", (void*)lea);
            }
        }
        else {
            log("[UseDataFolder] Failed to get address of CFileSystem");
        }

        // SetLookUpOrder is exported by ESL.dll (700.2: ?SetLookUpOrder@CFileSystem@esl@@QEAAXW4EFileLookUpOrder@esl_constant@2@@Z,
        // 0x18005B6AA). On x64 the member function is the plain x64 convention: rcx = CFileSystem*, edx = order.
        m_setLookUpOrder = (decltype(m_setLookUpOrder))GetProcAddress(esl,
            "?SetLookUpOrder@CFileSystem@esl@@QEAAXW4EFileLookUpOrder@esl_constant@2@@Z");

        if (m_setLookUpOrder != nullptr) {
            log("[UseDataFolder] Got address of SetLookUpOrder %p", (void*)m_setLookUpOrder);
        }
        else {
            log("[UseDataFolder] Failed to get address of SetLookUpOrder");
        }

        log("[UseDataFolder] Leaving constructor.");
    }

    void UseDataFolder::onUI() {
        if (ImGui::CollapsingHeader("Use Data Folder")) {
            ImGui::TextWrapped(
                "Causes the game to load its files from the /data/ directory letting you modify the files Mabinogi uses. "
                "NOTE: You must restart the game after enabling or disabling this mod for it take effect."
            );
            ImGui::Spacing();

            if (ImGui::Checkbox("Enable Data Folder", &m_isEnabled)) {
                apply();
            }
        }
    }

    void UseDataFolder::onConfigLoad(const Config& cfg) {
        m_isEnabled = cfg.get<bool>("UseDataFolder.Enabled").value_or(false);

        if (m_isEnabled) {
            apply();
        }
    }

    void UseDataFolder::onConfigSave(Config& cfg) {
        cfg.set<bool>("UseDataFolder.Enabled", m_isEnabled);
    }

    void UseDataFolder::apply() {
        if (!m_isEnabled || m_fileSystem == 0 || m_setLookUpOrder == nullptr) {
            return;
        }

        log("[UseDataFolder] Toggling on");

        m_setLookUpOrder(m_fileSystem, 0);
    }
}

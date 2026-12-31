#include <cstdint>
#include <cwchar>

#include <imgui.h>

#include <Scan.hpp>

#include "Log.hpp"
#include "TargetProps.hpp"

namespace kanan {
    TargetProps::TargetProps()
        : PatchMod{ "Target Props", "CTRL-targeting can also pick props while in combat mode." },
        m_enabled{ false },
        m_isAvailable{ false },
        m_patch{}
    {
        log("[TargetProps] Entering constructor...");

        // 700.2 (x64), Pleione.dll: the combat target filter picks L"enemy" in combat mode and
        // L"enemy > npc" otherwise:
        //   83 F8 01               cmp  eax, 1
        //   75 16                  jne  short ...
        //   48 8D 15 xx xx xx xx   lea  rdx, [rip+disp]   -> L"enemy" (wide)
        //   48 8D 8D D8 00 00 00   lea  rcx, [rbp+0D8h]   (the CString being filled in)
        //   ...
        // (functions\1800c99ea_FUN_1800c99ea.c: operator=(local_90, L"enemy") / L"enemy > npc").
        // The x86 build pushed the literal's address as an immediate; the x64 build loads it
        // RIP-relative, so the patch rewrites the 4-byte displacement to point at the game's own
        // L"enemy|prop" literal, which is in the same image (a relative displacement is good at
        // any load address; Kanan's own string can't be reached from there).
        auto address = scan("Pleione.dll", "83 F8 01 75 16 48 8D 15 ? ? ? ? 48 8D 8D");

        if (!address) {
            log("[TargetProps] Failed to find the combat target filter.");
        }
        else {
            auto lea = *address + 5;                    // 48 8D 15 disp32
            auto dispAddress = lea + 3;                 // the 4-byte displacement
            auto next = lea + 7;                        // address of the next instruction
            auto text = (const wchar_t*)(next + (intptr_t)*(const int32_t*)dispAddress);

            if (text == nullptr || wcscmp(text, L"enemy") != 0) {
                log("[TargetProps] Unexpected code at %p, not patching.", (void*)lea);
            }
            else {
                // The game's own L"enemy|prop" literal (UTF-16LE, in .rdata).
                auto propLiteral = scan("Pleione.dll",
                    "65 00 6E 00 65 00 6D 00 79 00 7C 00 70 00 72 00 6F 00 70 00 00 00");
                auto delta = propLiteral ? (int64_t)*propLiteral - (int64_t)next : (int64_t)0;

                if (!propLiteral || delta < (int64_t)INT32_MIN || delta > (int64_t)INT32_MAX) {
                    log("[TargetProps] Failed to find the enemy|prop literal, not patching.");
                }
                else {
                    m_patch.address = dispAddress;
                    m_patch.bytes = {
                        (int16_t)(delta & 0xFF), (int16_t)((delta >> 8) & 0xFF),
                        (int16_t)((delta >> 16) & 0xFF), (int16_t)((delta >> 24) & 0xFF)
                    };
                    m_isAvailable = true;

                    log("[TargetProps] Found the combat target filter at %p", (void*)dispAddress);
                }
            }
        }

        log("[TargetProps] Leaving constructor.");
    }

    void TargetProps::apply() {
        if (!m_isAvailable) {
            return;
        }

        log("[TargetProps] Toggling %s", m_enabled ? "on" : "off");

        if (m_enabled) {
            patch(m_patch);
        }
        else {
            undoPatch(m_patch);
        }
    }

    void TargetProps::onPatchUI() {
        if (!m_isAvailable) {
            return;
        }

        if (ImGui::Checkbox("Target Props", &m_enabled)) {
            apply();
        }

        if (ImGui::IsItemHovered()) {
            ImGui::SetTooltip("CTRL-targeting can also pick props while in combat mode.");
        }
    }

    void TargetProps::onConfigLoad(const Config& cfg) {
        m_enabled = cfg.get<bool>("TargetProps.Enabled").value_or(false);

        if (m_enabled) {
            apply();
        }
    }

    void TargetProps::onConfigSave(Config& cfg) {
        cfg.set<bool>("TargetProps.Enabled", m_enabled);
    }
}

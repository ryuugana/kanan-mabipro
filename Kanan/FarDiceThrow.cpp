#include <cstring>

#include <imgui.h>

#include "Log.hpp"
#include "FarDiceThrow.hpp"

using namespace std;

namespace kanan {
    // G13 client (Skill.dll), core::CSkillDiceThrowing::GetSkillUsable reads the throw range from
    // the skill's data into a local at +0x58 (603.2: +0x5B, the prologue shrank by 3 bytes):
    //   fld dword ptr [eax+44h]
    //   push 1
    //   fstp dword ptr [esp+18h]
    // Those 9 bytes jump to our hook, which does the same and then puts our range in the local.
    namespace {
        constexpr auto getSkillUsableName =
            "?GetSkillUsable@CSkillDiceThrowing@core@@UBE?AW4ESkillProcessType@2@AAUSSkillContext@2@_KPAW4ECursorType@@PAM@Z";
        constexpr uintptr_t rangeOffset = 0x5B;
        constexpr uint8_t rangeBytes[] = { 0xD9, 0x40, 0x44, 0x6A, 0x01, 0xD9, 0x5C, 0x24, 0x18 };
        // The range AstralWorld used.
        constexpr float throwRange = 30000.0f;
    }

    static float g_diceThrowRange{ throwRange };
    static uintptr_t g_diceThrowReturn{ 0 };

    static __declspec(naked) void hookDiceThrowRange() {
        __asm {
            fld     dword ptr [eax + 0x44]
            push    1
            fstp    dword ptr [esp + 0x18]
            fld     dword ptr [g_diceThrowRange]
            fstp    dword ptr [esp + 0x18]
            jmp     dword ptr [g_diceThrowReturn]
        }
    }

    FarDiceThrow::FarDiceThrow()
        : PatchMod{ "Far Dice Throw", "" },
        m_isEnabled{ false },
        m_isReady{ false },
        m_isSettled{ false },
        m_patch{}
    {
        log("[FarDiceThrow] Entering constructor...");

        // Skill.dll is loaded by the game some time after Kanan starts, so on some launches the
        // export isn't there yet while the mods are made: onFrame looks again until it is.
        resolve();
        log("[FarDiceThrow] Leaving constructor");
    }

    // Looks the skill class up in Skill.dll (once it's loaded) and hooks its throw range.
    bool FarDiceThrow::resolve() {
        if (m_isReady || m_isSettled) {
            return m_isReady;
        }

        auto skill = GetModuleHandleA("Skill.dll");

        if (skill == nullptr) {
            return false;
        }

        // Skill.dll is loaded: from here on a miss is the game's code having moved.
        m_isSettled = true;

        auto getSkillUsable = (uintptr_t)GetProcAddress(skill, getSkillUsableName);

        if (getSkillUsable == 0) {
            log("[FarDiceThrow] Failed to find core::CSkillDiceThrowing::GetSkillUsable");
            return false;
        }

        auto site = getSkillUsable + rangeOffset;

        if (memcmp((const void*)site, rangeBytes, sizeof(rangeBytes)) != 0) {
            log("[FarDiceThrow] The dice throw code at %p isn't the one expected", site);
            return false;
        }

        auto rel = (int32_t)((uintptr_t)&hookDiceThrowRange - (site + 5));

        g_diceThrowReturn = site + sizeof(rangeBytes);
        m_patch.address = site;
        m_patch.bytes = {
            0xE9, (int16_t)(rel & 0xFF), (int16_t)((rel >> 8) & 0xFF), (int16_t)((rel >> 16) & 0xFF), (int16_t)((rel >> 24) & 0xFF),
            0x90, 0x90, 0x90, 0x90
        };
        m_isReady = true;

        log("[FarDiceThrow] Found the dice throw range at %p", site);

        // Enabled in the config before Skill.dll was there: put the patch in now.
        if (m_isEnabled) {
            apply();
        }

        return true;
    }

    void FarDiceThrow::onFrame() {
        if (!m_isReady && !m_isSettled) {
            resolve();
        }
    }

    void FarDiceThrow::apply() {
        if (!m_isReady) {
            return;
        }

        log("[FarDiceThrow] Toggling %s", m_isEnabled ? "on" : "off");

        if (m_isEnabled) {
            patch(m_patch);
        }
        else {
            undoPatch(m_patch);
        }
    }

    void FarDiceThrow::onPatchUI() {
        if (!m_isReady) {
            return;
        }

        if (ImGui::Checkbox("Far Dice Throw", &m_isEnabled)) {
            apply();
        }

        if (ImGui::IsItemHovered()) {
            ImGui::SetTooltip("Lets you throw dice at a spot much farther away.");
        }
    }

    void FarDiceThrow::onConfigLoad(const Config& cfg) {
        m_isEnabled = cfg.get<bool>("FarDiceThrow.Enabled").value_or(false);

        if (m_isEnabled) {
            apply();
        }
    }

    void FarDiceThrow::onConfigSave(Config& cfg) {
        cfg.set<bool>("FarDiceThrow.Enabled", m_isEnabled);
    }
}

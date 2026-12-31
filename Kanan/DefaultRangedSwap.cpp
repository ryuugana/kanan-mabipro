#include <imgui.h>

#include <Scan.hpp>

#include "Log.hpp"
#include "DefaultRangedSwap.hpp"

using namespace std;

namespace kanan {
    // Skill ids, in the same order as AstralWorld's DefaultRangedSwap setting (0-6).
    static const uint16_t g_rangedSkills[] = {
        0x5209, // 0: Ranged Attack (21001, the game's default)
        0x520A, // 1: Magnum Shot (21002)
        0x520B, // 2: Mari's Arrow Revolver (21003)
        0x520C, // 3: Arrow Revolver (21004)
        0x520E, // 4: Support Shot (21006)
        0x520F, // 5: Mirage Missile (21007)
        0x55FB, // 6: Crash Shot (22011)
    };

    // 700.2 x64: core::ISkillMgr::GetBasicRangedAttackSkill in Standard.dll, export
    // ?GetBasicRangedAttackSkill@ISkillMgr@core@@QEBAGXZ (RVA 0x103A60). The whole function (38
    // bytes) is unique in Standard.dll:
    //   sub rsp,28h
    //   mov rax,[rcx] ; call [rax+8]            ; ICharacter*
    //   mov rcx,rax ; call ICharacter::IsGiant
    //   xor ecx,ecx ; test al,al ; setne cl
    //   lea eax,[rcx+rcx*8]                     ; 0 or 9
    //   add eax,5209h                           ; Ranged Attack (human) / +9 = 5212h (giant)   <- patched
    //   add rsp,28h ; ret
    // The old 606.1 immediate patch (mov ax,5212h / add eax,-9) no longer exists, so the 8 bytes at
    // +0x19 are replaced with `mov eax,<skill>` + 3 nops (same size, no trampoline needed).
    static constexpr auto getBasicRangedAttackSkillPattern =
        "48 83 EC 28 48 8B 01 FF 50 08 48 89 C1 E8 ? ? ? ? 31 C9 84 C0 0F 95 C1 8D 04 C9 05 09 52 00 00 48 83 C4 28 C3";
    static constexpr uintptr_t basicRangedAttackSkillPatchOffset = 0x19; // lea eax,[rcx+rcx*8] at +0x19, add eax,5209h at +0x1C

    DefaultRangedSwap::DefaultRangedSwap()
        : PatchMod{ "Default Ranged Swap", "" },
        m_patch{},
        m_choice{ 0 }
    {
        auto address = scan("Standard.dll", getBasicRangedAttackSkillPattern);

        if (address) {
            log("[DefaultRangedSwap] Found GetBasicRangedAttackSkill %p (patch at %p)",
                (void*)*address, (void*)(*address + basicRangedAttackSkillPatchOffset));

            m_patch.address = *address + basicRangedAttackSkillPatchOffset;
        }
        else {
            log("[DefaultRangedSwap] Failed to find address.");
            m_hasFailingPatch = true;
        }
    }

    void DefaultRangedSwap::onPatchUI() {
        if (m_patch.address == 0) {
            return;
        }

        if (ImGui::Combo("Default Ranged Swap", &m_choice, "Ranged Attack (off)\0Magnum Shot\0Mari's Arrow Revolver\0Arrow Revolver\0Support Shot\0Mirage Missile\0Crash Shot\0\0")) {
            apply();
        }

        if (ImGui::IsItemHovered()) {
            ImGui::SetTooltip("Uses the chosen skill in place of the basic Ranged Attack.");
        }
    }

    void DefaultRangedSwap::onConfigLoad(const Config& cfg) {
        m_choice = cfg.get<int>("DefaultRangedSwap.Choice").value_or(0);

        if (m_choice < 0 || m_choice > 6) {
            m_choice = 0;
        }

        if (m_choice != 0) {
            apply();
        }
    }

    void DefaultRangedSwap::onConfigSave(Config& cfg) {
        cfg.set<int>("DefaultRangedSwap.Choice", m_choice);
    }

    void DefaultRangedSwap::apply() {
        if (m_patch.address == 0) {
            return;
        }

        log("[DefaultRangedSwap] Applying choice %d", m_choice);

        if (m_choice <= 0 || m_choice > 6) {
            undoPatch(m_patch);
            return;
        }

        // 8 bytes replacing `lea eax,[rcx+rcx*8]; add eax,5209h`:
        //   mov eax,<skill>  (B8 lo hi 00 00) ; nop ; nop ; nop
        // Returns the chosen skill for both human and giant (the old hook did the same when al was 0).
        auto skill = g_rangedSkills[m_choice];

        m_patch.bytes = {
            0xB8,
            (int16_t)(skill & 0xFF), (int16_t)((skill >> 8) & 0xFF), 0x00, 0x00,
            0x90, 0x90, 0x90
        };

        patch(m_patch);
    }
}

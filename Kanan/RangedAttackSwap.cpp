#include <imgui.h>

#include <Scan.hpp>

#include "Log.hpp"
#include "RangedAttackSwap.hpp"

using namespace std;

namespace kanan {
    RangedAttackSwap::RangedAttackSwap()
        : PatchMod{ "Ranged Attack Swap", "" },
        m_choice{ 0 },
        m_patch{}
    {
        // 700.2 x64: the action-name -> skill-id table the client builds at start-up is
        // pleione::FUN_1800a0958 (Pleione.dll 0x1800a0958, 3414 bytes; 606.1 x86:
        // FUN_638b77e2). Each entry builds a CString for the action name and calls
        // 0x1800a1736(this, id16 in dx, &name):
        //   1800a1532: 66 BA 09 52   mov dx, 5209h   ; "ranged_attack"
        //   1800a1536: E8 FB 01 00 00 call 0x1800a1736
        // (the old mod patched `mov eax,5209h` in Client.exe, which no longer contains it).
        // The skill id is the 16-bit immediate at match + 2 (0x1800a1534).
        auto address = scan("Pleione.dll", "66 BA 09 52 E8 ? ? ? ? 48 8D 15");

        if (address) {
            log("Got RangedAttackSwap %p", (void*)*address);

            m_patch.address = *address + 2;
            m_patch.bytes = { 0x09, 0x52 };
        }
        else {
            log("Failed to find RangedAttackSwap address.");
        }
    }

    void RangedAttackSwap::onPatchUI() {
        if (m_patch.address == 0) {
            return;
        }

        if (ImGui::Combo("Ranged Attack Swap", &m_choice, "Disabled\0Magnum Shot\0Arrow Revolver\0Support Shot\0Mirage Missile\0Crash Shot\0Spider Shot\0Urgent Shot\0\0")) {
            apply();
        }
    }

    void RangedAttackSwap::onConfigLoad(const Config& cfg) {
        m_choice = cfg.get<int>("RangedAttackSwap.Choice").value_or(0);

        if (m_choice != 0) {
            apply();
        }
    }

    void RangedAttackSwap::onConfigSave(Config& cfg) {
        cfg.set<int>("RangedAttackSwap.Choice", m_choice);
    }

    void RangedAttackSwap::apply() {
        if (m_patch.address == 0) {
            return;
        }

        log("Applying RangedAttackSwap...");

        switch (m_choice) {
        case 1: //Magnum Shot
            m_patch.bytes = { 0x0A, 0x52 };
            break;
        case 2: //Arrow Revolver
            m_patch.bytes = { 0x0C, 0x52 };
            break;
        case 3: //Support Shot
            m_patch.bytes = { 0x0E, 0x52 };
            break;
        case 4: //Mirage Missile
            m_patch.bytes = { 0x0F, 0x52 };
            break;
        case 5: //Crash Shot
            m_patch.bytes = { 0xFB, 0x55 };
            break;
        case 6: //Spider Shot
            // TODO(x64): 0x5214 has no action-name entry in the 700.2 mapping table
            // (FUN_1800a0958: ranged_attack/magnum_shot/arrow_revolver/mirage_missile/
            // support_shot/crash_shot only) and no "spider_shot" string exists in any 700.2
            // binary; patching ranged_attack to 0x5214 still writes the id, but whether the
            // client knows skill 0x5214 cannot be confirmed from the binaries (skillinfo is
            // runtime data) - verify in-game before enabling.
            m_patch.bytes = { 0x14, 0x52 };
            break;
        case 7: //Urgent Shot
            // TODO(x64): see case 6 - 0x5216 is also absent from the 700.2 action table
            // (FUN_1800a0958) and from every 700.2 string table; runtime skill existence
            // unconfirmed.
            m_patch.bytes = { 0x16, 0x52 };
            break;
        default: //Disable on default
        case 0: //Disabled
            m_patch.bytes = { 0x09, 0x52 };
        }

        patch(m_patch);
    }
}

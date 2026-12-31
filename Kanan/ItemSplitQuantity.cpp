#include <algorithm>

#include <imgui.h>

#include <Scan.hpp>

#include "Log.hpp"
#include "ItemSplitQuantity.hpp"

using namespace std;

namespace kanan {
    // 700.2 x64 client (Pleione.dll), where the item split (bundle) window sets its starting
    // amount (a word at +0x1a8 of the window; +0x140 in the old 606.1 x86 client):
    //   mov qword ptr [rsi+0x1a0], rdi
    //   mov word ptr [rsi+0x1a8], 1          ; 66 C7 86 A8 01 00 00 01 00
    //   mov word ptr [rsi+0x1aa], ax
    // The x64 build stores the 1 as an immediate instead of the old "xor eax,eax; inc eax" pair, so
    // the quantity is written over the two immediate bytes (default 01 00) rather than reusing the
    // old "push quantity / pop eax" patch. The scan hits the first instruction above; the
    // immediate (01 00) is at hit + 14 (inside "mov word ptr [rsi+0x1a8], 1").
    namespace {
        constexpr auto splitPattern =
            "48 89 BE A0 01 00 00 66 C7 86 A8 01 00 00 ? ? 66 89 86 AA 01 00 00";
        constexpr uintptr_t quantityImmediateOffset = 14; // hit+7 is the 66 of the mov, +10..+13 the disp32, +14/+15 the imm16
        constexpr int defaultQuantity = 1;
        constexpr int minQuantity = 1;
        constexpr int maxQuantity = 10;
    }

    ItemSplitQuantity::ItemSplitQuantity()
        : m_isEnabled{ false },
        m_quantity{ defaultQuantity },
        m_isReady{ false },
        m_patch{}
    {
        log("[ItemSplitQuantity] Entering constructor...");

        auto address = scan("Pleione.dll", splitPattern);

        if (address) {
            m_patch.address = *address + quantityImmediateOffset;
            m_isReady = true;

            log("[ItemSplitQuantity] Found the item split window's starting amount at %p", (void*)m_patch.address);
        }
        else {
            log("[ItemSplitQuantity] Failed to find the item split window's starting amount");
        }

        log("[ItemSplitQuantity] Leaving constructor");
    }

    void ItemSplitQuantity::apply() {
        if (!m_isReady) {
            return;
        }

        if (m_isEnabled) {
            m_quantity = clamp(m_quantity, minQuantity, maxQuantity);
            // The immediate is a little-endian word (the game's default is 01 00).
            m_patch.bytes = { (int16_t)(m_quantity & 0xFF), 0x00 };
            patch(m_patch);

            log("[ItemSplitQuantity] Item split window starts at %d", m_quantity);
        }
        else {
            undoPatch(m_patch);

            log("[ItemSplitQuantity] Item split window starts at the game's default");
        }
    }

    void ItemSplitQuantity::onUI() {
        if (!m_isReady) {
            return;
        }

        if (ImGui::TreeNode("Item Split Quantity")) {
            ImGui::TextWrapped("Sets the amount the item split window starts at.");
            ImGui::Spacing();

            auto changed = ImGui::Checkbox("Enabled##ItemSplitQuantity", &m_isEnabled);

            changed |= ImGui::SliderInt("Amount##ItemSplitQuantity", &m_quantity, minQuantity, maxQuantity);

            if (changed) {
                apply();
            }

            ImGui::TreePop();
        }
    }

    void ItemSplitQuantity::onConfigLoad(const Config& cfg) {
        m_isEnabled = cfg.get<bool>("ItemSplitQuantity.Enabled").value_or(false);
        m_quantity = clamp(cfg.get<int>("ItemSplitQuantity.Quantity").value_or(defaultQuantity), minQuantity, maxQuantity);

        if (m_isEnabled) {
            apply();
        }
    }

    void ItemSplitQuantity::onConfigSave(Config& cfg) {
        cfg.set<bool>("ItemSplitQuantity.Enabled", m_isEnabled);
        cfg.set<int>("ItemSplitQuantity.Quantity", m_quantity);
    }
}

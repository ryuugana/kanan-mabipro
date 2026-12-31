#include <algorithm>

#include <imgui.h>

#include <Scan.hpp>

#include "Log.hpp"
#include "ScreenshotQuality.hpp"

namespace kanan {
    static constexpr int16_t GAME_QUALITY = 90;

    ScreenshotQuality::ScreenshotQuality()
        : m_isEnabled{ false },
        m_quality{ GAME_QUALITY },
        m_patches{}
    {
        // Pleione.dll passes a hard-coded JPEG quality of 90 down to
        // pleione::CRendererContext::CaptureScreen, which hands it to esl::CIJL::WriteJPEG (EXL.dll).
        // We change that immediate instead of hooking the JPEG writer.
        // The 50% quality used for the "report a player" screenshot upload is left alone.
        //
        // 700.2 x64: the quality is no longer `push 5Ah` but the 4th integer argument:
        //   41 B9 5A 00 00 00   mov r9d, 5Ah
        // passed to the full-screen capture helper FUN_18001182e (Pleione 0x18001182e) or straight
        // into the renderer's capture vtable (slot +0x208 / +0x210 / +0x218, was +0x10C/+0x110).
        // Each site below was verified to match once in the 700.2 Pleione.dll; the offset is the
        // position of the quality byte (the low byte of the r9d immediate) from the match.
        struct Site {
            const char* pattern;
            int offset;
        };

        const Site sites[] = {
            // FUN_18000189e (649 B, was FUN_638019fa): the two full-screen call sites.
            { "4C 8D 45 F8 48 89 F1 41 B9 5A 00 00 00 E8 ? ? ? ? 48 8D 4D E8 FF 15", 9 },
            { "4C 8D 45 F8 48 89 F9 41 B9 5A 00 00 00 E8 ? ? ? ? 48 8D 4D E0 FF 15", 9 },
            // FUN_180010e1e (2047 B, was OnKeyDown): one full-screen call site.
            { "48 89 F1 49 89 F8 41 B9 5A 00 00 00 E8 ? ? ? ? 48 8D 4D E8", 8 },
            // FUN_18001208c (138 B, was FUN_6380cbcb): region capture wrapper (vtable +0x218).
            { "48 8B 55 F0 41 B9 5A 00 00 00 41 FF D2 48 8B 45 F0", 6 },
            // FUN_1800123c4 (85 B): second region capture wrapper (vtable +0x210). New path in
            // 700.2 - not one of the 4 old sites, but the same hard-coded 90.
            { "4D 89 D8 41 B9 5A 00 00 00 FF 97 10 02 00 00 90 48 83 C4 48", 5 },
        };

        // The 50% report-a-player path (FUN_180650404, `mov r9d,32h` at 0x180650498) is not in
        // this list on purpose.

        for (const auto& site : sites) {
            auto address = scan("Pleione.dll", site.pattern);

            if (!address) {
                log("[ScreenshotQuality] Failed to find pattern %s", site.pattern);
                m_patches.clear();
                return;
            }

            auto qualityAddress = *address + site.offset;

            if (*(uint8_t*)qualityAddress != GAME_QUALITY) {
                log("[ScreenshotQuality] Unexpected quality byte at %p, not patching.", qualityAddress);
                m_patches.clear();
                return;
            }

            log("[ScreenshotQuality] Found screenshot quality at %p", qualityAddress);

            Patch p{};

            p.address = qualityAddress;
            p.bytes = { GAME_QUALITY };

            m_patches.emplace_back(p);
        }
    }

    void ScreenshotQuality::apply() {
        if (m_patches.empty()) {
            return;
        }

        m_quality = std::clamp(m_quality, 1, 100);

        if (m_isEnabled) {
            log("[ScreenshotQuality] Setting screenshot quality to %d", m_quality);

            for (auto& p : m_patches) {
                // Only the low byte of the r9d imm32 is written; 1..100 always fits.
                p.bytes = { (int16_t)m_quality };
                patch(p);
            }
        }
        else {
            log("[ScreenshotQuality] Restoring the game's screenshot quality");

            for (auto& p : m_patches) {
                undoPatch(p);
            }
        }
    }

    void ScreenshotQuality::onUI() {
        if (m_patches.empty()) {
            return;
        }

        if (ImGui::TreeNode("Screenshot Quality")) {
            bool changed = ImGui::Checkbox("Change Screenshot Quality", &m_isEnabled);

            changed |= ImGui::SliderInt("Quality", &m_quality, 1, 100);

            ImGui::TextWrapped("JPEG quality of screenshots, from 1 (smallest files) to 100 (best looking). The game normally uses 90.");

            if (changed) {
                apply();
            }

            ImGui::TreePop();
        }
    }

    void ScreenshotQuality::onConfigLoad(const Config& cfg) {
        m_isEnabled = cfg.get<bool>("ScreenshotQuality.Enabled").value_or(false);
        m_quality = cfg.get<int>("ScreenshotQuality.Quality").value_or(GAME_QUALITY);

        if (m_isEnabled) {
            apply();
        }
    }

    void ScreenshotQuality::onConfigSave(Config& cfg) {
        cfg.set<bool>("ScreenshotQuality.Enabled", m_isEnabled);
        cfg.set<int>("ScreenshotQuality.Quality", m_quality);
    }
}

#include <imgui.h>

#include <Scan.hpp>

#include "Log.hpp"
#include "ColorAltText.hpp"

using namespace std;

namespace kanan {
    // 700.2 x64: the alt-name colour block in Pleione.dll (the old 606.1 MabiPro equivalent was
    // CCatchBox's name setter FUN_63a771c2 @ 0x63a771c2; the old "client.exe C7 46 60 ..." pattern
    // was for the official x86 client and never matched MabiPro's Client.exe). The function is now
    // FUN_180419476 (0x180419476, 272 bytes). It compares the box's id with the local player and
    // writes the alt-name colours into the CCatchBox: shadow [box+7Ch] = 0xFF000000, text
    // [box+84h], outline [box+88h] (606.1: +50h/+58h/+5Ch). Self and others are compiled into one
    // block with cmove, so both sets of immediates are patched here:
    //   1804194B6: B8 00 CC 99 FF   mov eax,0xFF99CC00   ; self text
    //   1804194BB: B9 FF 66 33 FF   mov ecx,0xFF3366FF   ; others text
    //   1804194C0: 0F 44 C8         cmove ecx,eax
    //   1804194C3: B8 00 CC 99 30   mov eax,0x3099CC00   ; self outline (same RGB, alpha 30h)
    //   1804194C8: BA FF 66 33 30   mov edx,0x303366FF   ; others outline
    //   1804194CD: 0F 44 D0         cmove edx,eax
    //   1804194D0: 89 8E 84 00 00 00 mov [rsi+84h],ecx   ; text
    //   1804194D9: 89 96 88 00 00 00 mov [rsi+88h],edx   ; outline
    // Pattern verified: 1 hit in Pleione.dll at 0x1804194B6.
    //   +0x01 self text imm, +0x06 others text imm, +0x0E self outline imm, +0x13 others outline imm
    // The game's own outline is the text colour with alpha 30h, so the outline immediates are
    // patched with the chosen colour's RGB and alpha 30h.
    static constexpr auto altNameColorsPattern =
        "B8 00 CC 99 FF B9 FF 66 33 FF 0F 44 C8 B8 00 CC 99 30 BA FF 66 33 30 0F 44 D0 89 8E 84 00 00 00 89 96 88 00 00 00";
    static constexpr uintptr_t kSelfTextImmOffset = 0x01;
    static constexpr uintptr_t kOthersTextImmOffset = 0x06;
    static constexpr uintptr_t kSelfOutlineImmOffset = 0x0E;
    static constexpr uintptr_t kOthersOutlineImmOffset = 0x13;
    static constexpr unsigned int kOutlineAlpha = 0x30;

    ColorAltText::ColorAltText()
        : PatchMod{ "Color Alt Text", "" },
        m_isEnabledOthers{ false },
        argbValOthers{ 0xFFFFFFFF },
        rgbaOthers{ 1.0f, 1.0f, 1.0f },
        m_isEnabledSelf{ false },
        argbValSelf{ 0xFFFFFFFF },
        rgbaSelf{ 1.0f, 1.0f, 1.0f },
        m_patchSelfText{},
        m_patchSelfOutline{},
        m_patchOthersText{},
        m_patchOthersOutline{}
    {
        auto address = scan("Pleione.dll", altNameColorsPattern);

        if (address) {
            log("Got ColorAltText %p", (void*)*address);

            m_patchOthersText.address = *address + kOthersTextImmOffset;
            m_patchOthersOutline.address = *address + kOthersOutlineImmOffset;
            m_patchSelfText.address = *address + kSelfTextImmOffset;
            m_patchSelfOutline.address = *address + kSelfOutlineImmOffset;

            // Default patch bytes: white text, outline alpha 30h (in the order b g r a).
            m_patchSelfText.bytes = { 0xFF, 0xFF, 0xFF, 0xFF };
            m_patchSelfOutline.bytes = { 0xFF, 0xFF, 0xFF, (int16_t)kOutlineAlpha };
            m_patchOthersText.bytes = { 0xFF, 0xFF, 0xFF, 0xFF };
            m_patchOthersOutline.bytes = { 0xFF, 0xFF, 0xFF, (int16_t)kOutlineAlpha };
        }
        else {
            log("Failed to find ColorAltText address");
            m_hasFailingPatch = true;
        }
    }

    void ColorAltText::onPatchUI() {
        if (m_patchSelfText.address == 0 || m_patchOthersText.address == 0) {
            return;
        }

        bool reapply = false;
        ImGui::Checkbox("Color Alt Text Others", &m_isEnabledOthers);
        if (m_isEnabledOthers) {
            if (ImGui::ColorEdit4("Others", rgbaOthers, ImGuiColorEditFlags_::ImGuiColorEditFlags_DisplayHex)) {
                u_int r = (u_int)(255 * rgbaOthers[0]);
                u_int g = (u_int)(255 * rgbaOthers[1]);
                u_int b = (u_int)(255 * rgbaOthers[2]);
                u_int a = (u_int)(255 * rgbaOthers[3]);
                argbValOthers = (a << 24) + (r << 16) + (g << 8) + b;
                reapply = true;
            }
        }
        ImGui::Checkbox("Color Alt Text Self", &m_isEnabledSelf);
        if (m_isEnabledSelf) {
            if (ImGui::ColorEdit4("Self", rgbaSelf, ImGuiColorEditFlags_::ImGuiColorEditFlags_DisplayHex)) {
                u_int r = (u_int)(255 * rgbaSelf[0]);
                u_int g = (u_int)(255 * rgbaSelf[1]);
                u_int b = (u_int)(255 * rgbaSelf[2]);
                u_int a = (u_int)(255 * rgbaSelf[3]);
                argbValSelf = (a << 24) + (r << 16) + (g << 8) + b;
                reapply = true;
            }
        }
        if (reapply) {
            apply();
        }
    }

    void ColorAltText::onConfigLoad(const Config& cfg) {
        m_isEnabledSelf = cfg.get<bool>("ColorAltTextSelf.Enabled").value_or(false);
        argbValSelf = cfg.get<unsigned int>("ColorAltTextSelf.Color").value_or(0xFFFFFFFF);
        rgbaSelf[0] = ((argbValSelf >> 16) & 0xFF) / 255.0f; //r
        rgbaSelf[1] = ((argbValSelf >> 8) & 0xFF) / 255.0f; //g
        rgbaSelf[2] = (argbValSelf & 0xFF) / 255.0f; //b
        rgbaSelf[3] = ((argbValSelf >> 24) & 0xFF) / 255.0f; //a

        m_isEnabledOthers = cfg.get<bool>("ColorAltTextOthers.Enabled").value_or(false);
        argbValOthers = cfg.get<unsigned int>("ColorAltTextOthers.Color").value_or(0xFFFFFFFF);
        rgbaOthers[0] = ((argbValOthers >> 16) & 0xFF) / 255.0f; //r
        rgbaOthers[1] = ((argbValOthers >> 8) & 0xFF) / 255.0f; //g
        rgbaOthers[2] = (argbValOthers & 0xFF) / 255.0f; //b
        rgbaOthers[3] = ((argbValOthers >> 24) & 0xFF) / 255.0f; //a

        if (m_isEnabledSelf || m_isEnabledOthers) {
            apply();
        }
    }

    void ColorAltText::onConfigSave(Config& cfg) {
        cfg.set<bool>("ColorAltTextOthers.Enabled", m_isEnabledOthers);
        cfg.set<unsigned int>("ColorAltTextOthers.Color", argbValOthers);

        cfg.set<bool>("ColorAltTextSelf.Enabled", m_isEnabledSelf);
        cfg.set<unsigned int>("ColorAltTextSelf.Color", argbValSelf);
    }

    void ColorAltText::apply() {
        if (m_patchSelfText.address == 0 || m_patchOthersText.address == 0) {
            return;
        }

        log("Toggling ColorAltText...");

        if (m_isEnabledSelf) {
            int16_t a = (argbValSelf >> 24) & 0xFF;
            int16_t r = (argbValSelf >> 16) & 0xFF;
            int16_t g = (argbValSelf >> 8) & 0xFF;
            int16_t b = (argbValSelf) & 0xFF;

            m_patchSelfText.bytes = { b, g, r, a };
            m_patchSelfOutline.bytes = { b, g, r, (int16_t)kOutlineAlpha };
            patch(m_patchSelfText);
            patch(m_patchSelfOutline);
        }
        else {
            undoPatch(m_patchSelfText);
            undoPatch(m_patchSelfOutline);
        }

        if (m_isEnabledOthers) {
            int16_t a = (argbValOthers >> 24) & 0xFF;
            int16_t r = (argbValOthers >> 16) & 0xFF;
            int16_t g = (argbValOthers >> 8) & 0xFF;
            int16_t b = (argbValOthers) & 0xFF;

            m_patchOthersText.bytes = { b, g, r, a };
            m_patchOthersOutline.bytes = { b, g, r, (int16_t)kOutlineAlpha };
            patch(m_patchOthersText);
            patch(m_patchOthersOutline);
        }
        else {
            undoPatch(m_patchOthersText);
            undoPatch(m_patchOthersOutline);
        }
    }
}

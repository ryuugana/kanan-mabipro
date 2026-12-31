#include <imgui.h>

#include <Scan.hpp>

#include "Log.hpp"
#include "FontStyle.hpp"

using namespace std;

namespace kanan {
    // Finds PATTERN in MODULE and adds a patch that NOPs the two-byte jump at OFFSET into it.
    static bool addJumpRemoval(vector<Patch>& patches, const char* module, const char* pattern, uintptr_t offset) {
        auto address = scan(module, pattern);

        if (!address) {
            log("[FontStyle] Failed to find %s in %s", pattern, module);
            return false;
        }

        Patch p{};

        p.address = *address + offset;
        p.bytes = { 0x90, 0x90 };
        patches.emplace_back(p);

        return true;
    }

    FontStyle::FontStyle()
        : PatchMod{ "Font Style", "" },
        m_trueTypePatches{},
        m_bitmapPatches{},
        m_style{ DEFAULT }
    {
        // 700.2 x64 re-anchors (all verified: 1 hit each in the 700.2 DLLs). The patch sites and
        // offsets are unchanged in shape - each new pattern's OFFSET is the 2-byte conditional jump
        // that the patch NOPs. In the x64 build the bitmap check's sense is inverted (the compilers
        // test `flag == 1` and jne over the bitmap branch), so the NOP still falls into the bitmap
        // (CompileSmallFont) path exactly like the old `je` did.

        // TrueType: skip the check that only allows it for some client languages
        // (Pleione _ChangeTextOption: 83 F8 01 75 ? = cmp eax,1 ; jne). Hit at Pleione+0x10B969,
        // jcc at +3 (0x18010b96c: 75 2A -> 90 90).
        auto isTrueTypeFound = addJumpRemoval(m_trueTypePatches, "Pleione.dll", "83 F8 01 75 ? 80 7E 74 01 75 ?", 3);

        // Bitmap: the three places the renderer picks between vector and bitmap fonts
        // (Renderer2 CDefaultCompiler::Compile, CDefaultTagCompiler::Compile, CHTMLCompiler::Compile).
        // Hits at 0x18006ceef (+4), 0x18006d2d3 (+3), 0x180070b66 (+7).
        auto isBitmapFound = addJumpRemoval(m_bitmapPatches, "Renderer2.dll", "80 7B 74 01 75 ? 48 89 F1 48 89 FA E8", 4) &&
            addJumpRemoval(m_bitmapPatches, "Renderer2.dll", "80 F9 01 75 ? 48 89 F1 89 C2 41 89 D8 4C 8D 4D ? E8", 3) &&
            addJumpRemoval(m_bitmapPatches, "Renderer2.dll", "80 BE 8C 00 00 00 01 75 ? 48 89 F1 89 C2 45 89 F8 E8", 7);

        if (!isTrueTypeFound) {
            m_trueTypePatches.clear();
        }

        if (!isBitmapFound) {
            m_bitmapPatches.clear();
        }
    }

    void FontStyle::onPatchUI() {
        if (m_trueTypePatches.empty() && m_bitmapPatches.empty()) {
            return;
        }

        if (ImGui::Combo("Font Style", &m_style, "Game default\0TrueType fonts\0Bitmap fonts\0\0")) {
            apply();
        }

        if (ImGui::IsItemHovered()) {
            ImGui::SetTooltip("TrueType fonts: uses the TrueType text settings whatever the client's language (needed "
                "for Modify Font Size).\nBitmap fonts: draws interface text with bitmap fonts, which can stop lag when "
                "opening windows.\nThe two don't work together, so only one can be chosen.");
        }
    }

    void FontStyle::onConfigLoad(const Config& cfg) {
        m_style = cfg.get<int>("FontStyle.Choice").value_or(DEFAULT);

        if (m_style < DEFAULT || m_style >= STYLE_COUNT) {
            m_style = DEFAULT;
        }

        if (m_style != DEFAULT) {
            apply();
        }
    }

    void FontStyle::onConfigSave(Config& cfg) {
        cfg.set<int>("FontStyle.Choice", m_style);
    }

    void FontStyle::apply() {
        log("[FontStyle] Applying choice %d", m_style);

        for (auto& p : m_trueTypePatches) {
            m_style == TRUETYPE ? patch(p) : undoPatch(p);
        }

        for (auto& p : m_bitmapPatches) {
            m_style == BITMAP ? patch(p) : undoPatch(p);
        }
    }
}

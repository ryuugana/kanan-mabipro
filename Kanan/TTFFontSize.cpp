// TODO(x64): TTF Font Size is not ported to the 700.2 (x64) client yet.
//
// The old code was written for the monolithic x86 client.exe and its three byte patterns
//   "C7 86 C4 00 00 00 0B 00 00 00 C7"                              (default font size 11, struct +0xC4)
//   "E8 ? ? ? ? 56 53 8D 8D ? ? ? ? E8 ? ? ? ? 8B F0"                (NPC text caller, redirected)
//   "8B 01 8B 40 08 48 83 F8 07 77 19"                               (called mid-function by it)
// match nothing in the 700.2 binaries (nor in the 606.1 ones - the client.exe has been a ~310
// function stub for a while, and the TTF text code lives in Pleione.dll / Renderer2.dll now).
// It also depended on a hand-assembled x86 copy of the NPC text function (0x55 0x8B 0xEC ...) with
// absolute operands patched into it, which cannot exist on x64.
//
// Leads for whoever picks this up (see G8.md):
//   - Pleione.dll strings: "useOneTrueTypeFont" (0x18088FA1E), "truetypetext" (0x180911038),
//     "data/gfx/font/korean.ttf" (0x180869E50), text_option::truetype
//   - Renderer2.dll: PLR_2DTextIntermediateTrueType.cpp, "rs_text_truetype", textintm_truetype
//   - the only "mov dword [reg+164h], 0Bh" defaults in Pleione 0x1805B7C21 / 0x1805BADFA are
//     candidates for the old [esi+0xC4] = 0Bh, but unconfirmed and with no 0Fh twin.
// Until then the mod shows as unavailable and changes nothing.

#include <imgui.h>

#include "Log.hpp"
#include "TTFFontSize.hpp"

using namespace std;

namespace kanan {
	TTFFontSize::TTFFontSize()
		: PatchMod{ "TTF Font Size", "" },
		m_choice{ 0 },
		m_patch{},
		m_originalByte{},
		foundNPCFix{ false },
		code_address{ nullptr }
	{
		// TODO(x64): no anchor found in the 700.2 client - see the note at the top of this file.
		log("[TTF Font Size] Not available for the 700.2 (x64) client (not ported yet).");
	}

	bool TTFFontSize::applyNPCFix(bool npcFixEnable) {
		// TODO(x64): the x86 NPC text function copy this redirected to no longer exists; nothing to do.
		(void)npcFixEnable;
		return false;
	}

	void TTFFontSize::onPatchUI() {
		if (m_patch.address == 0) {
			return;
		}

		ImGui::Text("TTF Original Font Size: %d", m_originalByte);
		if (ImGui::InputInt("TTF Font Size", &m_choice)) {
			if (m_choice < 0) {
				m_choice = 0;
			}
			else if (m_choice > 255) {
				m_choice = 255;
			}
			apply();
		}
	}

	void TTFFontSize::onConfigLoad(const Config& cfg) {
		m_choice = cfg.get<int>("TTFFontSize.Choice").value_or(0);

		if (m_choice != 0) {
			apply();
		}
		else {
			m_choice = m_originalByte;
		}
	}

	void TTFFontSize::onConfigSave(Config& cfg) {
		cfg.set<int>("TTFFontSize.Choice", m_choice);
	}

	void TTFFontSize::apply() {
		// TODO(x64): m_patch.address is never set (no anchor in 700.2); nothing to patch.
		if (m_patch.address == 0) {
			return;
		}
	}
}

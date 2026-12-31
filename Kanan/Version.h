#pragma once

namespace kanan {
    const int version = 202612310;
	// Matches the release date
    // The last digit is the revision of that release, e.g. 202612290 is the first revision of the 2026-12-29 release.

    // The MabiPro client release this build was updated for: the "release" in the game's
    // .mabipro/installed.json, e.g. "604.0". Bump it when the mods are re-checked against a
    // new MabiPro client; Kanan warns at startup when the installed release is different.
    const char* const mabiProRelease = "606.1";
}

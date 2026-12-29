#pragma once

namespace kanan {
    const int version = 20261229;
    // Matches the release date

    // The MabiPro client release this build was updated for: the "release" in the game's
    // .mabipro/installed.json, e.g. "604.0". Bump it when the mods are re-checked against a
    // new MabiPro client; Kanan warns at startup when the installed release is different.
    const char* const mabiProRelease = "604.0";
}

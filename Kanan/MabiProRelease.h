#pragma once

namespace kanan {
    // The MabiPro client release this build was updated for: the "release" in the game's
    // .mabipro/installed.json, e.g. "700.2". Bump it when the mods are re-checked against a
    // new MabiPro client; Kanan warns at startup when the installed release is different.
    //
    // Kept out of Version.h: the CI workflow treats a Kanan/Version.h change as a Kanan
    // release (it bumps the version there), so bumping this must not touch that file.
    const char* const mabiProRelease = "700.2";
}

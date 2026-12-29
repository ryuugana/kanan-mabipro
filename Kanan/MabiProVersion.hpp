#pragma once

#include <string>

namespace kanan {
    // The MabiPro client release ("release" in <gameFolder>/.mabipro/installed.json, e.g. "604.0"),
    // or an empty string when it can't be read.
    std::string getMabiProRelease(const std::string& gameFolder);

    // Compares the installed MabiPro client release with the one this build was last updated for
    // (kanan::mabiProRelease). When they differ it logs the mismatch and warns with a popup before
    // Kanan starts, since the mods may not work until Kanan is updated for the new client. The
    // warning can be ignored for the release it is about (MabiProVersion.IgnoredRelease in the
    // config); a newer client release warns again.
    void checkMabiProVersion(const std::string& gameFolder);
}

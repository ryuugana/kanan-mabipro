#pragma once

#include "PatchMod.hpp"

namespace kanan {
    // Shows character, guild and item names from much farther away, without fading them out.
    // Ported from AstralWorld's Display Names Far (Pleione.dll). A plain toggle: the base PatchMod
    // handles the UI, config ("DisplayNamesFromFar.Enabled") and undo. C++ because the 700.2 (x64)
    // client loads its name-range constants RIP-relative, so the patches rewrite the disp32 of each
    // gate to Pleione's own 30000.0f instead of an address inside Kanan.
    class DisplayNamesFar : public PatchMod {
    public:
        DisplayNamesFar();
    };
}

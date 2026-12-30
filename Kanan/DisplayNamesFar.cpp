#include "Log.hpp"
#include "DisplayNamesFar.hpp"

using namespace std;

namespace kanan {
    // Name display distance used instead of the game's 3000 (same value as AstralWorld).
    static const float g_nameVisionRange{ 30000.0f };

    DisplayNamesFar::DisplayNamesFar()
        : PatchMod{ "Display Names From Far", "Shows character, guild and item names from much farther away, without fading." }
    {
        // FLD dword ptr [&g_nameVisionRange] in place of FLD dword ptr [3000.0].
        auto range = (uintptr_t)&g_nameVisionRange;
        vector<int16_t> fldRange{
            -1, -1,
            (int16_t)(range & 0xFF), (int16_t)((range >> 8) & 0xFF),
            (int16_t)((range >> 16) & 0xFF), (int16_t)((range >> 24) & 0xFF)
        };

        // Vision range 1
        addPatch("Pleione.dll", "D9 05 ? ? ? ? D8 5B 54 DF E0 F6 C4 41 0F 85 ? ? ? ? D9 EE D8 5B 14", 0, fldRange);
        // Vision range 2
        addPatch("Pleione.dll", "D9 05 ? ? ? ? D8 9E F8 00 00 00 DF E0 F6 C4 41 0F 85 ? ? ? ? 8B 8E E0 00 00 00 57 6A 01 8D 45 D4", 0, fldRange);
        // Vision range (guild, 605.0: the clamp now calls the shared helper 0x6396CE1A)
        addPatch("Pleione.dll", "D9 05 ? ? ? ? D8 5D 14 DF E0 F6 C4 41 0F 85 ? ? ? ? D9 45 14 51 D9 1C 24 E8", 0, fldRange);

        // Vision range (item): JE -> JMP
        addPatch("Pleione.dll", "74 15 A1 ? ? ? ? 8B 48 1C E8 ? ? ? ? 84", 0, { 0xEB });

        // Name fading (605.0): the compiler outlined the fade clamp into one shared helper
        // (0x6396CE1A: 1500.0 > x ? 1.0 : (3000.0 - x) / 1500.0, called by seven sites).
        // Its 1500.0 load is swapped for g_nameVisionRange there once, covering every caller:
        addPatch("Pleione.dll",
            "D9 05 ? ? ? ? D8 5D 08 DF E0 F6 C4 41 75 04 D9 E8 5D C3 D9 45 08 DC 2D ? ? ? ? DC 35 ? ? ? ? D9 5D 08",
            0, fldRange);

        // Name fading: JP -> JMP (the callers that still test the clamp result)
        // Props
        addPatch("Pleione.dll", "7A 2A D9 46 40 51 D9 1C 24 E8 ? ? ? ?", 0, { 0xEB });
        // (AstralWorld: "I forgot")
        addPatch("Pleione.dll", "7A 34 D9 86 F8 00 00 00 51 D9 1C 24 E8 ? ? ? ?", 0, { 0xEB });
        // Player name
        addPatch("Pleione.dll", "7A 43 D9 86 F8 00 00 00 51 D9 1C 24 E8 ? ? ? ?", 0, { 0xEB });
        // Item name (JNE -> JMP)
        addPatch("Pleione.dll", "75 24 D9 46 40 51 D9 1C 24 E8 ? ? ? ?", 0, { 0xEB });
    }
}

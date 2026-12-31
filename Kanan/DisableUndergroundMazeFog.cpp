#include <cstdint>

#include <Scan.hpp>

#include "Log.hpp"
#include "DisableUndergroundMazeFog.hpp"

namespace kanan {
    //
    // Underground maze fog (Pleione.dll).
    //
    // Maps that minimapinfo.xml gives EnableFog="true" (the mazes of undergroundmaze.xml among
    // them) keep a bitset of the cells the player has explored. The map view's fog refresh walks
    // the rect it's redrawing and, for each map cell (pixel = dword, alpha in the top byte):
    //
    //   bit set     -> pixel |= 0xFF000000                      (explored: drawn bright)
    //   bit clear   -> if CUndergroundMazeDescMgr::IsMazeRegion(mapId) and the world fog flag is 0:
    //                  pixel &= 0x00FFFFFF                       (alpha 0: stays black)
    //                 else
    //                  pixel &= 0xBFFFFFFF                       (the game's own dimmer, alpha 0xBF)
    //
    // The cells the player has walked are the trail: they are drawn bright, everything else is
    // simply left out of the map. Making the unexplored pixels dim instead of transparent keeps
    // that trail (explored stays at alpha FFh) while the whole map becomes visible.
    //
    // 700.2 (x64, Pleione.dll): the old x86 code did `MOV byte ptr [ebx+3], 0`; the x64 compiler
    // turned the same store into a mask, `mov ecx, 0x00FFFFFF; and eax, ecx`. The patch changes the
    // imm32 to 0xC0FFFFFF so the unexplored pixel keeps alpha 0xC0 (0xFF & 0xC0) instead of 0.
    //
    // Pattern (1-of-1 at 0x18028C198, inside FUN_18028c036, 471 bytes):
    //   80 B8 14 01 00 00 00   cmp byte ptr [rax+0x114], 0   ; CWorld fog flag (old +0x0A4)
    //   74 ?                   je ...
    //   42 8B 44 BD 00         mov eax, [rbp+r15*4]          ; pixel
    //   B9 FF FF FF BF         mov ecx, 0xBFFFFFFF           ; dimmer mask
    //   EB ?                   jmp store
    //   42 8B 44 BD 00         mov eax, [rbp+r15*4]
    //   B9 FF FF FF 00         mov ecx, 0x00FFFFFF           ; <- alpha 0 (patch byte at +0x1E)
    //   21 C8                  and eax, ecx
    //   42 89 44 BD 00         mov [rbp+r15*4], eax
    static constexpr auto g_fogPattern =
        "80 B8 14 01 00 00 00 74 ? 42 8B 44 BD 00 B9 FF FF FF BF EB ? "
        "42 8B 44 BD 00 B9 FF FF FF 00 21 C8 42 89 44 BD 00";  // 606.1 x86: 80 B8 ? ? ? ? 00 75 ? C6 43 ? 00 EB ?

    // From the start of the pattern to the top byte of the alpha mask immediate (the 00 in B9 FF FF FF 00).
    static constexpr auto g_alphaOffset = 0x1E;  // 606.1 x86: 0x0C

    // How visible the map is where the player hasn't been, out of 255. The game's own dimmer
    // branch just below this one leaves 0BFh, so this sits at the same kind of level: the map
    // reads as unexplored next to the FFh trail, rather than being gone.
    static constexpr int16_t g_unexploredAlpha = 0xC0;

    DisableUndergroundMazeFog::DisableUndergroundMazeFog()
        : PatchMod{ "Disable Underground Maze Fog",
        "Shows the whole map in the underground mazes, keeping the trail of where you have been." }
    {
        auto address = scan("Pleione.dll", g_fogPattern);

        if (!address) {
            log("[DisableUndergroundMazeFog] Failed to find the map fog code.");
            return;
        }

        auto alpha = *address + g_alphaOffset;

        if (*(uint8_t*)alpha != 0x00) {
            log("[DisableUndergroundMazeFog] The code at %p isn't the one expected, not patching.", (void*)alpha);
            return;
        }

        log("[DisableUndergroundMazeFog] Found the map fog code at %p (alpha mask %p)", (void*)*address, (void*)alpha);

        Patch patch{};

        patch.address = alpha;
        patch.bytes = { g_unexploredAlpha }; // alpha 0 -> dim, instead of leaving the pixel out

        m_patches.emplace_back(patch);
    }
}

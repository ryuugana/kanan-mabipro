#include <cstdint>
#include <cstring>

#include <Windows.h>

#include <Scan.hpp>

#include "Log.hpp"
#include "DisplayNamesFar.hpp"

using namespace std;

namespace kanan {
    namespace {
        // 700.2 (x64) Pleione.dll keeps 30000.0f in .rdata already (RVA 0x864278, used by the
        // camera code), while the name-range gates and fade clamps load 3000.0f (RVA 0x86C428) /
        // 1500.0f (RVA 0x8659E0) with `movss xmm,[rip+disp32]` / `cmpltss xmm,[rip+disp32]`.
        // Retargeting the disp32 to Pleione's own 30000.0f raises the range in place: a 4-byte data
        // patch, and the displacement stays correct wherever the module is loaded (both the patched
        // instruction and the constant move together). Do NOT patch the 3000/1500 constants
        // themselves, they are shared with non-name code.
        //
        // 700.2 had 30000.0f at Pleione RVA 0x864278. In 701.1 that RVA is not a float any more
        // (0x00d16d7e = 1.9e-38): the gates patched to point there compared against garbage,
        // `if (3000.0f <= distance) return;` became "always return" and every character, NPC and
        // guild name was hidden. Find the constant instead of assuming its RVA: it is the
        // 30000.0f dword in .rdata (0x86D2A8 in 701.1; another copy sits inside .text).
        uintptr_t findFarRangeConstant(uintptr_t pleione) {
            const auto dos = (const IMAGE_DOS_HEADER*)pleione;

            if (dos->e_magic != IMAGE_DOS_SIGNATURE) {
                return 0;
            }

            const auto nt = (const IMAGE_NT_HEADERS*)(pleione + dos->e_lfanew);

            if (nt->Signature != IMAGE_NT_SIGNATURE) {
                return 0;
            }

            constexpr uint32_t farRangeBits = 0x46EA6000; // 30000.0f

            auto sections = IMAGE_FIRST_SECTION(nt);

            for (WORD i = 0; i < nt->FileHeader.NumberOfSections; ++i) {
                const auto& section = sections[i];

                if (strncmp((const char*)section.Name, ".rdata", 8) != 0) {
                    continue;
                }

                const auto begin = pleione + section.VirtualAddress;
                const auto size = section.Misc.VirtualSize;

                for (size_t off = 0; off + 4 <= size; ++off) {
                    if (*(const uint32_t*)(begin + off) == farRangeBits) {
                        return begin + off;
                    }
                }
            }

            return 0;
        }
    }

    DisplayNamesFar::DisplayNamesFar()
        : PatchMod{ "Display Names From Far", "Shows character, guild and item names from much farther away, without fading." }
    {
        auto pleione = (uintptr_t)GetModuleHandleA("Pleione.dll");

        if (pleione == 0) {
            log("[DisplayNamesFar] Pleione.dll is not loaded.");
            m_hasFailingPatch = true;
            return;
        }

        auto farRange = findFarRangeConstant(pleione);

        if (farRange == 0) {
            log("[DisplayNamesFar] Could not find the 30000.0f constant in Pleione.dll");
            m_hasFailingPatch = true;
            return;
        }

        log("[DisplayNamesFar] 30000.0f constant at %p", (void*)farRange);

        // A range gate / fade clamp: the pattern starts at the instruction whose displacement is
        // the float operand (offset 4). The disp32 is relative to the END of the instruction:
        // `movss xmm,[rip+disp32]` (F3 0F 10 05) ends at hit + 8, but the fade clamps are
        // `cmpltss xmm,[rip+disp32],imm8` (F3 0F C2 3D ... 01) - the predicate byte after the
        // displacement pushes the end to hit + 9. Using hit + 8 for those pointed the clamp one
        // byte into 30000.0f (0x0046EA60 = 6.5e-39): `dist < 6.5e-39` was never true, the clamp
        // never forced full alpha, and the guild name above a player's head kept fading with
        // distance while the (JMP-patched) character name stayed.
        auto addRangeGate = [&](const char* pattern) {
            auto hit = scan("Pleione.dll", pattern);

            if (!hit) {
                log("[DisplayNamesFar] Failed to find a vision range site %s", pattern);
                m_hasFailingPatch = true;
                return;
            }

            const auto opcode = (const uint8_t*)*hit;
            const bool isCmpss = opcode[0] == 0xF3 && opcode[1] == 0x0F && opcode[2] == 0xC2;
            const auto instructionEnd = *hit + (isCmpss ? 9 : 8);

            auto disp = (int32_t)(farRange - instructionEnd);

            Patch patch{};

            patch.address = *hit + 4;
            patch.bytes = {
                (int16_t)(disp & 0xFF),
                (int16_t)((disp >> 8) & 0xFF),
                (int16_t)((disp >> 16) & 0xFF),
                (int16_t)((disp >> 24) & 0xFF)
            };

            log("[DisplayNamesFar] Vision range site %p -> 30000.0f", (void*)*hit);

            m_patches.emplace_back(patch);
        };

        // Vision range gates: `if (3000.0f <= distance) return;` -> 30000.0f.
        //   CCharacterSticker::PreRender (FUN_180047470)    old x86 vr1 (0x6382F38A)
        addRangeGate("F3 0F 10 05 ? ? ? ? 0F 2E 46 68 76 41 F3 0F 10 46 20 0F 57 C9 0F 2E C1 76 34");
        //   name render, senmag/astral path (FUN_1805b7d5e) old x86 vr2 (0x63B64D5D)
        addRangeGate("F3 0F 10 05 ? ? ? ? 0F 2E 86 54 01 00 00 0F 86 ? ? ? ? 48 8B 1D ? ? ? ? 48 8B 8E 30 01 00 00");
        //   guild plate (FUN_18078f102)                     old x86 vr3 (0x63C685D9)
        addRangeGate("F3 0F 10 05 ? ? ? ? 0F 2E C7 0F 96 C2 08 C2 0F 85 ? ? ? ? 0F 57 C0 F3 0F 5A C7 F2 0F 10 0D ? ? ? ? F2 0F 5C C8 F2 0F 5E 0D ? ? ? ? 0F 57 C0 F2 0F 5A C1 F3 0F C2 3D ? ? ? ? 01 F3 0F 10 0D ? ? ? ? 0F 54 CF 0F 55 F8 0F 56 F9 44 8B 7E 18");
        //   item plate (FUN_180659f3a, CItemSticker::PreRender)  - 700.2: the old mod left this gate at 3000
        addRangeGate("F3 0F 10 05 ? ? ? ? 0F 2E C6 77 14 48 8B 05 ? ? ? ? 48 8B 48 38 E8");
        //   prop plate (CPropSticker::PreRender, FUN_18024e144) - the ALT block (and the plates) sit inside this gate
        addRangeGate("F3 0F 10 05 ? ? ? ? 0F 2E C6 0F 86 ? ? ? ? 48 8B 0D");
        //   player plate (FUN_1805b7244)                    - 700.2: the old mod left this gate at 3000
        addRangeGate("F3 0F 10 05 ? ? ? ? 0F 2E 86 54 01 00 00 0F 86 ? ? ? ? 48 8B 3D ? ? ? ? 48 8B 8E 30 01 00 00");
        //   name render, second path (FUN_1805b66f8, old FUN_63b627d8) - 700.2: left at 3000 by the old mod
        addRangeGate("F3 0F 10 05 ? ? ? ? 0F 2E C7 0F 96 C2 08 C2 0F 85 ? ? ? ? 0F 57 C0 F3 0F 5A C7 F2 0F 10 0D ? ? ? ? F2 0F 5C C8 F2 0F 5E 0D ? ? ? ? 0F 57 C0 F2 0F 5A C1 F3 0F C2 3D ? ? ? ? 01 F3 0F 10 0D ? ? ? ? 0F 54 CF 0F 55 F8 0F 56 F9 FF 15");

        // Name fading clamp thresholds (`alpha = dist < 1500.0f ? 1.0 : ...`): the compiler inlined
        // the old shared helper (FUN_63969eeb) into every name render function, so the 1500.0f
        // compare of the two branchless clamps is raised to 30000.0f here (cmpltss xmm,[1500.0f]).
        //   guild plate (FUN_18078f102)
        addRangeGate("F3 0F C2 3D ? ? ? ? 01 F3 0F 10 0D ? ? ? ? 0F 54 CF 0F 55 F8 0F 56 F9 44 8B 7E 18");
        //   name render (FUN_1805b66f8)
        addRangeGate("F3 0F C2 3D ? ? ? ? 01 F3 0F 10 0D ? ? ? ? 0F 54 CF 0F 55 F8 0F 56 F9 FF 15");

        // Name fading: Jcc -> JMP so the fade block is skipped and the colour keeps its pre-set
        // full alpha (the x64 form of the old x86 JP->JMP / JNZ->JMP patches).
        // Props (CPropSticker::Render, FUN_18024ae16)            jbe at +7
        addPatch("Pleione.dll", "0F 2E 05 ? ? ? ? 76 55 0F 57 C9 F3 0F 5A C8 F2 0F 10 15 ? ? ? ? F2 0F 5C D1", 7, { 0xEB });
        // Fade caller (FUN_180323c16, old FUN_639e8935)          jbe at +7
        addPatch("Pleione.dll", "0F 2E 05 ? ? ? ? 76 58 0F 57 C9 F3 0F 5A C8 F2 0F 10 15 ? ? ? ? F2 0F 5C D1", 7, { 0xEB });
        // Player name (FUN_1805b7244, old FUN_63b646fe)         jb at +7
        addPatch("Pleione.dll", "0F 2E 35 ? ? ? ? 72 69 81 CF 00 00 00 FF 0F 57 C0 F3 0F 5A C6 F2 0F 10 0D", 7, { 0xEB });
        // Astral (FUN_1805b7d5e, old FUN_63b64cd4)              jb at +7
        addPatch("Pleione.dll", "0F 2E 35 ? ? ? ? 72 56 0F 57 C0 F3 0F 5A C6 F2 0F 10 0D ? ? ? ? F2 0F 5C C8", 7, { 0xEB });
        // Item name (CItemSticker::Render FUN_1806598f4)        jne at +0xD
        addPatch("Pleione.dll", "E8 ? ? ? ? 41 BD FF FF FF FF 84 C0 75 5D F3 0F 10 46 58 0F 57 C9 F3 0F 5A C8 F2 0F 10 15 ? ? ? ? F2 0F 5C D1", 0xD, { 0xEB });

        // NOTE: there used to be an "item plate visibility" JE -> JMP patch on `48 83 7E 68 00 74
        // 7D ...` here. That je is not a range gate: it skips the ALT-key block of
        // CItemSticker::PreRender (`mov dl, 0x38; call GetKeyState` = DIK_LMENU) and adds the item's
        // CCatchBox (+0x68) to the ALT-name render list. Making it an unconditional jump turned
        // every item name plate invisible while ALT was held. The real item range gate is the
        // 3000.0f site already raised above (RVA 0x660080, `F3 0F 10 05 ... 0F 2E C6 77 14`).
    }
}

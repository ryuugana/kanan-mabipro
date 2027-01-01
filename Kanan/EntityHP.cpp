#include <cfloat>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include <Windows.h>

#include <imgui.h>

#include <Scan.hpp>

#include "Log.hpp"
#include "CharacterHook.hpp"
#include "EntityHP.hpp"
#include "KCharacter.hpp"
#include "Kanan.hpp"
#include "UIScale.hpp"

using namespace std;

namespace kanan {
    // 700.2 (x64) client layout (Pleione.dll / Standard.dll / Mint.dll) - every offset below is
    // re-derived for the 700.2 binaries (606.1 x86 values in the comments):
    //   pleione::CCharacterSticker (vtable 0x18086C438, hierarchy CCharacterSticker : CSticker):
    //     fields derived from its ctor FUN_180045B10, its PreRender FUN_180047470 and its Render
    //     (vtable slot 1) FUN_180046778, which is the successor of the x86 CCharacterSticker::Render
    //     0x6382FC74: enabled 0xA5 -> 0xF9, layer 0x10 -> 0x1C, depth 0x14 -> 0x20, distance
    //     0x54 -> 0x68, screen x 0x58 -> 0x6C, screen y 0x5A -> 0x6E (tag corners 0x5C/0x5E -> 0x70/
    //     0x72, 0x60 -> 0x74), balloon 0x64 -> 0x78 (CBalloon*, allocated in the ctor), character
    //     0x30 -> 0x40, objectId 0x28 -> 0x38.
    //   pleione::CCharacter (vtable 0x18089E538, hierarchy CCharacter : core::ICharacter :
    //     core::CDynamicObject : mint::CObject : mint::CNative):
    //     render entry (CAppearance_Human*) 0x198 -> 0x2C8; 0x2D0 is the equipment, 0xA8 the
    //     IParameter*, 0x268 the IDemiGodComponent*.
    //   CAppearance_Human (vtable 0x1808AB628): CCharacterSticker* at +0x18 (was 0x0C).
    //   See the windowOffsets / balloonOffsets notes for CWindowMgr / CWindow / CBalloon.
    namespace offsets {
        // mint::CObject::m_objectId (Mint.dll export ?GetObjectId@CObject@mint@@QEBA_KXZ =
        // 0x18000C606, `mov rax,[rcx+8]; mov rax,[rax]`: +0x08 is a POINTER to the u64 id; x86
        // had that pointer at +0x04).
        constexpr uintptr_t objectId = 0x08;        // 700.2: was 0x04
        // core::IDemiGodComponent* held by CCharacter (read as *(param_1 + 0x268) in
        // FUN_1802DF989 / FUN_1802DFE4E); x86 0x168.
        constexpr uintptr_t demiGod = 0x268;        // 700.2: was 0x168
        // IDemiGodComponent +0x10: the u64 "parent" id. Standard's IDemiGodComponent ctor
        // (0x180198BAC) zeroes it at +0x10 and its vtable slot 14 (0x70) setter (0x18019877C) is
        // `mov [rcx+0x10], rdx`. Same offset as x86.
        constexpr uintptr_t demiGodParent = 0x10;
        // CCharacter +0x2C8 -> CAppearance_Human* (FUN_18004D420: *(this + 0x2c8)).
        constexpr uintptr_t renderEntry = 0x2C8;    // 700.2: was 0x198
        // CAppearance_Human +0x18 -> CCharacterSticker* (FUN_18004D420 reads
        // *(*(this + 0x2c8) + 0x18) and passes it to a CCharacterSticker method; the
        // CCharacterSticker::ShowDamage stub 0x1803B5D42 is `mov rcx, [rcx+0x18]`).
        constexpr uintptr_t sticker = 0x18;         // 700.2: was 0x0C
        // Layer float: CCharacterSticker::Render (FUN_180046778) computes
        // *(float *)(this + 0x1c) + DAT_18086c400 (2.5e-5) / + DAT_18086c404 (5e-5) for its text
        // draws, the same role as x86 *(float *)(this + 0x10) + _DAT_63dacb28 in 0x6382FC74.
        constexpr uintptr_t stickerLayer = 0x1C;    // 700.2: was 0x10
        constexpr uintptr_t stickerDepth = 0x20;    // 700.2: was 0x14
        constexpr uintptr_t stickerDistance = 0x68; // 700.2: was 0x54 (compared against 3000.0f in FUN_180047470)
        constexpr uintptr_t stickerScreenX = 0x6C;  // 700.2: was 0x58
        constexpr uintptr_t stickerScreenY = 0x6E;  // 700.2: was 0x5A
        // CBalloon*: allocated (0x1d8 bytes) and constructed in CCharacterSticker's ctor
        // FUN_180045B10 (local_30[0xf] -> +0x78) and positioned in FUN_180047470.
        constexpr uintptr_t stickerBalloon = 0x78;  // 700.2: was 0x64
        constexpr uintptr_t stickerEnabled = 0xF9;  // 700.2: was 0xA5
        // Byte offset of the IParameter getter in CCharacter's vtable: slot 14 (0x70). The slot is
        // the 0x180127450 stub `mov rax, [rcx+0xa8]` (the CCharacter::parameter field), and the
        // game resolves an ICharacter's parameter everywhere as
        // `(IParameterBase2 *)(**(code **)(*(longlong *)this + 0x70))(this)` (e.g. FUN_18004D420,
        // FUN_18000995E, FUN_18006EB8E, FUN_1800AA2C4). x86 was 0x50.
        constexpr uintptr_t getParameter = 0x70;    // 700.2: was 0x50
    }

    // x64 member ABI: this in rcx (no __thiscall on x64; __fastcall is equivalent there).
    using GetFloat = float(__fastcall*)(uintptr_t object);
    using GetBool = bool(__fastcall*)(uintptr_t object);
    using GetPointer = uintptr_t(__fastcall*)(uintptr_t object);

    static GetFloat g_getLife{ nullptr };
    static GetFloat g_getLifeMax{ nullptr };
    static GetBool g_isNPC{ nullptr };

    // pleione::CWindowMgr - the interface window manager, used to hide HP labels behind open
    // windows the way the game hides name tags.
    // 700.2: esl::TSingleton<CWindowMgr>::GetInstance is no longer exported from Pleione.dll.
    // Its s_pInstanceBlock slot (a CWindowMgr*) is at Pleione+0xD40190 (VA 0x180D300C8, between the
    // exported CPleione 0x180D300A8 and CAccount 0x180D300C0 singleton slots); the name-tag code
    // passes *slot as `this` to the CWindowMgr text functions.
    static uintptr_t* g_windowMgrSlot{ nullptr };

    static uintptr_t getWindowMgr() {
        return g_windowMgrSlot != nullptr ? *g_windowMgrSlot : 0;
    }

    // Text drawing of the client's interface (pleione::CWindowMgr), the same calls its name tags
    // use: the text is drawn into the interface's 2D scene at the tag's layer, so windows cover
    // it the way they cover names.
    // 700.2: esl::CStringT<wchar_t> is a single pointer (8 bytes); MeasureString writes 8-byte
    // width/height (ulong), not 4-byte.
    using StringConstruct = void*(__fastcall*)(void* string, const wchar_t* text);
    using StringDestruct = void(__fastcall*)(void* string);
    using MeasureString = void(__fastcall*)(uintptr_t windowMgr, const void* string, uint64_t* width, uint64_t* height, uint32_t flags);
    using RenderString = void(__fastcall*)(uintptr_t windowMgr, const void* string, int32_t x, int32_t y, float layer,
        uint32_t color, uint32_t outlineColor, uint32_t outline, uint32_t unknown1, uint32_t unknown2, uintptr_t scene);

    static StringConstruct g_stringConstruct{ nullptr };
    static StringDestruct g_stringDestruct{ nullptr };
    static MeasureString g_measureString{ nullptr };
    static RenderString g_renderString{ nullptr };

    // 700.2 (x64) CWindowMgr / CWindow layout, re-derived from the 700.2 code:
    //   CWindowMgr (non-polymorphic, 0x5b8 bytes; ctor FUN_18010A43C, created by
    //   esl::TSingleton<CWindowMgr> in FUN_180112E76; its 2D scene is at +0x5A8, was 0x540):
    //     * +0x4E0 head of the doubly linked top-level window list, +0x4E8 tail. Verified in
    //       CWindowMgr::AddWindow FUN_18010AFE2 (inserts at +0x4E0 through window+0x120 /
    //       window+0x118) and in the list walkers FUN_180111322 / FUN_180112B60 / FUN_18010B3FC
    //       (`for (w = *(mgr+0x4e0); w; w = *(w+0x120))`).
    //   CWindow (vtable 0x18088D528, 75 virtuals; ctor FUN_180127A6C):
    //     * +0x118 previous / +0x120 next top-level window (was 0xD0 / 0xD4)
    //     * +0x0C id, assigned by CWindowMgr::SetIdAndAddToMap FUN_18011249E from the counter at
    //       CWindowMgr+0x520 (was window+0x08, counter at mgr+0x4D4); read by CWindow::GetId
    //       FUN_180135CBE and CWindowMgr::FindWindow (FUN_18010B1AE). +0x08 is the ctor's
    //       window-kind argument (was 0x04).
    //     * +0x68 x, +0x6A y, +0x6C width, +0x6E height: the word getters/setters in the
    //       CWindow vtable (slots 11/12 set x/y and w/h, slot 21 adds [rcx+0x68]/[rcx+0x6a] to a
    //       point = GetX/GetY, slot 69 copies [rcx+0x6c]/[rcx+0x6e] to a pair = GetWidth/
    //       GetHeight; old CWindow::GetX/GetY/GetWidth/GetHeight read 0x3C/0x3E/0x40/0x42).
    //     * +0x70..+0x76 pick-area rect (int16 x1, y1, x2, y2), initialised to 0x4000 by the ctor
    //       in both builds (was 0x44..0x4A).
    //     * +0x7C / +0x80 background gradient colours, written by CWindow vtable slot 14
    //       (FUN_1801282B4 `mov [rcx+0x7c], edx; mov [rcx+0x80], r8d`; was 0x50 / 0x54).
    //     * +0xC4 created flag / +0xC5 visible flag (ctor writes 0x10100 dword at +0xC4 - same
    //       pattern as the x86 ctor's 0x98=0, 0x99=1, 0x9A=1, 0x9B=0; `cmp byte [rcx+0xc5], 1`
    //       in the CWindow vtable IsVisible slots 17/53, and the sticker's Render FUN_180046778
    //       tests *(balloon + 0xc5); was 0x98 / 0x99).
    //     * +0xC8 base-panel image pointer (ctor zeroes the qword; was the dword at 0x9C).
    namespace windowOffsets {
        constexpr uintptr_t firstWindow = 0x4E0;  // CWindowMgr: first top-level window (was 0x4B4)
        constexpr uintptr_t nextWindow = 0x120;   // CWindow: next top-level window (was 0xD4)
        constexpr uintptr_t id = 0x0C;            // CWindow: id (diagnostics only) (was 0x08)
        constexpr uintptr_t rectX1 = 0x70;        // CWindow: pick-area rect x1, y1, x2, y2 (int16,
        constexpr uintptr_t rectY1 = 0x72;        //   the interface's layout pixels) (was 0x44..0x4A)
        constexpr uintptr_t rectX2 = 0x74;
        constexpr uintptr_t rectY2 = 0x76;
        constexpr uintptr_t color0 = 0x7C;        // CWindow: background gradient colors (0xAARRGGBB)
        constexpr uintptr_t color1 = 0x80;        //   (was 0x50 / 0x54)
        constexpr uintptr_t visible = 0xC5;       // CWindow::IsVisible (was 0x99)
        constexpr uintptr_t created = 0xC4;       // CWindow: set once the window is created (was 0x98)
        constexpr uintptr_t baseImage = 0xC8;     // CWindow: base-panel image pointer (0 if none) (was 0x9C, dword)
    }

    // Chat balloon (CBalloon : CBalloonBase : CWindow, vtable 0x18092D308, allocated 0x1D8 bytes
    // by CCharacterSticker's ctor FUN_180045B10). Its pick rect (+0x70) is never filled in, so its
    // place is read from its position and size instead (int16, the name tags' pixels): the CWindow
    // fields at +0x68 (x), +0x6A (y), +0x6C (width), +0x6E (height) - the GetX/GetY/GetWidth/
    // GetHeight fields of the 700.2 CWindow vtable (x86 read 0x3C / 0x3E / 0x40 / 0x42). Seen live
    // (606.1): over a name tag at x 429, a 61x28 balloon at x 427 and a 196x52 one at x 407 (the
    // balloon extends right from its tail at the bottom left), bottom 8 pixels above the tag.
    namespace balloonOffsets {
        constexpr uintptr_t left = 0x68;          // CBalloon: left edge (CWindow x)   was 0x3C
        constexpr uintptr_t top = 0x6A;           // CBalloon: top edge (CWindow y)    was 0x3E
        constexpr uintptr_t width = 0x6C;         // CWindow width                     was 0x40
        constexpr uintptr_t height = 0x6E;        // CWindow height                    was 0x42
        // CBalloon-specific 16-bit field zeroed by the CBalloon ctor FUN_1805B68B0 (diagnostics
        // only; x86 had the word at +0xF2).
        constexpr uintptr_t cbWord = 0x14E;

        // The speaker's name is drawn just above the balloon, outside its rect: about one line of
        // name tag text (estimated, in the name tags' pixels).
        constexpr int16_t nameAbove = 16;
    }

    // Windows with no background of their own that still cover what's behind them, because what
    // they draw is solid. Every other window hides HP labels only if it has a background.
    // Matched exactly against each window's RTTI class name.
    static const char* const g_solidHudWindows[] = {
        ".?AVCMiniMapView@pleione@@",       // minimap
        ".?AVCGameClockView@pleione@@",     // in-game clock
        ".?AVCMissionSheetView@pleione@@",  // quest details (the open quest scroll)
    };

    static bool isSolidHud(const char* className) {
        for (auto name : g_solidHudWindows) {
            if (strcmp(className, name) == 0) {
                return true;
            }
        }

        return false;
    }

    // Reads a window's RTTI class name (e.g. ".?AVCMiniMapView@pleione@@") into OUT.
    // Kept free of C++ objects so the SEH guard can protect the raw reads.
    // 700.2 (x64) MSVC RTTI layout: the vtable is preceded by a full 8-byte pointer to the
    // complete object locator (*(vtable-8)); the COL holds 32-bit RVAs, pTypeDescriptor at +12; the
    // type descriptor is {vftable*, spare, char name[]} so the name is inline at TD+0x10 (was TD+8
    // with a 4-byte COL pointer at vtable-4 on x86). The RVAs are relative to the module that owns
    // the vtable; every CWindow subclass lives in Pleione.dll.
    static void readClassName(uintptr_t window, char* out, int size) {
        out[0] = '\0';

        auto pleione = (uintptr_t)GetModuleHandleA("Pleione.dll");

        __try {
            auto vtable = *(uintptr_t*)window;
            auto locator = *(uintptr_t*)(vtable - 8);     // x64: pointer to the RTTI complete object locator
            auto type = pleione + *(uint32_t*)(locator + 12);  // its type descriptor (RVA)
            auto name = (const char*)(type + 0x10);       // the decorated class name

            int i = 0;

            for (; i < size - 1 && name[i] != '\0'; ++i) {
                out[i] = name[i];
            }

            out[i] = '\0';
        }
        __except (EXCEPTION_EXECUTE_HANDLER) {
            out[0] = '\0';
        }
    }

    struct WindowInfo {
        float x1, y1, x2, y2;   // real pixels
        bool occludes;          // HP labels behind it are hidden
        bool transparent;       // no background color or base-panel image
        uint32_t id;
        char className[64];
    };

    // Reads the visible top-level windows and decides, for each, whether HP labels hide behind it:
    // windows with a background (a color with alpha, or a base-panel image) do, as do the few
    // background-less ones in g_solidHudWindows. Everything else is an empty layout container or
    // event frame (top menu bars, arena/contest/countdown frames) that the world shows through.
    // Kept free of C++ objects so the SEH guard can protect the raw reads.
    static int readWindows(float scale, WindowInfo* out, int maxOut) {
        int n = 0;

        if (g_windowMgrSlot == nullptr) {
            return 0;
        }

        __try {
            auto mgr = getWindowMgr();

            if (mgr == 0) {
                return 0;
            }

            auto window = *(uintptr_t*)(mgr + windowOffsets::firstWindow);

            for (int i = 0; i < 256 && window != 0 && n < maxOut; ++i) {
                auto current = window;

                window = *(uintptr_t*)(current + windowOffsets::nextWindow);

                if (*(uint8_t*)(current + windowOffsets::visible) == 0) {
                    continue;
                }

                auto x1 = *(int16_t*)(current + windowOffsets::rectX1);
                auto y1 = *(int16_t*)(current + windowOffsets::rectY1);
                auto x2 = *(int16_t*)(current + windowOffsets::rectX2);
                auto y2 = *(int16_t*)(current + windowOffsets::rectY2);

                if (x2 <= x1 || y2 <= y1) {
                    continue;
                }

                auto& info = out[n];

                info.x1 = x1 * scale;
                info.y1 = y1 * scale;
                info.x2 = x2 * scale;
                info.y2 = y2 * scale;
                info.id = *(uint32_t*)(current + windowOffsets::id);

                auto c0 = *(uint32_t*)(current + windowOffsets::color0);
                auto c1 = *(uint32_t*)(current + windowOffsets::color1);
                auto alpha = (c0 >> 24) > (c1 >> 24) ? (c0 >> 24) : (c1 >> 24);

                info.transparent = alpha < 0x20 && *(uintptr_t*)(current + windowOffsets::baseImage) == 0;

                readClassName(current, info.className, sizeof(info.className));

                info.occludes = !info.transparent || isSolidHud(info.className);
                ++n;
            }
        }
        __except (EXCEPTION_EXECUTE_HANDLER) {
        }

        return n;
    }

    // Chat balloons (the speech bubbles over characters) hide HP labels too. Each one belongs to a
    // character's name-tag sticker, which creates it (the one caller of CBalloon::Create). CBalloon is
    // a CWindow, so it has the window fields above.

    // The name-tag sticker of CHARACTER, or 0. SEH-guarded.
    static uintptr_t stickerOf(uintptr_t character) {
        __try {
            auto entry = *(uintptr_t*)(character + offsets::renderEntry);

            return entry != 0 ? *(uintptr_t*)(entry + offsets::sticker) : 0;
        }
        __except (EXCEPTION_EXECUTE_HANDLER) {
            return 0;
        }
    }

    // Reads the rect of the chat balloon BALLOON into RECT (x1, y1, x2, y2), when it's up.
    // SEH-guarded.
    static bool readBalloonRect(uintptr_t balloon, int16_t* rect) {
        __try {
            if (balloon == 0 || *(uint8_t*)(balloon + windowOffsets::visible) == 0) {
                return false;
            }

            auto left = *(int16_t*)(balloon + balloonOffsets::left);
            auto top = *(int16_t*)(balloon + balloonOffsets::top);
            auto width = *(int16_t*)(balloon + balloonOffsets::width);
            auto height = *(int16_t*)(balloon + balloonOffsets::height);

            if (width <= 0 || height <= 0) {
                return false;
            }

            rect[0] = left;
            rect[1] = (int16_t)(top - balloonOffsets::nameAbove);
            rect[2] = (int16_t)(rect[0] + width);
            rect[3] = (int16_t)(top + height);

            return true;
        }
        __except (EXCEPTION_EXECUTE_HANDLER) {
            return false;
        }
    }

    // The chat balloon of CHARACTER, when it's up: its rect, in the same pixels as the name tags.
    static bool readChatBalloon(uintptr_t character, int16_t* rect) {
        auto sticker = stickerOf(character);

        if (sticker == 0) {
            return false;
        }

        uintptr_t balloon = 0;

        __try {
            balloon = *(uintptr_t*)(sticker + offsets::stickerBalloon);
        }
        __except (EXCEPTION_EXECUTE_HANDLER) {
            return false;
        }

        return readBalloonRect(balloon, rect);
    }

    // DEBUG LOG: CHARACTER's chat balloon fields, raw. False when it has no balloon. SEH-guarded.
    static bool readBalloonRaw(uintptr_t character, int16_t& anchorX, int16_t& anchorY, uint8_t& created,
        uint8_t& visible, int16_t* window, uint16_t& cbWord)
    {
        auto sticker = stickerOf(character);

        if (sticker == 0) {
            return false;
        }

        __try {
            auto b = *(uintptr_t*)(sticker + offsets::stickerBalloon);

            if (b == 0) {
                return false;
            }

            anchorX = *(int16_t*)(sticker + offsets::stickerScreenX);
            anchorY = *(int16_t*)(sticker + offsets::stickerScreenY);
            created = *(uint8_t*)(b + windowOffsets::created);
            visible = *(uint8_t*)(b + windowOffsets::visible);
            cbWord = *(uint16_t*)(b + balloonOffsets::cbWord);

            // 700.2 CWindow +0x68..+0x76: x, y, width, height and the pick rect (8 words).
            for (int k = 0; k < 8; ++k) {
                window[k] = *(int16_t*)(b + balloonOffsets::left + k * 2);
            }

            return true;
        }
        __except (EXCEPTION_EXECUTE_HANDLER) {
            return false;
        }
    }

    // Whether CHARACTER only exists in the client: a Demigod afterimage, a Ninja or warp clone, a
    // dummy. These are real characters to the game (with a name tag and a placeholder HP), so they'd
    // get labels. Server characters' ids have a high half of 0x0010...; the client's own have 0
    // (temporary ids from 0x10000001, or 0). SEH-guarded.
    static bool isClientOnly(uintptr_t character) {
        // 700.2 offsets: CCharacter +0x08 holds a POINTER to mint::CObject's u64 object id --
        // Mint.dll ?GetObjectId@CObject@mint@@QEBA_KXZ (0x18000C606) is `mov rax, [rcx+8]; mov
        // rax, [rax]; ret` (read the id as **(__uint64_t**)(this + 8); x86 had the pointer at
        // +0x04). Loading the pointer alone made every character look client-only on 701.1,
        // where the modules and heap sit below 4 GiB so its high half is 0.
        // +0x268 is the core::IDemiGodComponent* whose u64 "parent" id is at +0x10 (the same
        // field the x86 code read at demiGod+0x10).
        __try {
            auto idPtr = *(const uintptr_t*)(character + offsets::objectId);

            if (idPtr == 0 || (*(const uint64_t*)idPtr >> 32) == 0) {
                return true;
            }

            auto demiGod = *(uintptr_t*)(character + offsets::demiGod);

            return demiGod != 0 && *(uint64_t*)(demiGod + offsets::demiGodParent) != 0;
        }
        __except (EXCEPTION_EXECUTE_HANDLER) {
            return true;
        }
    }

    struct NameTag {
        float x;
        float y;
        float layer;
        float life;
        float lifeMax;
        bool isNPC;
    };

    // MabiPro's Bexon.dll scales the interface ("Interface size") and, separately, the name tags and
    // other world overlays ("World overlay size", 0 = as the interface), and saves both as options.
    // For the overlays it shrinks the interface's layout by interface / overlay while
    // CCharacterSticker::PreRender runs, so a name tag's screen position is in pixels of the
    // overlay size, then draws the tags at that size. Returns the size in percent, or 0.
    static long readBexonOption(const wchar_t* name) {
        wchar_t text[16]{};
        DWORD number{};
        DWORD type{};
        DWORD size{ sizeof(text) };

        if (RegGetValueW(HKEY_CURRENT_USER, L"Software\\Nexon\\Mabinogi", name, RRF_RT_REG_SZ | RRF_RT_REG_DWORD, &type,
            text, &size) != ERROR_SUCCESS) {
            return 0;
        }

        if (type == REG_DWORD) {
            memcpy(&number, text, sizeof(number));
            return (long)number;
        }

        return wcstol(text, nullptr, 10);
    }

    // Colors are 0xAARRGGBB for the client and 0xAABBGGRR for ImGui.
    static uint32_t toARGB(ImU32 color) {
        return (color & 0xFF00FF00) | ((color & 0xFF) << 16) | ((color >> 16) & 0xFF);
    }

    // Draws a line of text centered above the name tag with the client's own text rendering, in the
    // interface's pixels: SCALE turns the tag's position (and the offset) into them.
    // Kept free of C++ objects so the SEH guard can protect it.
    static void drawInGame(const NameTag& tag, float scale, const wchar_t* text, float offsetY, uint32_t color, bool outline) {
        __try {
            auto windowMgr = getWindowMgr();

            if (windowMgr == 0) {
                return;
            }

            // 700.2: esl::CStringT<wchar_t> is one pointer (8 bytes) - the old 16-byte buffer is
            // plenty; width/height are 8-byte (MeasureString writes ulong).
            alignas(8) uint8_t string[16]{};
            uint64_t width{}, height{};

            g_stringConstruct(string, text);
            g_measureString(windowMgr, string, &width, &height, 0);

            auto x = (int32_t)(tag.x * scale) - (int32_t)width / 2;
            auto y = (int32_t)((tag.y - offsetY) * scale) - (int32_t)height;
            auto outlineColor = outline ? (color & 0xFF000000) : 0;

            g_renderString(windowMgr, string, x, y, tag.layer, color, outlineColor, outline ? 1 : 0, 0, 0, 0);
            g_stringDestruct(string);
        }
        __except (EXCEPTION_EXECUTE_HANDLER) {
        }
    }

    // Reads the name tag of a character the same way the client decides to draw it.
    // Kept free of C++ objects so the SEH guard can protect it.
    static bool readNameTag(uintptr_t character, uintptr_t nameRangeLoad, NameTag& out) {
        __try {
            auto renderEntry = *(uintptr_t*)(character + offsets::renderEntry);

            if (renderEntry == 0) {
                return false;
            }

            auto sticker = *(uintptr_t*)(renderEntry + offsets::sticker);

            if (sticker == 0 || *(uint8_t*)(sticker + offsets::stickerEnabled) == 0) {
                return false;
            }

            // Behind the camera or past the far plane.
            auto depth = *(float*)(sticker + offsets::stickerDepth);

            if (depth < 0.0f || depth > 1.0f) {
                return false;
            }

            // Beyond name range. Read through the client's range load (movss xmm0,[rip+disp32]) so
            // a patch that raises the range (Display Names From Far) is honored.
            // 700.2: the float is at (load + 8 + disp32), e.g. 0x18086C428 (3000.0f), the same
            // displacement DisplayNamesFar retargets to Pleione's 30000.0f.
            if (nameRangeLoad != 0) {
                auto disp = *(const int32_t*)(nameRangeLoad + 4);
                auto range = *(const float*)(nameRangeLoad + 8 + (intptr_t)disp);

                if (*(float*)(sticker + offsets::stickerDistance) >= range) {
                    return false;
                }
            }

            auto getParameter = (GetPointer)(*(uintptr_t**)character)[offsets::getParameter / sizeof(uintptr_t)];
            auto parameter = getParameter(character);

            if (parameter == 0) {
                return false;
            }

            out.x = *(int16_t*)(sticker + offsets::stickerScreenX);
            out.y = *(int16_t*)(sticker + offsets::stickerScreenY);
            out.layer = *(float*)(sticker + offsets::stickerLayer);
            out.life = g_getLife(parameter);
            out.lifeMax = g_getLifeMax(parameter);
            out.isNPC = g_isNPC(character);

            return true;
        }
        __except (EXCEPTION_EXECUTE_HANDLER) {
            return false;
        }
    }

    EntityHP::EntityHP()
        : m_isEnabled{ false },
        m_mode{ MODE_OVERLAY },
        m_showPlayers{ true },
        m_showMonsters{ true },
        m_showMax{ true },
        m_colorByHP{ true },
        m_textShadow{ true },
        m_showBox{ false },
        m_decimals{ 1 },
        m_offsetY{ -20.0f },
        m_fontSize{ 16.0f },
        m_boxPadding{ 3.0f },
        m_boxRounding{ 3.0f },
        m_textColor{ 1.0f, 1.0f, 1.0f, 1.0f },
        m_boxColor{ 0.0f, 0.0f, 0.0f, 0.6f },
        m_isHooked{ false },
        m_canDrawInGame{ false },
        m_nameRangeLoad{ 0 },
        m_tagScale{ 1.0f },
        m_interfaceScale{ 1.0f },
        m_scaleTick{ 0 },
        m_debugLog{ false },
        m_perfLog{ false },
        m_perf{},
        m_labelsMutex{},
        m_labels{}
    {
        log("[EntityHP] Entering constructor...");

        auto standard = GetModuleHandleA("Standard.dll");

        if (standard != nullptr) {
            // 700.2 (x64) mangling: QAE -> QEAA, QBE -> QEBA.
            g_getLife = (GetFloat)GetProcAddress(standard, "?GetLife@IParameterBase2@core@@QEAAMXZ");
            g_getLifeMax = (GetFloat)GetProcAddress(standard, "?GetLifeMax@IParameterBase2@core@@QEAAMXZ");
            g_isNPC = (GetBool)GetProcAddress(standard, "?IsNPC@ICharacter@core@@QEBA_NXZ");
        }

        if (g_getLife == nullptr || g_getLifeMax == nullptr || g_isNPC == nullptr) {
            log("[EntityHP] Failed to find Standard.dll exports");
            log("[EntityHP] Leaving constructor");
            return;
        }

        // The name-range load (`movss xmm0,[rip+disp32](3000.0f); ucomiss xmm0,[rsi+0x68]; ...`)
        // inside pleione::CCharacterSticker::PreRender (FUN_180047470), 1-of-1 at 0x1800475C1.
        auto rangeLoad = scan("Pleione.dll", "F3 0F 10 05 ? ? ? ? 0F 2E 46 68 76 41 F3 0F 10 46 20 0F 57 C9 0F 2E C1 76 34");

        if (rangeLoad) {
            m_nameRangeLoad = *rangeLoad;
        }
        else {
            log("[EntityHP] Failed to find name range, labels will not be range limited");
        }

        // The interface window manager, to hide labels behind open windows.
        // 700.2: esl::TSingleton<CWindowMgr>::GetInstance is no longer exported; its singleton slot
        // (a CWindowMgr*) is at Pleione+0xD40190.
        auto pleione = GetModuleHandleA("Pleione.dll");

        if (pleione != nullptr) {
            g_windowMgrSlot = (uintptr_t*)((uintptr_t)pleione + 0xD40190);
        }

        if (g_windowMgrSlot == nullptr) {
            log("[EntityHP] Failed to find the window manager slot, labels will not hide behind windows");
        }

        // pleione::CWindowMgr's text measuring and drawing, used by the name tags themselves.
        // 700.2 (x64): both are interior 1-of-1 signatures; the function starts sit a fixed
        // distance before the hit:
        //   MeasureString = FUN_18011009C (282 bytes): hit 0x1801100E0 = start + 0x44
        //   RenderString  = FUN_180111E96 (398 bytes): hit 0x180111EB8 = start + 0x22
        auto esl = GetModuleHandleA("ESL.dll");
        auto measureString = scan("Pleione.dll", "45 89 67 78 41 C6 47 51 01 48 8B 0D ? ? ? ? FF 15 ? ? ? ? 83 F8 01 75 ?");
        auto renderString = scan("Pleione.dll", "44 89 CF 44 89 C3 48 89 D6 49 89 CE 48 8D 8D ? ? ? ? FF 15 ? ? ? ? 48 8D 4D ? FF 15 ? ? ? ? 8B 85");

        if (esl != nullptr && measureString && renderString) {
            g_stringConstruct = (StringConstruct)GetProcAddress(esl,
                "??0?$CStringT@_WVunicode_string_trait@esl@@Vunicode_string_implement@2@@esl@@QEAA@PEB_W@Z");
            g_stringDestruct = (StringDestruct)GetProcAddress(esl,
                "??1?$CStringT@_WVunicode_string_trait@esl@@Vunicode_string_implement@2@@esl@@QEAA@XZ");
            g_measureString = (MeasureString)(*measureString - 0x44);
            g_renderString = (RenderString)(*renderString - 0x22);
        }

        m_canDrawInGame = g_windowMgrSlot != nullptr && g_stringConstruct != nullptr && g_stringDestruct != nullptr &&
            g_measureString != nullptr && g_renderString != nullptr;

        if (!m_canDrawInGame) {
            log("[EntityHP] Failed to find the client's text drawing, only the overlay is available");
        }

        m_isHooked = addCharacterUpdateCallback([this](uintptr_t character) {
            if (!m_isEnabled) {
                return;
            }

            if (!m_perfLog) {
                onCharacterUpdate(character);
                return;
            }

            LARGE_INTEGER start, end;

            QueryPerformanceCounter(&start);
            onCharacterUpdate(character);
            QueryPerformanceCounter(&end);

            m_perf.updateTicks += end.QuadPart - start.QuadPart;
            ++m_perf.updates;
        });

        log("[EntityHP] Leaving constructor");
    }

    EntityHP::~EntityHP() {
    }

    void EntityHP::formatLabel(float life, float lifeMax, char* text, size_t size) const {
        if (m_showMax) {
            snprintf(text, size, "%.*f / %.*f", m_decimals, life, m_decimals, lifeMax);
        }
        else {
            snprintf(text, size, "%.*f", m_decimals, life);
        }
    }

    ImU32 EntityHP::labelColor(float life, float lifeMax) const {
        if (m_colorByHP && lifeMax > 0.0f) {
            auto fraction = life / lifeMax;

            fraction = fraction < 0.0f ? 0.0f : (fraction > 1.0f ? 1.0f : fraction);

            return IM_COL32((int)(255 * (1.0f - fraction)), (int)(255 * fraction), 64, (int)(255 * m_textColor.w));
        }

        return ImGui::ColorConvertFloat4ToU32(m_textColor);
    }

    // The sizes name tags and the interface are drawn at, from Bexon's options (checked once a
    // second) or Kanan's UI Scale.
    void EntityHP::updateScales() {
        auto now = GetTickCount();

        // Poll once a second so a size change in game is picked up without frequent registry queries.
        if (m_scaleTick != 0 && now - m_scaleTick < 1000) {
            return;
        }

        m_scaleTick = now == 0 ? 1 : now;

        auto newInterface = 1.0f;
        auto newTag = 1.0f;

        static const bool hasBexon = (GetModuleHandleA("Bexon.dll") != nullptr);
        if (!hasBexon) {
            newInterface = newTag = UIScale::current();
        }
        else {
            auto interfaceSize = readBexonOption(L"MabiProInterfaceScale");
            auto overlaySize = readBexonOption(L"MabiProOverlayScale");

            if (interfaceSize < 50 || interfaceSize > 1000) {
                interfaceSize = 100;
            }

            // 0 is "as the interface".
            if (overlaySize < 50 || overlaySize > 1000) {
                overlaySize = interfaceSize;
            }

            newInterface = interfaceSize / 100.0f;
            newTag = overlaySize / 100.0f;
        }

        // When the size changes, the client rebuilds its name tags: the cached positions are stale
        // (in the old scale) until the character updates come in again. Drop them so nothing is
        // drawn frozen at the wrong place; they refill within a frame or two.
        if (newTag != m_tagScale || newInterface != m_interfaceScale) {
            scoped_lock<mutex> _{ m_labelsMutex };

            m_labels.clear();
            m_balloons.clear();
            m_hasOverlayData.store(false, memory_order_relaxed);
        }

        m_interfaceScale = newInterface;
        m_tagScale = newTag;
    }

    void EntityHP::onFrame() {
        if (!m_isEnabled) {
            if (m_hasOverlayData.exchange(false, memory_order_acq_rel)) {
                scoped_lock<mutex> _{ m_labelsMutex };

                m_labels.clear();
                m_balloons.clear();
            }
            return;
        }

        // PERF LOG: times this frame's work, and reports once a second.
        struct FrameTimer {
            EntityHP* self;
            LARGE_INTEGER start;

            ~FrameTimer() {
                if (!self->m_perfLog) {
                    return;
                }

                LARGE_INTEGER end;

                QueryPerformanceCounter(&end);

                auto ticks = end.QuadPart - start.QuadPart;
                auto& perf = self->m_perf;

                perf.frameTicks += ticks;
                perf.frameMaxTicks = ticks > perf.frameMaxTicks ? ticks : perf.frameMaxTicks;
                ++perf.frames;
            }
        };

        FrameTimer timer{ this, {} };

        if (m_perfLog) {
            QueryPerformanceCounter(&timer.start);

            auto now = GetTickCount();

            if (m_perf.tick == 0) {
                m_perf.tick = now;
            }
            else if (now - m_perf.tick >= 1000 && m_perf.frames != 0) {
                LARGE_INTEGER frequency;

                QueryPerformanceFrequency(&frequency);

                auto ms = 1000.0 / frequency.QuadPart;

                log("[EntityHP][perf] %u frames: draw %.3f ms avg, %.3f ms worst; %.1f labels, %.1f pieces, "
                    "%.1f windows a frame | %u character updates: %.3f ms total, %.4f ms each",
                    m_perf.frames, m_perf.frameTicks * ms / m_perf.frames, m_perf.frameMaxTicks * ms,
                    (double)m_perf.labels / m_perf.frames, (double)m_perf.pieces / m_perf.frames,
                    (double)m_perf.windows / m_perf.frames, m_perf.updates, m_perf.updateTicks * ms,
                    m_perf.updates != 0 ? m_perf.updateTicks * ms / m_perf.updates : 0.0);

                m_perf = PerfStats{};
                m_perf.tick = now;
            }
        }

        updateScales();

        // In-game labels are drawn by the client, during the character updates.
        if (m_mode == MODE_IN_GAME && m_canDrawInGame) {
            if (m_hasOverlayData.exchange(false, memory_order_acq_rel)) {
                scoped_lock<mutex> _{ m_labelsMutex };

                m_labels.clear();
                m_balloons.clear();
            }
            return;
        }

        auto& io = ImGui::GetIO();
        auto drawList = ImGui::GetBackgroundDrawList();
        auto font = ImGui::GetFont();
        auto now = GetTickCount();
        // Name tag positions (and the height above them) are in the name tags' scaled pixels.
        auto scale = m_tagScale;

        // What hides labels, in real pixels: open interface windows (whose rects are in the interface's
        // layout pixels, scaled by the interface size) and chat balloons (in the name tags' pixels,
        // scaled like the labels).
        WindowInfo windows[64];
        auto windowCount = readWindows(m_interfaceScale, windows, _countof(windows));

        m_perf.windows += windowCount;  // PERF LOG

        struct Occluder {
            float x1, y1, x2, y2;
        };

        Occluder occluders[128];
        int occluderCount = 0;

        for (int w = 0; w < windowCount && occluderCount < _countof(occluders); ++w) {
            if (windows[w].occludes) {
                occluders[occluderCount++] = Occluder{ windows[w].x1, windows[w].y1, windows[w].x2, windows[w].y2 };
            }
        }

        if (m_debugLog) {
            static DWORD s_debugTick = 0;

            if (now - s_debugTick > 1000) {
                s_debugTick = now;

                for (int w = 0; w < windowCount; ++w) {
                    log("[EntityHP][win] %s id=%u %s%s rect %.0f,%.0f-%.0f,%.0f", windows[w].occludes ? "HIDES" : "over ",
                        windows[w].id, windows[w].className, windows[w].transparent ? " (transparent)" : "",
                        windows[w].x1, windows[w].y1, windows[w].x2, windows[w].y2);
                }

                scoped_lock<mutex> _{ m_labelsMutex };

                for (auto it = m_balloonDebug.begin(); it != m_balloonDebug.end();) {
                    auto& r = it->second;

                    if (now - r.tick > 1000) {
                        it = m_balloonDebug.erase(it);
                        continue;
                    }

                    log("[EntityHP][balloon] char %p anchor %d,%d created %u visible %u word14E %u"
                        " | +68 %d %d %d %d %d %d %d %d (scale %.2f)",
                        (void*)it->first, r.anchorX, r.anchorY, r.created, r.visible, r.cbWord,
                        r.window[0], r.window[1], r.window[2], r.window[3], r.window[4], r.window[5], r.window[6],
                        r.window[7], scale);
                    ++it;
                }
            }
        }

        scoped_lock<mutex> _{ m_labelsMutex };

        for (auto it = m_balloons.begin(); it != m_balloons.end();) {
            // Balloons whose character stopped updating, or that went away, drop off.
            if (now - it->second.tick > 250) {
                it = m_balloons.erase(it);
                continue;
            }

            if (occluderCount < _countof(occluders)) {
                auto& b = it->second;

                occluders[occluderCount++] = Occluder{ b.x1 * scale, b.y1 * scale, b.x2 * scale, b.y2 * scale };
            }

            ++it;
        }

        for (auto it = m_labels.begin(); it != m_labels.end();) {
            auto& label = it->second;

            // Characters that stopped updating (despawned, out of range) drop off.
            if (now - label.tick > 250) {
                it = m_labels.erase(it);
                continue;
            }

            ++it;

            auto x = label.x * scale;
            auto y = label.y * scale;

            if (x < -50.0f || y < -50.0f || x > io.DisplaySize.x + 50.0f || y > io.DisplaySize.y + 50.0f) {
                continue;
            }

            if (!label.textValid ||
                label.cachedLife != label.life ||
                label.cachedLifeMax != label.lifeMax ||
                label.cachedFontSize != m_fontSize ||
                label.cachedDecimals != m_decimals ||
                label.cachedShowMax != m_showMax)
            {
                formatLabel(label.life, label.lifeMax, label.cachedText, sizeof(label.cachedText));
                label.cachedSize = font->CalcTextSizeA(m_fontSize, FLT_MAX, 0.0f, label.cachedText);
                label.cachedLife = label.life;
                label.cachedLifeMax = label.lifeMax;
                label.cachedFontSize = m_fontSize;
                label.cachedDecimals = m_decimals;
                label.cachedShowMax = m_showMax;
                label.textValid = true;
            }

            const char* text = label.cachedText;
            auto color = labelColor(label.life, label.lifeMax);
            auto size = label.cachedSize;
            ImVec2 pos{ x - size.x / 2.0f, y - m_offsetY * scale - size.y };

            // Draws the label, optionally clipped to a rectangle (for the parts not behind a window).
            auto emit = [&](float clx1, float cly1, float clx2, float cly2, bool clip) {
                if (clip && (clx2 <= clx1 || cly2 <= cly1)) {
                    return;
                }

                // PERF LOG
                if (clip) {
                    ++m_perf.pieces;
                }
                else {
                    ++m_perf.labels;
                }

                if (clip) {
                    drawList->PushClipRect(ImVec2{ clx1, cly1 }, ImVec2{ clx2, cly2 }, true);
                }

                if (m_showBox) {
                    drawList->AddRectFilled(
                        ImVec2{ pos.x - m_boxPadding, pos.y - m_boxPadding },
                        ImVec2{ pos.x + size.x + m_boxPadding, pos.y + size.y + m_boxPadding },
                        ImGui::ColorConvertFloat4ToU32(m_boxColor), m_boxRounding);
                }

                if (m_textShadow) {
                    drawList->AddText(font, m_fontSize, ImVec2{ pos.x + 1.0f, pos.y + 1.0f }, IM_COL32(0, 0, 0, 200), text);
                }

                drawList->AddText(font, m_fontSize, pos, color, text);

                if (clip) {
                    drawList->PopClipRect();
                }
            };

            // The part of the label covered by windows and balloons (union of the overlaps, as one box).
            auto covered = false;
            auto cx1 = FLT_MAX, cy1 = FLT_MAX, cx2 = -FLT_MAX, cy2 = -FLT_MAX;

            for (int o = 0; o < occluderCount; ++o) {
                auto& r = occluders[o];
                auto ix1 = pos.x > r.x1 ? pos.x : r.x1;
                auto iy1 = pos.y > r.y1 ? pos.y : r.y1;
                auto ix2 = (pos.x + size.x) < r.x2 ? (pos.x + size.x) : r.x2;
                auto iy2 = (pos.y + size.y) < r.y2 ? (pos.y + size.y) : r.y2;

                if (ix2 > ix1 && iy2 > iy1) {
                    covered = true;
                    cx1 = cx1 < ix1 ? cx1 : ix1;
                    cy1 = cy1 < iy1 ? cy1 : iy1;
                    cx2 = cx2 > ix2 ? cx2 : ix2;
                    cy2 = cy2 > iy2 ? cy2 : iy2;
                }
            }

            if (!covered) {
                emit(0, 0, 0, 0, false);
                continue;
            }

            // Draw the strips of the label that stick out of the covered box (so it shows partially).
            auto bx2 = pos.x + size.x;
            auto by2 = pos.y + size.y;
            auto bandTop = pos.y > cy1 ? pos.y : cy1;
            auto bandBottom = by2 < cy2 ? by2 : cy2;

            emit(pos.x, pos.y, bx2, cy1, true);                 // above the window
            emit(pos.x, cy2, bx2, by2, true);                   // below the window
            emit(pos.x, bandTop, cx1, bandBottom, true);        // left of the window
            emit(cx2, bandTop, bx2, bandBottom, true);          // right of the window
        }
    }

    void EntityHP::onUI() {
        if (!m_isHooked) {
            return;
        }

        if (ImGui::TreeNode(getName().c_str())) {
            ImGui::TextWrapped("Shows the true HP of characters above their name.");
            ImGui::Spacing();
            ImGui::Checkbox("Enabled##EntityHP", &m_isEnabled);

            if (m_canDrawInGame) {
                ImGui::Combo("Display##EntityHP", &m_mode, "Overlay\0In-game\0");
            }

            auto isOverlay = m_mode == MODE_OVERLAY || !m_canDrawInGame;

            ImGui::TextDisabled(isOverlay ?
                "Drawn by Kanan on top of everything, with its own font, size and box." :
                "Drawn by the game with its own font, layered like names:\nwindows cover it and it hides with names.");

            ImGui::Checkbox("Players##EntityHP", &m_showPlayers);
            ImGui::Checkbox("NPCs and monsters##EntityHP", &m_showMonsters);
            ImGui::Checkbox("Show max HP##EntityHP", &m_showMax);
            ImGui::SliderInt("Decimals##EntityHP", &m_decimals, 0, 2);
            ImGui::SliderFloat("Height above name##EntityHP", &m_offsetY, -150.0f, 150.0f, "%.0f px");

            if (isOverlay) {
                ImGui::SliderFloat("Text size##EntityHP", &m_fontSize, 10.0f, 32.0f, "%.0f");
            }

            ImGui::Spacing();
            ImGui::Checkbox("Color by HP (green to red)##EntityHP", &m_colorByHP);

            if (m_colorByHP) {
                ImGui::TextDisabled("Text color below only sets transparency while this is on.");
            }

            ImGui::ColorEdit4("Text color##EntityHP", &m_textColor.x, ImGuiColorEditFlags_AlphaBar);
            ImGui::Checkbox(isOverlay ? "Text shadow##EntityHP" : "Text outline##EntityHP", &m_textShadow);

            if (isOverlay) {
                ImGui::Spacing();
                ImGui::Checkbox("Background box##EntityHP", &m_showBox);

                if (m_showBox) {
                    ImGui::ColorEdit4("Box color##EntityHP", &m_boxColor.x, ImGuiColorEditFlags_AlphaBar);
                    ImGui::SliderFloat("Box padding##EntityHP", &m_boxPadding, 0.0f, 10.0f, "%.0f px");
                    ImGui::SliderFloat("Box rounding##EntityHP", &m_boxRounding, 0.0f, 10.0f, "%.0f px");
                }
            }

            ImGui::TreePop();
        }
    }

    void EntityHP::onConfigLoad(const Config& cfg) {
        m_isEnabled = cfg.get<bool>("EntityHP.Enabled").value_or(false);
        m_mode = cfg.get<int>("EntityHP.Mode").value_or(MODE_OVERLAY) == MODE_IN_GAME ? MODE_IN_GAME : MODE_OVERLAY;
        m_showPlayers = cfg.get<bool>("EntityHP.Players").value_or(true);
        m_showMonsters = cfg.get<bool>("EntityHP.Monsters").value_or(true);
        m_showMax = cfg.get<bool>("EntityHP.ShowMax").value_or(true);
        m_colorByHP = cfg.get<bool>("EntityHP.ColorByHP").value_or(true);
        m_decimals = cfg.get<int>("EntityHP.Decimals").value_or(1);
        m_offsetY = cfg.get<float>("EntityHP.OffsetY").value_or(30.0f);
        m_fontSize = cfg.get<float>("EntityHP.FontSize").value_or(16.0f);
        m_textShadow = cfg.get<bool>("EntityHP.TextShadow").value_or(true);
        m_showBox = cfg.get<bool>("EntityHP.ShowBox").value_or(false);
        m_boxPadding = cfg.get<float>("EntityHP.BoxPadding").value_or(3.0f);
        m_boxRounding = cfg.get<float>("EntityHP.BoxRounding").value_or(3.0f);
        m_textColor = ImGui::ColorConvertU32ToFloat4(cfg.get<unsigned int>("EntityHP.TextColor").value_or(IM_COL32(255, 255, 255, 255)));
        m_boxColor = ImGui::ColorConvertU32ToFloat4(cfg.get<unsigned int>("EntityHP.BoxColor").value_or(IM_COL32(0, 0, 0, 153)));
        m_debugLog = cfg.get<bool>("EntityHP.DebugLog").value_or(false);
        m_perfLog = cfg.get<bool>("EntityHP.PerfLog").value_or(false);
    }

    void EntityHP::onConfigSave(Config& cfg) {
        cfg.set<bool>("EntityHP.Enabled", m_isEnabled);
        cfg.set<int>("EntityHP.Mode", m_mode);
        cfg.set<bool>("EntityHP.Players", m_showPlayers);
        cfg.set<bool>("EntityHP.Monsters", m_showMonsters);
        cfg.set<bool>("EntityHP.ShowMax", m_showMax);
        cfg.set<bool>("EntityHP.ColorByHP", m_colorByHP);
        cfg.set<int>("EntityHP.Decimals", m_decimals);
        cfg.set<float>("EntityHP.OffsetY", m_offsetY);
        cfg.set<float>("EntityHP.FontSize", m_fontSize);
        cfg.set<bool>("EntityHP.TextShadow", m_textShadow);
        cfg.set<bool>("EntityHP.ShowBox", m_showBox);
        cfg.set<float>("EntityHP.BoxPadding", m_boxPadding);
        cfg.set<float>("EntityHP.BoxRounding", m_boxRounding);
        cfg.set<unsigned int>("EntityHP.TextColor", ImGui::ColorConvertFloat4ToU32(m_textColor));
        cfg.set<unsigned int>("EntityHP.BoxColor", ImGui::ColorConvertFloat4ToU32(m_boxColor));
        cfg.set<bool>("EntityHP.DebugLog", m_debugLog);
        cfg.set<bool>("EntityHP.PerfLog", m_perfLog);
    }

    void EntityHP::onCharacterUpdate(uintptr_t character) {
        if (isClientOnly(character)) {
            return;
        }

        auto isInGame = m_mode == MODE_IN_GAME && m_canDrawInGame;

        // Any character's chat balloon hides labels, whether or not that character shows HP. (In-game
        // labels are layered by the client instead.)
        int16_t balloon[4]{};

        if (!isInGame && readChatBalloon(character, balloon)) {
            scoped_lock<mutex> _{ m_labelsMutex };

            m_balloons[character] = Balloon{ (float)balloon[0], (float)balloon[1], (float)balloon[2], (float)balloon[3],
                GetTickCount() };
            m_hasOverlayData.store(true, memory_order_relaxed);
        }

        if (m_debugLog) {
            BalloonRaw r{};

            if (readBalloonRaw(character, r.anchorX, r.anchorY, r.created, r.visible, r.window, r.cbWord)) {
                r.tick = GetTickCount();

                scoped_lock<mutex> _{ m_labelsMutex };

                m_balloonDebug[character] = r;
            }
        }

        NameTag tag{};

        if (!readNameTag(character, m_nameRangeLoad, tag) || !(tag.isNPC ? m_showMonsters : m_showPlayers)) {
            return;
        }

        // Drawn now, while the client lays out its name tags for this frame.
        if (isInGame) {
            char text[64];
            wchar_t wideText[64]{};

            formatLabel(tag.life, tag.lifeMax, text, sizeof(text));

            for (size_t i = 0; i < sizeof(text) - 1 && text[i] != '\0'; ++i) {
                wideText[i] = (wchar_t)(unsigned char)text[i];
            }

            // From the name tags' pixels to the interface's, which the client's text is drawn in.
            drawInGame(tag, m_tagScale / m_interfaceScale, wideText, m_offsetY, toARGB(labelColor(tag.life, tag.lifeMax)),
                m_textShadow);
            return;
        }

        scoped_lock<mutex> _{ m_labelsMutex };

        auto& lbl = m_labels[character];
        lbl.x = tag.x;
        lbl.y = tag.y;
        lbl.life = tag.life;
        lbl.lifeMax = tag.lifeMax;
        lbl.tick = GetTickCount();
        m_hasOverlayData.store(true, memory_order_relaxed);
    }
}

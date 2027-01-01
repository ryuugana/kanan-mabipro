#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif

#include <winsock2.h>
#include <ws2tcpip.h>
#include <Windows.h>
#include <commdlg.h>
#include <shellapi.h>
#include <d3d9.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#pragma comment(lib, "ws2_32.lib")

#include <miniz.h>

#include <ft2build.h>
#include FT_FREETYPE_H
#include FT_GLYPH_H
#include FT_STROKER_H

#define STB_IMAGE_IMPLEMENTATION
#define STBI_ONLY_PNG
#define STBI_NO_STDIO
#include <stb_image.h>

#include <json.hpp>
#include <imgui.h>

#include <FunctionHook.hpp>
#include <Scan.hpp>
#include <String.hpp>

#include "DamageSkins.hpp"
#include "GroundDrawing.hpp"
#include "Kanan.hpp"
#include "Log.hpp"
#include "UIScale.hpp"

using namespace std;
using nlohmann::json;
namespace fs = std::filesystem;

namespace kanan {
    namespace {
        constexpr float kPi = 3.14159265358979323846f;
        constexpr int kMaxPopups = 256;
        constexpr int kMaxAtlasDim = 4096;
        constexpr int kAtlasGutter = 2;

        // 700.2 x64 (Pleione.dll) patterns. Both verified 1 hit in Test\Pleione.dll.
        // 1) ShowCombatDamage: Pleione.dll 0x18030EEB4 (FUN_18030eeb4, 777 bytes; old 606.1 x86 fn
        //    FUN_639db756, 795 bytes). __fastcall void(void* combatant /*rcx*/, CCharacter* target /*rdx*/,
        //    int xOffset /*r8d*/). The old 606.1 forceShowZero argument is gone (folded away; callers
        //    always passed 0) and there are 3 arguments now. Returns void.
        constexpr auto showCombatDamagePattern = "55 41 57 41 56 41 55 41 54 56 57 53 48 83 EC 78 48 8D 6C 24 70 48 C7 45 00 FE FF FF FF 48 85 D2 0F 84 ? ? ? ? 45 89 C6 48 89 D6 48 89 CB FF 15 ? ? ? ?";
        // 2) pleione::CCharacterSticker::ShowDamage: Pleione.dll 0x1803B5D42 (FUN_1803b5d42, 26 bytes;
        //    old 606.1 x86 stub FUN_6382f17d, 12 bytes). 700.2 takes CAppearance_Human* in rcx, does
        //    rcx = [rcx+18h] (the CCharacterSticker*) and tail-jumps to 0x180047B9E, which does
        //    rcx = [rcx+0A8h] and jumps to AddDamage (0x18078E558). The hooked stub receives the
        //    CAppearance_Human*; hookedStickerShowDamage reads the sticker from +0x18 (see below).
        constexpr auto stickerShowDamagePattern = "48 8B 49 18 48 85 C9 0F 85 ? ? ? ? C3 C3 CC 55 56 57 48 83 EC 40";
        // 700.2: CAppearance_Human* -> CCharacterSticker* (the old 0x6382f17d stub's mov ecx,[ecx+7Ch]
        // became [rcx+0A8h] for the caption list, and the sticker pointer lives at CAppearance+0x18).
        constexpr uintptr_t appearanceStickerOffset = 0x18;

        // Verified core::ICombatant offsets (Standard/core__ICombatant.cpp).
        namespace combatantOffsets {
            constexpr uintptr_t charId = 0x10;              // uint64_t (defender's char ID)
            constexpr uintptr_t typeFlags = 0x18;           // uint8_t  (0x01=IsHit, 0x02=IsAttacker, 0x20=IsSkillSuccess)
            constexpr uintptr_t skillId = 0x20;             // uint16_t
            constexpr uintptr_t indirectAttackerId = 0x38;  // uint64_t
            constexpr uintptr_t defenderFlag = 0x58;        // uint32_t (0x01=Crit, 0x04=Clean, 0x08=First, 0x10=Finish, 0x1000=LastBlow, 0x100000=ManaShield)
            constexpr uintptr_t damage = 0x60;              // float
            constexpr uintptr_t manaDamage = 0x64;          // uint32_t
            constexpr uintptr_t wound = 0x68;               // float
            constexpr uintptr_t effectFlags = 0x7C;         // uint8_t
            constexpr uintptr_t attackerId = 0x88;          // uint64_t
        }

        // Verified pleione::CCharacterSticker offsets (700.2 x64; 606.1 x86 values in the comments).
        namespace stickerOffsets {
            constexpr uintptr_t objectId = 0x38;            // uint64_t (was 0x28)
            constexpr uintptr_t character = 0x40;           // CCharacter* (was 0x30)
            constexpr uintptr_t headWorldPos = 0x48;        // float[4] (x, y, z, w) (was 0x34)
            constexpr uintptr_t bodyWorldPos = 0x58;        // float[4] (x, y, z, w) (was 0x44)
            constexpr uintptr_t damageAnchorX = 0x70;       // int16_t (was 0x5C)
            constexpr uintptr_t damageAnchorY = 0x74;       // int16_t (was 0x60)
        }

        // pleione::CCharacter offsets (700.2 x64; 606.1 x86 values in the comments).
        namespace charOffsets {
            constexpr uintptr_t summonMaster = 0x1C0;       // core::ISummonMaster* (was 0x114)
        }

        // pleione::CWindowMgr / pleione::CWindow layout offsets, re-anchored for 700.2 x64 (606.1 x86
        // values are in the comments). Evidence (Pleione.dll corpus, 700.2):
        //
        // CWindow (polymorphic; RTTI COL 0x18088FC00 -> vtable 0x18088D528, ctor FUN_180127A6C):
        //   - rect x1/y1/x2/y2: 0x70/0x72/0x74/0x76 (int16). CWindow::Render, vtable slot 6 =
        //     FUN_180128084, tests `*(short*)(this+0x70) <= pickX <= *(short*)(this+0x74)` and
        //     `*(short*)(this+0x72) <= pickY <= *(short*)(this+0x76)` (old: 0x44/0x46/0x48/0x4A);
        //     FUN_180127D1A (SetRect) writes those four shorts; the ctor sets them to 0x4000.
        //   - color0/color1: 0x7C/0x80 (0xAARRGGBB). FUN_1801282C8 (vtable slot 15) fills them from
        //     the parent's gradient, FUN_180128730 blends 0x7C -> 0x80 by depth using FUN_180128774
        //     (the 4-byte gradient mix), FUN_1801282B4 (slot 14) sets color0; the ctor zeroes
        //     0x68..0x84 (old: 0x50/0x54).
        //   - visible byte: 0xC5. FUN_180128084 tests `*(byte*)(this+0xC5) == 1` (old `this[0x99]`);
        //     the ctor stores dword 0x00010100 at +0xC4 (so byte +0xC5 defaults to 1) (old: 0x99).
        //   - baseImage: 0xC8, now an 8-byte pointer (old: 4-byte 0x9C). Ctor: `mov qword ptr
        //     [rax+0xC8],0`; dtor FUN_180127D32 reads `*(qword*)(this+0xC8)`, frees it if non-null and
        //     zeroes it (the base-panel image object).
        //   - Other fields seen on the same walk, for reference: id at +0xC (old +8), x/y/w/h at
        //     0x68/0x6A/0x6C/0x6E (old 0x3C..0x42), layer float at 0x78 (old 0x4C), flags dword at
        //     +0x24 (old +0x18), +0x144 (old +0xE8).
        //
        // CWindowMgr (non-polymorphic; singleton pointer variable at Pleione+0xD40190):
        //   - firstWindow: 0x4E0 (old: 0x4B4). FUN_18010AFE2 (460 B) prepends a window:
        //     `*(qword*)(wnd+0x120) = *(qword*)(mgr+0x4E0); *(qword*)(mgr+0x4E0) = wnd;`.
        //   - nextWindow: 0x120 (old: 0xD4). The window-list walkers FUN_18010F660 (1032 B) and
        //     FUN_18010FA68 (1388 B) — the 700.2 counterparts of the 606.1 x86 FUN_638a5AEF /
        //     FUN_638A5D7E — loop `for (w = *(qword*)(mgr+0x4E0); w; w = *(qword*)(w+0x120))` and
        //     read visible at +0xC5, rect at 0x68..0x6E, id at +0xC. FUN_180111322 (19 callers) and
        //     FUN_180112B02 iterate the same list the same way.
        namespace windowOffsets {
            constexpr uintptr_t firstWindow = 0x4E0;
            constexpr uintptr_t nextWindow = 0x120;
            constexpr uintptr_t rectX1 = 0x70;
            constexpr uintptr_t rectY1 = 0x72;
            constexpr uintptr_t rectX2 = 0x74;
            constexpr uintptr_t rectY2 = 0x76;
            constexpr uintptr_t color0 = 0x7C;
            constexpr uintptr_t color1 = 0x80;
            constexpr uintptr_t visible = 0xC5;
            constexpr uintptr_t baseImage = 0xC8;
        }

        static const char* const g_solidHudWindows[] = {
            ".?AVCMiniMapView@pleione@@",
            ".?AVCGameClockView@pleione@@",
            ".?AVCMissionSheetView@pleione@@",
        };

        // Defender flags (core::ICombatant::defenderFlag).
        constexpr uint32_t kFlagCrit = 0x00000001u;
        constexpr uint32_t kFlagCleanHit = 0x00000004u;
        constexpr uint32_t kFlagFirstAttack = 0x00000008u;
        constexpr uint32_t kFlagFinish = 0x00000010u;
        constexpr uint32_t kFlagLastBlow = 0x00001000u;
        constexpr uint32_t kFlagManaShield = 0x00100000u;

        // Native MabiPro damage colors.
        constexpr uint32_t kNativeRedColor = 0xFFFF0000u;
        constexpr uint32_t kNativeManaShieldColor = 0xFF0099FFu;

        // ESL / Standard / Pleione function pointer types.
        struct EslString {
            void* data;
        };

        using StringFromTextFn = EslString* (__thiscall*)(EslString* self, const wchar_t* text);
        using StringFreeFn = void(__thiscall*)(EslString* self);
        using FileLoadFn = const uint8_t* (__thiscall*)(uintptr_t fs, const EslString* path, uint32_t* size, void* desc);
        using FileFreeFn = void(__thiscall*)(uintptr_t fs, const uint8_t* data);
        using IsMySlaveFn = bool(__thiscall*)(void* summonMaster, uint64_t id);
        using GetPetCharFn = uint64_t(__thiscall*)(void* summonMaster);
        // 700.2 x64: the hooked CCharacterSticker::ShowDamage stub takes CAppearance_Human* in rcx;
        // damage = edx, flags = r8d, xOffset = r9d, color = [rsp+28h], delayMs = [rsp+30h].
        using StickerShowDamageFn = void(__fastcall*)(void* appearance, int32_t damage, uint32_t flags,
            int32_t xOffset, uint32_t color, uint32_t delayMs);
        // 700.2 x64 ShowCombatDamage: (core::ICombatant* combatant /*rcx*/, CCharacter* target /*rdx*/,
        // int xOffset /*r8d*/), void return.
        using ShowCombatDamageFn = void(__fastcall*)(void* combatant, void* targetChar, int32_t xOffset);

        struct GameApis {
            bool resolved{ false };
            StringFromTextFn stringFromText{ nullptr };
            StringFreeFn stringFree{ nullptr };
            uintptr_t fileSystem{ 0 };
            FileLoadFn fileLoad{ nullptr };
            FileFreeFn fileFree{ nullptr };
            IsMySlaveFn isMySlave{ nullptr };
            GetPetCharFn getPetChar{ nullptr };
            // 700.2: esl::TSingleton<CWindowMgr>::GetInstance is no longer exported from Pleione.dll
            // (only 48 symbols are). Its s_pInstanceBlock slot is still a CWindowMgr* pointer
            // variable at Pleione+0xD40190 (VA 0x180D300C8); read *windowMgrSlot to get the manager.
            uintptr_t* windowMgrSlot{ nullptr };
            uintptr_t pleioneBase{ 0 };
        };

        static GameApis g_apis{};

        static void ensureGameApis() {
            if (g_apis.resolved) {
                return;
            }

            g_apis.resolved = true;

            if (auto esl = GetModuleHandleA("ESL.dll")) {
                // 700.2 x64 mangled names (QAE... -> QEAA..., PB_W -> PEB_W, ABV -> AEBV, PAU -> PEAU).
                constexpr auto eslTmpl = "?$CStringT@_WVunicode_string_trait@esl@@Vunicode_string_implement@2@";
                const string t = eslTmpl;
                g_apis.stringFromText = (StringFromTextFn)GetProcAddress(esl, ("??0" + t + "@esl@@QEAA@PEB_W@Z").c_str());
                g_apis.stringFree = (StringFreeFn)GetProcAddress(esl, ("??1" + t + "@esl@@QEAA@XZ").c_str());
                g_apis.fileSystem = (uintptr_t)GetProcAddress(esl, "?g_cFileSystemBlock@esl@@3PAEA");
                g_apis.fileLoad = (FileLoadFn)GetProcAddress(esl,
                    "?LoadImmediate@CFileSystem@esl@@QEAAPEBEAEBV?$CStringT@_WVunicode_string_trait@esl@@Vunicode_string_implement@2@@2@AEAKPEAUfile_desc@2@@Z");
                g_apis.fileFree = (FileFreeFn)GetProcAddress(esl, "?FreeImmediate@CFileSystem@esl@@QEAAXPEBE@Z");
            }

            if (auto standard = GetModuleHandleA("Standard.dll")) {
                g_apis.isMySlave = (IsMySlaveFn)GetProcAddress(standard, "?IsMySlave@ISummonMaster@core@@QEBA_N_K@Z");
                g_apis.getPetChar = (GetPetCharFn)GetProcAddress(standard, "?GetPetCharacter@ISummonMaster@core@@QEBA_KXZ");
            }

            if (auto pleione = GetModuleHandleA("Pleione.dll")) {
                // 700.2: TSingleton<CWindowMgr>::GetInstance is no longer exported (Pleione.dll
                // exports only 48 symbols; 606.1 had 346). The singleton pointer variable
                // (TSingleton<CWindowMgr>::s_pInstanceBlock, a pleione::CWindowMgr*) is still in
                // Pleione's .data at Pleione+0xD40190 (RVA 0xD40190, VA 0x180D300C8, between the
                // exported CPleione slot 0x180D300A8 and CAccount slot 0x180D300C0; the
                // TSingleton<CWindowMgr> RTTI name is at 0x180D1AC40). Pleione's own code loads it
                // as `this` for CWindowMgr methods: the 12-byte thunks `mov rcx,[rip+d]; jmp ...`,
                // the name-tag text path (FUN_18011009C MeasureString / FUN_180111E96 RenderString
                // called from FUN_180111874 / FUN_180112110 with *(void**)0x180D300C8), and the
                // CWindowMgr::GetBackBufferExtent/SetBackBufferExtent callers (FUN_18010F092 /
                // FUN_180112332). The window-list walkers FUN_18010F660 / FUN_18010FA68 read the
                // first CWindow from [mgr+0x4E0]. The variable (not the pointer it holds) is valid
                // as soon as Pleione is loaded, so store its address and dereference on each use.
                g_apis.pleioneBase = (uintptr_t)pleione;
                g_apis.windowMgrSlot = (uintptr_t*)(g_apis.pleioneBase + 0xD40190);
            }
        }

        // ---- SEH-safe game memory helpers (kept free of C++ objects with destructors) ----

        static bool readGamePackFile(const wchar_t* path, const uint8_t*& outPtr, uint32_t& outSize) {
            outPtr = nullptr;
            outSize = 0;

            if (g_apis.fileSystem == 0 || g_apis.fileLoad == nullptr ||
                g_apis.stringFromText == nullptr || g_apis.stringFree == nullptr)
            {
                return false;
            }

            EslString eslPath{};

            __try {
                g_apis.stringFromText(&eslPath, path);
                outPtr = g_apis.fileLoad(g_apis.fileSystem, &eslPath, &outSize, nullptr);
                g_apis.stringFree(&eslPath);
                return outPtr != nullptr && outSize > 0;
            }
            __except (EXCEPTION_EXECUTE_HANDLER) {
                return false;
            }
        }

        static void freeGamePackFile(const uint8_t* ptr) {
            if (ptr == nullptr || g_apis.fileSystem == 0 || g_apis.fileFree == nullptr) {
                return;
            }

            __try {
                g_apis.fileFree(g_apis.fileSystem, ptr);
            }
            __except (EXCEPTION_EXECUTE_HANDLER) {
            }
        }

        static bool isLocalSlaveSafe(void* localChar, uint64_t id) {
            if (localChar == nullptr || id == 0) {
                return false;
            }

            __try {
                auto summonMaster = *(void**)((uintptr_t)localChar + charOffsets::summonMaster);
                if (summonMaster == nullptr) {
                    return false;
                }

                if (g_apis.isMySlave != nullptr && g_apis.isMySlave(summonMaster, id)) {
                    return true;
                }

                if (g_apis.getPetChar != nullptr && g_apis.getPetChar(summonMaster) == id) {
                    return true;
                }

                return false;
            }
            __except (EXCEPTION_EXECUTE_HANDLER) {
                return false;
            }
        }

        struct RawCombatantSnapshot {
            bool valid{ false };
            uint64_t targetCharId{ 0 };
            uint64_t attackerId{ 0 };
            uint64_t indirectAttackerId{ 0 };
            uint32_t defenderFlag{ 0 };
            float damage{ 0.0f };
            uint32_t manaDamage{ 0 };
            uint16_t skillId{ 0 };
            uint8_t typeFlags{ 0 };
            uint8_t effectFlags{ 0 };
            void* targetChar{ nullptr };
        };

        static bool readCombatantSafe(void* combatant, void* targetChar, RawCombatantSnapshot& out) {
            out = RawCombatantSnapshot{};
            if (combatant == nullptr) {
                return false;
            }

            __try {
                const auto base = (uintptr_t)combatant;
                out.targetCharId = *(const uint64_t*)(base + combatantOffsets::charId);
                out.typeFlags = *(const uint8_t*)(base + combatantOffsets::typeFlags);
                out.skillId = *(const uint16_t*)(base + combatantOffsets::skillId);
                out.indirectAttackerId = *(const uint64_t*)(base + combatantOffsets::indirectAttackerId);
                out.defenderFlag = *(const uint32_t*)(base + combatantOffsets::defenderFlag);
                out.damage = *(const float*)(base + combatantOffsets::damage);
                out.manaDamage = *(const uint32_t*)(base + combatantOffsets::manaDamage);
                out.effectFlags = *(const uint8_t*)(base + combatantOffsets::effectFlags);
                out.attackerId = *(const uint64_t*)(base + combatantOffsets::attackerId);
                out.targetChar = targetChar;
                out.valid = true;
                return true;
            }
            __except (EXCEPTION_EXECUTE_HANDLER) {
                out.valid = false;
                return false;
            }
        }

        struct RawStickerSnapshot {
            bool valid{ false };
            uint64_t targetId{ 0 };
            void* character{ nullptr };
            float headX{ 0.0f }, headY{ 0.0f }, headZ{ 0.0f };
            float bodyX{ 0.0f }, bodyY{ 0.0f }, bodyZ{ 0.0f };
            int16_t anchorX{ 0 }, anchorY{ 0 };
        };

        static bool readStickerSafe(void* sticker, RawStickerSnapshot& out) {
            out = RawStickerSnapshot{};
            if (sticker == nullptr) {
                return false;
            }

            __try {
                const auto base = (uintptr_t)sticker;
                out.targetId = *(const uint64_t*)(base + stickerOffsets::objectId);
                out.character = *(void**)(base + stickerOffsets::character);
                const auto* head = (const float*)(base + stickerOffsets::headWorldPos);
                const auto* body = (const float*)(base + stickerOffsets::bodyWorldPos);
                out.headX = head[0];
                out.headY = head[1];
                out.headZ = head[2];
                out.bodyX = body[0];
                out.bodyY = body[1];
                out.bodyZ = body[2];
                out.anchorX = *(const int16_t*)(base + stickerOffsets::damageAnchorX);
                out.anchorY = *(const int16_t*)(base + stickerOffsets::damageAnchorY);
                out.valid = true;
                return true;
            }
            __except (EXCEPTION_EXECUTE_HANDLER) {
                out.valid = false;
                return false;
            }
        }

        struct UiOccluder {
            float x1, y1, x2, y2;
        };

        static bool isSolidHudClass(const char* className) {
            for (auto name : g_solidHudWindows) {
                if (strcmp(className, name) == 0) {
                    return true;
                }
            }
            return false;
        }

        // 700.2 x64 RTTI layout (was x86-specific): the vtable is preceded by the 8-byte
        // CompleteObjectLocator pointer; the COL holds 32-bit RVAs (signature, offset, cdOffset,
        // pTypeDescriptor, pClassDescriptor, pSelf) so the type descriptor is at
        // ImageBase + *(uint32_t*)(COL+12), and TypeDescriptor is { void* pVFTable; void* spare;
        // char name[]; } so the class name is inline at TD+0x10.
        // Verified in Test\Pleione.dll: CWindow COL 0x18088FC00 -> TD RVA 0xD13450 -> name at
        // 0x180D13460 = ".?AVCWindow@pleione@@"; CMiniMapView COL 0x180926610 -> name at
        // 0x180D13220 = ".?AVCMiniMapView@pleione@@" (the strings g_solidHudWindows compares).
        static void readClassNameSafe(uintptr_t window, char* out, int size) {
            out[0] = '\0';
            if (g_apis.pleioneBase == 0) {
                return;
            }

            __try {
                auto vtable = *(const uintptr_t*)window;
                auto locator = *(const uintptr_t*)(vtable - sizeof(uintptr_t));
                auto typeRva = *(const uint32_t*)(locator + 12);
                auto name = (const char*)(g_apis.pleioneBase + typeRva + 0x10);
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

        static int readUiOccludersSafe(float interfaceScale, UiOccluder* out, int maxOut) {
            int n = 0;
            if (g_apis.windowMgrSlot == nullptr) {
                return 0;
            }

            __try {
                auto mgr = *g_apis.windowMgrSlot;
                if (mgr == 0) {
                    return 0;
                }

                auto window = *(uintptr_t*)(mgr + windowOffsets::firstWindow);
                for (int i = 0; i < 256 && window != 0 && n < maxOut; ++i) {
                    auto current = window;
                    window = *(uintptr_t*)(current + windowOffsets::nextWindow);

                    if (*(const uint8_t*)(current + windowOffsets::visible) == 0) {
                        continue;
                    }

                    auto x1 = *(const int16_t*)(current + windowOffsets::rectX1);
                    auto y1 = *(const int16_t*)(current + windowOffsets::rectY1);
                    auto x2 = *(const int16_t*)(current + windowOffsets::rectX2);
                    auto y2 = *(const int16_t*)(current + windowOffsets::rectY2);
                    if (x2 <= x1 || y2 <= y1) {
                        continue;
                    }

                    auto c0 = *(const uint32_t*)(current + windowOffsets::color0);
                    auto c1 = *(const uint32_t*)(current + windowOffsets::color1);
                    auto alpha = (c0 >> 24) > (c1 >> 24) ? (c0 >> 24) : (c1 >> 24);
                    // 700.2: baseImage is an 8-byte pointer (CWindow+0xC8; ctor stores a qword 0 and
                    // the dtor frees it as a pointer), so test the full pointer, not a dword.
                    bool transparent = alpha < 0x20 && *(const uintptr_t*)(current + windowOffsets::baseImage) == 0;

                    if (transparent) {
                        char className[64]{};
                        readClassNameSafe(current, className, sizeof(className));
                        if (!isSolidHudClass(className)) {
                            continue;
                        }
                    }

                    out[n++] = UiOccluder{
                        x1 * interfaceScale,
                        y1 * interfaceScale,
                        x2 * interfaceScale,
                        y2 * interfaceScale,
                    };
                }
            }
            __except (EXCEPTION_EXECUTE_HANDLER) {
            }

            return n;
        }

        static long readBexonOption(const wchar_t* name) {
            wchar_t text[16]{};
            DWORD number{};
            DWORD type{};
            DWORD size{ sizeof(text) };

            if (RegGetValueW(HKEY_CURRENT_USER, L"Software\\Nexon\\Mabinogi", name,
                RRF_RT_REG_SZ | RRF_RT_REG_DWORD, &type, text, &size) != ERROR_SUCCESS)
            {
                return 0;
            }

            if (type == REG_DWORD) {
                memcpy(&number, text, sizeof(number));
                return (long)number;
            }

            return wcstol(text, nullptr, 10);
        }

        // ---- Wide Win32 file helpers (Unicode-safe) ----

        static bool readFileBytesW(const fs::path& path, vector<uint8_t>& out, size_t maxBytes = 32u * 1024u * 1024u) {
            out.clear();
            HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
            if (h == INVALID_HANDLE_VALUE) {
                return false;
            }

            LARGE_INTEGER li{};
            if (!GetFileSizeEx(h, &li) || li.QuadPart <= 0 || (uint64_t)li.QuadPart > maxBytes) {
                CloseHandle(h);
                return false;
            }

            out.resize((size_t)li.QuadPart);
            DWORD readTotal = 0;
            BOOL ok = ReadFile(h, out.data(), (DWORD)out.size(), &readTotal, nullptr);
            CloseHandle(h);
            return ok != FALSE && readTotal == out.size();
        }

        static bool writeFileBytesW(const fs::path& path, const void* data, size_t size) {
            HANDLE h = CreateFileW(path.c_str(), GENERIC_WRITE, FILE_SHARE_READ,
                nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
            if (h == INVALID_HANDLE_VALUE) {
                return false;
            }
            DWORD written = 0;
            BOOL ok = size == 0 ? TRUE : WriteFile(h, data, (DWORD)size, &written, nullptr);
            CloseHandle(h);
            return ok != FALSE && written == size;
        }

        static bool writeFileUtf8W(const fs::path& path, const string& content) {
            return writeFileBytesW(path, content.data(), content.size());
        }

        // ---- Loopback HTTP Bridge Helpers (127.0.0.1:47392 — Studio -> KananDamageSkins/) ----

        static constexpr uint16_t kBridgePort = 47392;
        static constexpr size_t kMaxBridgeUploadBytes = 32u * 1024u * 1024u;

        static string urlDecode(const string& in) {
            string out;
            out.reserve(in.size());
            auto hexVal = [](char c) -> int {
                if (c >= '0' && c <= '9') return c - '0';
                if (c >= 'a' && c <= 'f') return c - 'a' + 10;
                if (c >= 'A' && c <= 'F') return c - 'A' + 10;
                return -1;
            };
            for (size_t i = 0; i < in.size(); ++i) {
                if (in[i] == '%' && i + 2 < in.size()) {
                    int hi = hexVal(in[i + 1]);
                    int lo = hexVal(in[i + 2]);
                    if (hi >= 0 && lo >= 0) {
                        out.push_back((char)((hi << 4) | lo));
                        i += 2;
                        continue;
                    }
                }
                out.push_back(in[i] == '+' ? ' ' : in[i]);
            }
            return out;
        }

        static string sanitizeBridgeFilename(const string& raw) {
            string s = urlDecode(raw);
            // Strip any directory component
            auto sl = s.find_last_of("/\\");
            if (sl != string::npos) s = s.substr(sl + 1);
            string out;
            out.reserve(s.size());
            for (unsigned char c : s) {
                if (c < 0x20 || c == '<' || c == '>' || c == ':' || c == '"' ||
                    c == '/' || c == '\\' || c == '|' || c == '?' || c == '*')
                {
                    continue;
                }
                out.push_back((char)c);
            }
            while (!out.empty() && (out.front() == ' ' || out.front() == '.' || out.front() == '_')) out.erase(out.begin());
            while (!out.empty() && (out.back() == ' ' || out.back() == '.')) out.pop_back();
            return out;
        }

        static bool sendAllSock(SOCKET sock, const char* data, size_t len) {
            size_t sent = 0;
            while (sent < len) {
                int n = send(sock, data + sent, (int)min<size_t>(len - sent, 65536u), 0);
                if (n <= 0) return false;
                sent += (size_t)n;
            }
            return true;
        }

        static void sendHttpJson(SOCKET sock, int code, const char* statusText, const string& body) {
            char hdr[640]{};
            int n = sprintf_s(hdr,
                "HTTP/1.1 %d %s\r\n"
                "Content-Type: application/json; charset=utf-8\r\n"
                "Content-Length: %zu\r\n"
                "Access-Control-Allow-Origin: *\r\n"
                "Access-Control-Allow-Methods: GET, POST, OPTIONS\r\n"
                "Access-Control-Allow-Headers: Content-Type\r\n"
                "Access-Control-Allow-Private-Network: true\r\n"
                "Cache-Control: no-store\r\n"
                "Connection: close\r\n\r\n",
                code, statusText, body.size());
            if (n > 0) sendAllSock(sock, hdr, (size_t)n);
            if (!body.empty()) sendAllSock(sock, body.data(), body.size());
        }

        // ---- Color & math helpers ----

        static ImU32 makeImCol(uint32_t rgb, uint8_t a) {
            return IM_COL32((rgb >> 16) & 0xFFu, (rgb >> 8) & 0xFFu, rgb & 0xFFu, a);
        }

        static ImU32 scaleAlpha(ImU32 col, float alphaMul) {
            uint32_t a = (col >> IM_COL32_A_SHIFT) & 0xFFu;
            uint32_t na = (uint32_t)clamp((int)lroundf(a * alphaMul), 0, 255);
            return (col & ~(0xFFu << IM_COL32_A_SHIFT)) | (na << IM_COL32_A_SHIFT);
        }

        static bool parseHexColor(const string& s, uint32_t& outRgb) {
            if (s.empty()) {
                return false;
            }
            size_t pos = 0;
            if (s[0] == '#') {
                pos = 1;
            }
            else if (s.size() >= 2 && s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) {
                pos = 2;
            }
            string hex = s.substr(pos);
            if (hex.size() == 8) {
                // Allow RRGGBBAA or AARRGGBB -> take RRGGBB when #RRGGBBAA
                hex = hex.substr(0, 6);
            }
            if (hex.size() != 6) {
                return false;
            }
            char* endPtr = nullptr;
            unsigned long v = strtoul(hex.c_str(), &endPtr, 16);
            if (endPtr == nullptr || *endPtr != '\0') {
                return false;
            }
            outRgb = (uint32_t)(v & 0xFFFFFFu);
            return true;
        }

        static float clamp01(float x) {
            return x < 0.0f ? 0.0f : (x > 1.0f ? 1.0f : x);
        }

        static float easeOutCubic(float t) {
            t = clamp01(t);
            float u = 1.0f - t;
            return 1.0f - u * u * u;
        }

        static float easeOutBack(float t, float overshoot = 1.70158f) {
            t = clamp01(t);
            float u = t - 1.0f;
            return 1.0f + (overshoot + 1.0f) * u * u * u + overshoot * u * u;
        }

        // ---- CPU RGBA image & DDS/PNG decoding ----

        struct RgbaImage {
            int width{ 0 };
            int height{ 0 };
            vector<uint8_t> pixels; // RGBA8 (width * height * 4)

            bool empty() const {
                return width <= 0 || height <= 0 || pixels.size() < (size_t)width * (size_t)height * 4u;
            }

            void clear() {
                width = 0;
                height = 0;
                pixels.clear();
            }
        };

        static void rgb565ToRgb888(uint16_t c, uint8_t& r, uint8_t& g, uint8_t& b) {
            r = (uint8_t)(((c >> 11) & 31u) * 255u / 31u);
            g = (uint8_t)(((c >> 5) & 63u) * 255u / 63u);
            b = (uint8_t)((c & 31u) * 255u / 31u);
        }

        static bool decodeDdsRgba(const uint8_t* bytes, size_t size, RgbaImage& out) {
            out.clear();
            constexpr size_t headerSize = 128;
            if (bytes == nullptr || size < headerSize || memcmp(bytes, "DDS ", 4) != 0) {
                return false;
            }

            uint32_t height{}, width{}, pfFlags{}, bpp{}, rm{}, gm{}, bm{}, am{};
            char fourcc[4]{};
            memcpy(&height, bytes + 12, 4);
            memcpy(&width, bytes + 16, 4);
            memcpy(&pfFlags, bytes + 80, 4);
            memcpy(fourcc, bytes + 84, 4);
            memcpy(&bpp, bytes + 88, 4);
            memcpy(&rm, bytes + 92, 4);
            memcpy(&gm, bytes + 96, 4);
            memcpy(&bm, bytes + 100, 4);
            memcpy(&am, bytes + 104, 4);

            if (width == 0 || height == 0 || width > (uint32_t)kMaxAtlasDim || height > (uint32_t)kMaxAtlasDim) {
                return false;
            }

            const bool hasFourCC = (pfFlags & 0x4u) != 0;
            const bool isDxt1 = hasFourCC && memcmp(fourcc, "DXT1", 4) == 0;
            const bool isDxt3 = hasFourCC && memcmp(fourcc, "DXT3", 4) == 0;
            const bool isDxt5 = hasFourCC && memcmp(fourcc, "DXT5", 4) == 0;
            const bool isA1R5G5B5 = !hasFourCC && bpp == 16 && rm == 0x7C00u && gm == 0x03E0u && bm == 0x001Fu && am == 0x8000u;
            const bool isA8R8G8B8 = !hasFourCC && bpp == 32 && rm == 0x00FF0000u && gm == 0x0000FF00u && bm == 0x000000FFu;

            if (!isDxt1 && !isDxt3 && !isDxt5 && !isA1R5G5B5 && !isA8R8G8B8) {
                return false;
            }

            const uint8_t* src = bytes + headerSize;
            out.width = (int)width;
            out.height = (int)height;
            out.pixels.assign((size_t)width * (size_t)height * 4u, 0);

            if (isDxt1 || isDxt3 || isDxt5) {
                const uint32_t bxCount = max(1u, (width + 3u) / 4u);
                const uint32_t byCount = max(1u, (height + 3u) / 4u);
                const uint32_t blockSize = isDxt1 ? 8u : 16u;
                if (size < headerSize + (size_t)bxCount * (size_t)byCount * blockSize) {
                    out.clear();
                    return false;
                }

                for (uint32_t by = 0; by < byCount; ++by) {
                    for (uint32_t bx = 0; bx < bxCount; ++bx) {
                        const uint8_t* blk = src + ((size_t)by * bxCount + bx) * blockSize;
                        uint8_t alphas[16]{};

                        if (isDxt3) {
                            for (int i = 0; i < 8; ++i) {
                                uint8_t b = blk[i];
                                alphas[i * 2 + 0] = (uint8_t)((b & 0x0Fu) * 17u);
                                alphas[i * 2 + 1] = (uint8_t)(((b >> 4) & 0x0Fu) * 17u);
                            }
                        }
                        else if (isDxt5) {
                            uint8_t a0 = blk[0];
                            uint8_t a1 = blk[1];
                            uint8_t ap[8]{ a0, a1, 0, 0, 0, 0, 0, 0 };
                            if (a0 > a1) {
                                ap[2] = (uint8_t)((6 * a0 + 1 * a1 + 3) / 7);
                                ap[3] = (uint8_t)((5 * a0 + 2 * a1 + 3) / 7);
                                ap[4] = (uint8_t)((4 * a0 + 3 * a1 + 3) / 7);
                                ap[5] = (uint8_t)((3 * a0 + 4 * a1 + 3) / 7);
                                ap[6] = (uint8_t)((2 * a0 + 5 * a1 + 3) / 7);
                                ap[7] = (uint8_t)((1 * a0 + 6 * a1 + 3) / 7);
                            }
                            else {
                                ap[2] = (uint8_t)((4 * a0 + 1 * a1 + 2) / 5);
                                ap[3] = (uint8_t)((3 * a0 + 2 * a1 + 2) / 5);
                                ap[4] = (uint8_t)((2 * a0 + 3 * a1 + 2) / 5);
                                ap[5] = (uint8_t)((1 * a0 + 4 * a1 + 2) / 5);
                                ap[6] = 0;
                                ap[7] = 255;
                            }
                            uint64_t abits = 0;
                            for (int i = 0; i < 6; ++i) {
                                abits |= (uint64_t)blk[2 + i] << (8 * i);
                            }
                            for (int i = 0; i < 16; ++i) {
                                alphas[i] = ap[(abits >> (3 * i)) & 7u];
                            }
                        }

                        const uint8_t* cblk = isDxt1 ? blk : (blk + 8);
                        uint16_t c0{}, c1{};
                        uint32_t cbits{};
                        memcpy(&c0, cblk, 2);
                        memcpy(&c1, cblk + 2, 2);
                        memcpy(&cbits, cblk + 4, 4);

                        uint8_t r0, g0, b0, r1, g1, b1;
                        rgb565ToRgb888(c0, r0, g0, b0);
                        rgb565ToRgb888(c1, r1, g1, b1);

                        uint8_t pal[4][4]{};
                        pal[0][0] = r0; pal[0][1] = g0; pal[0][2] = b0; pal[0][3] = 255;
                        pal[1][0] = r1; pal[1][1] = g1; pal[1][2] = b1; pal[1][3] = 255;

                        if (!isDxt1 || c0 > c1) {
                            pal[2][0] = (uint8_t)((2 * r0 + r1 + 1) / 3);
                            pal[2][1] = (uint8_t)((2 * g0 + g1 + 1) / 3);
                            pal[2][2] = (uint8_t)((2 * b0 + b1 + 1) / 3);
                            pal[2][3] = 255;
                            pal[3][0] = (uint8_t)((r0 + 2 * r1 + 1) / 3);
                            pal[3][1] = (uint8_t)((g0 + 2 * g1 + 1) / 3);
                            pal[3][2] = (uint8_t)((b0 + 2 * b1 + 1) / 3);
                            pal[3][3] = 255;
                        }
                        else {
                            pal[2][0] = (uint8_t)((r0 + r1) / 2);
                            pal[2][1] = (uint8_t)((g0 + g1) / 2);
                            pal[2][2] = (uint8_t)((b0 + b1) / 2);
                            pal[2][3] = 255;
                            pal[3][0] = 0; pal[3][1] = 0; pal[3][2] = 0; pal[3][3] = 0;
                        }

                        for (uint32_t py = 0; py < 4; ++py) {
                            uint32_t y = by * 4 + py;
                            if (y >= height) continue;
                            for (uint32_t px = 0; px < 4; ++px) {
                                uint32_t x = bx * 4 + px;
                                if (x >= width) continue;
                                uint32_t idx = py * 4 + px;
                                uint32_t code = (cbits >> (idx * 2)) & 3u;
                                uint8_t* dst = &out.pixels[((size_t)y * width + x) * 4u];
                                dst[0] = pal[code][0];
                                dst[1] = pal[code][1];
                                dst[2] = pal[code][2];
                                dst[3] = isDxt1 ? pal[code][3] : alphas[idx];
                            }
                        }
                    }
                }
                return true;
            }

            const uint32_t bytesPerPx = bpp / 8;
            if (size < headerSize + (size_t)width * (size_t)height * bytesPerPx) {
                out.clear();
                return false;
            }

            for (uint32_t y = 0; y < height; ++y) {
                for (uint32_t x = 0; x < width; ++x) {
                    uint8_t* dst = &out.pixels[((size_t)y * width + x) * 4u];
                    if (isA1R5G5B5) {
                        uint16_t p{};
                        memcpy(&p, src + ((size_t)y * width + x) * 2u, 2);
                        dst[0] = (uint8_t)(((p >> 10) & 31u) * 255u / 31u);
                        dst[1] = (uint8_t)(((p >> 5) & 31u) * 255u / 31u);
                        dst[2] = (uint8_t)((p & 31u) * 255u / 31u);
                        dst[3] = (p & 0x8000u) ? 255 : 0;
                    }
                    else {
                        uint32_t p{};
                        memcpy(&p, src + ((size_t)y * width + x) * 4u, 4);
                        dst[0] = (uint8_t)((p >> 16) & 0xFFu);
                        dst[1] = (uint8_t)((p >> 8) & 0xFFu);
                        dst[2] = (uint8_t)(p & 0xFFu);
                        dst[3] = am == 0 ? 255 : (uint8_t)((p >> 24) & 0xFFu);
                    }
                }
            }
            return true;
        }

        static bool decodeImageMemory(const uint8_t* data, size_t size, RgbaImage& out) {
            out.clear();
            if (data == nullptr || size < 8) {
                return false;
            }

            if (size >= 128 && memcmp(data, "DDS ", 4) == 0) {
                return decodeDdsRgba(data, size, out);
            }

            int w = 0, h = 0, comp = 0;
            unsigned char* decoded = stbi_load_from_memory(data, (int)size, &w, &h, &comp, 4);
            if (decoded == nullptr) {
                return false;
            }

            if (w <= 0 || h <= 0 || w > kMaxAtlasDim || h > kMaxAtlasDim) {
                stbi_image_free(decoded);
                return false;
            }

            out.width = w;
            out.height = h;
            out.pixels.assign(decoded, decoded + (size_t)w * (size_t)h * 4u);
            stbi_image_free(decoded);
            return true;
        }

        static bool loadImageFileW(const fs::path& path, RgbaImage& out) {
            out.clear();
            vector<uint8_t> bytes;
            if (!readFileBytesW(path, bytes)) {
                return false;
            }
            return decodeImageMemory(bytes.data(), bytes.size(), out);
        }

        // ---- Unified Folder / ZIP Skin Source ----

        static string normalizeRelPath(string s) {
            for (char& c : s) {
                if (c == '\\') c = '/';
                else c = (char)tolower((unsigned char)c);
            }
            while (!s.empty() && s.front() == '/') s.erase(s.begin());
            while (s.size() >= 2 && s[0] == '.' && s[1] == '/') s.erase(0, 2);
            while (!s.empty() && s.back() == '/') s.pop_back();
            return s;
        }

        static string baseFilename(const string& rel) {
            string n = normalizeRelPath(rel);
            auto pos = n.find_last_of('/');
            return pos == string::npos ? n : n.substr(pos + 1);
        }

        class SkinSource {
        public:
            SkinSource() = default;
            ~SkinSource() { close(); }

            SkinSource(const SkinSource&) = delete;
            SkinSource& operator=(const SkinSource&) = delete;

            void close() {
                if (m_zipOpen) {
                    mz_zip_reader_end(&m_zip);
                    m_zipOpen = false;
                }
                m_zipFiles.clear();
                m_zipBytes.clear();
                m_isZip = false;
            }

            bool openFolder(const fs::path& dir) {
                close();
                error_code ec;
                if (dir.empty() || !fs::exists(dir, ec) || !fs::is_directory(dir, ec)) {
                    return false;
                }
                m_root = dir;
                m_isZip = false;
                return true;
            }

            bool openZip(const fs::path& zipPath) {
                close();
                if (!readFileBytesW(zipPath, m_zipBytes, 64u * 1024u * 1024u) || m_zipBytes.size() < 22) {
                    return false;
                }

                memset(&m_zip, 0, sizeof(m_zip));
                if (!mz_zip_reader_init_mem(&m_zip, m_zipBytes.data(), m_zipBytes.size(), 0)) {
                    m_zipBytes.clear();
                    return false;
                }

                m_zipOpen = true;
                m_isZip = true;
                m_root = zipPath;

                const mz_uint count = mz_zip_reader_get_num_files(&m_zip);
                vector<pair<string, mz_uint>> rawEntries;
                rawEntries.reserve(count);

                string commonTop;
                bool commonValid = true;

                for (mz_uint i = 0; i < count; ++i) {
                    if (mz_zip_reader_is_file_a_directory(&m_zip, i)) {
                        continue;
                    }
                    mz_zip_archive_file_stat st{};
                    if (!mz_zip_reader_file_stat(&m_zip, i, &st)) {
                        continue;
                    }
                    string p = normalizeRelPath(st.m_filename);
                    if (p.empty() || p.find("..") != string::npos) {
                        continue;
                    }
                    // Skip macOS archive metadata
                    if (p.rfind("__macosx/", 0) == 0) {
                        continue;
                    }
                    rawEntries.emplace_back(p, i);

                    auto slash = p.find('/');
                    if (slash == string::npos) {
                        commonValid = false;
                    }
                    else if (commonValid) {
                        string top = p.substr(0, slash);
                        if (commonTop.empty()) commonTop = top;
                        else if (commonTop != top) commonValid = false;
                    }
                }

                // Strip single wrapping root folder (unless it is "data/" from an official Mabi pack tree)
                const bool stripPrefix = commonValid && !commonTop.empty() && commonTop != "data";
                const size_t stripLen = stripPrefix ? (commonTop.size() + 1) : 0;

                for (const auto& kv : rawEntries) {
                    string key = stripPrefix && kv.first.size() > stripLen ? kv.first.substr(stripLen) : kv.first;
                    m_zipFiles[key] = kv.second;
                }

                return !m_zipFiles.empty();
            }

            bool openAuto(const fs::path& path, bool isZip) {
                return isZip ? openZip(path) : openFolder(path);
            }

            bool exists(const string& rel) const {
                string key = normalizeRelPath(rel);
                if (key.empty()) return false;
                if (m_isZip) {
                    return m_zipFiles.find(key) != m_zipFiles.end();
                }
                error_code ec;
                fs::path p = m_root / widen(key);
                return fs::exists(p, ec) && fs::is_regular_file(p, ec);
            }

            bool hasAnyUnder(const string& dirRel) const {
                string key = normalizeRelPath(dirRel);
                if (m_isZip) {
                    string prefix = (key.empty() || key == ".") ? "" : (key + "/");
                    for (const auto& kv : m_zipFiles) {
                        if (prefix.empty() || kv.first.rfind(prefix, 0) == 0) {
                            return true;
                        }
                    }
                    return false;
                }
                error_code ec;
                fs::path p = (key.empty() || key == ".") ? m_root : (m_root / widen(key));
                return fs::exists(p, ec) && fs::is_directory(p, ec);
            }

            bool readFile(const string& rel, vector<uint8_t>& out) const {
                out.clear();
                string key = normalizeRelPath(rel);
                if (key.empty()) return false;
                if (m_isZip) {
                    auto it = m_zipFiles.find(key);
                    if (it == m_zipFiles.end()) return false;
                    size_t sz = 0;
                    void* mem = mz_zip_reader_extract_to_heap((mz_zip_archive*)&m_zip, it->second, &sz, 0);
                    if (mem == nullptr || sz == 0 || sz > 32u * 1024u * 1024u) {
                        if (mem != nullptr) mz_free(mem);
                        return false;
                    }
                    out.assign((const uint8_t*)mem, (const uint8_t*)mem + sz);
                    mz_free(mem);
                    return true;
                }
                return readFileBytesW(m_root / widen(key), out);
            }

            bool loadImage(const string& rel, RgbaImage& out) const {
                vector<uint8_t> bytes;
                if (!readFile(rel, bytes)) {
                    return false;
                }
                return decodeImageMemory(bytes.data(), bytes.size(), out);
            }

            // Resolves official Mabi ImgPath (e.g. "data/gfx/gui/GUI_damageskin_1.dds") across nested or flat layouts
            bool loadMabiAsset(const string& imgPath, RgbaImage& out) const {
                string norm = normalizeRelPath(imgPath);
                if (norm.empty()) return false;

                vector<string> candidates;
                candidates.push_back(norm);
                if (norm.rfind("data/", 0) == 0) {
                    candidates.push_back(norm.substr(5));
                }
                string base = baseFilename(norm);
                candidates.push_back(base);
                candidates.push_back("gfx/gui/" + base);
                candidates.push_back("data/gfx/gui/" + base);

                // Also allow .png replacement of .dds for artists editing official sheets as PNG
                if (base.size() > 4 && base.substr(base.size() - 4) == ".dds") {
                    string pngBase = base.substr(0, base.size() - 4) + ".png";
                    candidates.push_back(pngBase);
                    candidates.push_back("gfx/gui/" + pngBase);
                }

                for (const auto& c : candidates) {
                    if (loadImage(c, out)) {
                        return true;
                    }
                }
                return false;
            }

            bool findFileByBasename(const string& nameLower, string& outRel) const {
                if (m_isZip) {
                    for (const auto& kv : m_zipFiles) {
                        if (baseFilename(kv.first) == nameLower) {
                            outRel = kv.first;
                            return true;
                        }
                    }
                    return false;
                }
                static const char* prefixes[] = { "", "data/db/", "db/" };
                for (const char* pfx : prefixes) {
                    string cand = string(pfx) + nameLower;
                    if (exists(cand)) {
                        outRel = cand;
                        return true;
                    }
                }
                return false;
            }

            bool findFirstByExtension(const string& extLower, string& outRel) const {
                if (m_isZip) {
                    for (const auto& kv : m_zipFiles) {
                        if (kv.first.size() > extLower.size() &&
                            kv.first.compare(kv.first.size() - extLower.size(), extLower.size(), extLower) == 0)
                        {
                            outRel = kv.first;
                            return true;
                        }
                    }
                    return false;
                }
                error_code ec;
                if (!fs::exists(m_root, ec) || !fs::is_directory(m_root, ec)) {
                    return false;
                }
                for (const auto& entry : fs::directory_iterator(m_root, ec)) {
                    if (ec || !entry.is_regular_file()) continue;
                    string ext = narrow(entry.path().extension().wstring());
                    transform(ext.begin(), ext.end(), ext.begin(), [](unsigned char c) { return (char)tolower(c); });
                    if (ext == extLower) {
                        outRel = narrow(entry.path().filename().wstring());
                        return true;
                    }
                }
                return false;
            }

        private:
            fs::path m_root;
            bool m_isZip{ false };
            vector<uint8_t> m_zipBytes;
            mz_zip_archive m_zip{};
            bool m_zipOpen{ false };
            unordered_map<string, mz_uint> m_zipFiles;
        };

        // ---- Official Mabinogi DamageSkinDesc.xml parser (UTF-16LE / UTF-16BE / UTF-8) ----

        struct OfficialDecoDesc {
            bool valid{ false };
            string imgPath;
            string renderingMethod;
            int x{ 0 }, y{ 0 };
            int origW{ 48 }, origH{ 56 };
            int inGameW{ 32 }, inGameH{ 37 };
            int offsetX{ 0 }, offsetY{ 0 };
        };

        struct OfficialSkinDesc {
            int id{ 0 };
            string name;
            string imgPath;
            string renderingMethod;
            int x{ 0 }, y{ 0 };
            int origW{ 48 }, origH{ 56 };
            int inGameW{ 34 }, inGameH{ 40 };
            int widthSpaceOffset{ -10 };
            OfficialDecoDesc frontDeco;
            OfficialDecoDesc backDeco;
        };

        static string decodeXmlBytesToUtf8(const vector<uint8_t>& bytes) {
            if (bytes.size() >= 2 && bytes[0] == 0xFF && bytes[1] == 0xFE) {
                int wlen = (int)((bytes.size() - 2) / 2);
                if (wlen <= 0) return {};
                int needed = WideCharToMultiByte(CP_UTF8, 0, (const wchar_t*)(bytes.data() + 2), wlen, nullptr, 0, nullptr, nullptr);
                if (needed <= 0) return {};
                string out((size_t)needed, '\0');
                WideCharToMultiByte(CP_UTF8, 0, (const wchar_t*)(bytes.data() + 2), wlen, out.data(), needed, nullptr, nullptr);
                return out;
            }
            if (bytes.size() >= 2 && bytes[0] == 0xFE && bytes[1] == 0xFF) {
                size_t wlen = (bytes.size() - 2) / 2;
                wstring tmp(wlen, L'\0');
                for (size_t i = 0; i < wlen; ++i) {
                    tmp[i] = (wchar_t)(((uint16_t)bytes[2 + i * 2] << 8) | bytes[2 + i * 2 + 1]);
                }
                return narrow(tmp);
            }
            if (bytes.size() >= 3 && bytes[0] == 0xEF && bytes[1] == 0xBB && bytes[2] == 0xBF) {
                return string((const char*)bytes.data() + 3, bytes.size() - 3);
            }
            return string((const char*)bytes.data(), bytes.size());
        }

        static bool extractXmlAttrCI(const string& tag, const char* attrName, string& outVal) {
            const size_t nameLen = strlen(attrName);
            size_t pos = 0;
            while (pos + nameLen < tag.size()) {
                size_t hit = string::npos;
                for (size_t i = pos; i + nameLen < tag.size(); ++i) {
                    if (i > 0 && !isspace((unsigned char)tag[i - 1])) continue;
                    bool eq = true;
                    for (size_t k = 0; k < nameLen; ++k) {
                        if (tolower((unsigned char)tag[i + k]) != tolower((unsigned char)attrName[k])) {
                            eq = false;
                            break;
                        }
                    }
                    if (eq) {
                        hit = i + nameLen;
                        break;
                    }
                }
                if (hit == string::npos) return false;
                while (hit < tag.size() && isspace((unsigned char)tag[hit])) ++hit;
                if (hit >= tag.size() || tag[hit] != '=') { pos = hit; continue; }
                ++hit;
                while (hit < tag.size() && isspace((unsigned char)tag[hit])) ++hit;
                if (hit >= tag.size() || (tag[hit] != '"' && tag[hit] != '\'')) { pos = hit; continue; }
                char q = tag[hit++];
                size_t valStart = hit;
                while (hit < tag.size() && tag[hit] != q) ++hit;
                outVal = tag.substr(valStart, hit - valStart);
                return true;
            }
            return false;
        }

        static int extractXmlIntCI(const string& tag, const char* attrName, int defVal) {
            string s;
            if (!extractXmlAttrCI(tag, attrName, s) || s.empty()) {
                return defVal;
            }
            return atoi(s.c_str());
        }

        static vector<OfficialSkinDesc> parseOfficialDamageSkinXml(const vector<uint8_t>& rawBytes) {
            vector<OfficialSkinDesc> results;
            string xml = decodeXmlBytesToUtf8(rawBytes);
            if (xml.empty()) {
                return results;
            }

            // Strip XML comments <!-- ... -->
            size_t cPos = 0;
            while ((cPos = xml.find("<!--", cPos)) != string::npos) {
                size_t cEnd = xml.find("-->", cPos + 4);
                if (cEnd == string::npos) {
                    xml.erase(cPos);
                    break;
                }
                xml.erase(cPos, (cEnd + 3) - cPos);
            }

            size_t pos = 0;
            while (pos < xml.size()) {
                size_t lt = xml.find('<', pos);
                if (lt == string::npos) break;
                size_t gt = xml.find('>', lt + 1);
                if (gt == string::npos) break;

                string tag = xml.substr(lt + 1, gt - lt - 1);
                pos = gt + 1;

                // Match <Skin ...>
                if (tag.size() >= 4 && _strnicmp(tag.c_str(), "Skin", 4) == 0 &&
                    (tag.size() == 4 || isspace((unsigned char)tag[4]) || tag[4] == '/'))
                {
                    OfficialSkinDesc desc{};
                    desc.id = extractXmlIntCI(tag, "ID", (int)results.size() + 1);
                    extractXmlAttrCI(tag, "Name", desc.name);
                    extractXmlAttrCI(tag, "ImgPath", desc.imgPath);
                    extractXmlAttrCI(tag, "RenderingMethod", desc.renderingMethod);
                    desc.x = extractXmlIntCI(tag, "XOnLayer", 0);
                    desc.y = extractXmlIntCI(tag, "YOnLayer", 0);
                    desc.origW = clamp(extractXmlIntCI(tag, "OriginalWidth", 48), 8, 512);
                    desc.origH = clamp(extractXmlIntCI(tag, "OriginalHeight", 56), 8, 512);
                    desc.inGameW = clamp(extractXmlIntCI(tag, "InGameWidth", 34), 8, 256);
                    desc.inGameH = clamp(extractXmlIntCI(tag, "InGameHeight", 40), 8, 256);
                    desc.widthSpaceOffset = clamp(extractXmlIntCI(tag, "WidthSpaceOffset", -10), -64, 64);

                    // Parse nested <Decoration ... /> up to </Skin> if not self-closing
                    bool selfClosing = !tag.empty() && tag.back() == '/';
                    if (!selfClosing) {
                        size_t closeSkin = xml.find("</Skin>", pos);
                        if (closeSkin == string::npos) closeSkin = xml.find("</skin>", pos);
                        size_t blockEnd = (closeSkin != string::npos) ? closeSkin : xml.size();

                        size_t dPos = pos;
                        while (dPos < blockEnd) {
                            size_t dlt = xml.find('<', dPos);
                            if (dlt == string::npos || dlt >= blockEnd) break;
                            size_t dgt = xml.find('>', dlt + 1);
                            if (dgt == string::npos || dgt > blockEnd) break;
                            string dtag = xml.substr(dlt + 1, dgt - dlt - 1);
                            dPos = dgt + 1;

                            if (dtag.size() >= 10 && _strnicmp(dtag.c_str(), "Decoration", 10) == 0 &&
                                (dtag.size() == 10 || isspace((unsigned char)dtag[10]) || dtag[10] == '/'))
                            {
                                string decoImg;
                                if (!extractXmlAttrCI(dtag, "ImgPath", decoImg) || decoImg.empty()) {
                                    continue; // e.g. Skin ID 29 has empty <Decoration Position="front" />
                                }
                                string where;
                                extractXmlAttrCI(dtag, "Position", where);
                                OfficialDecoDesc d{};
                                d.valid = true;
                                d.imgPath = decoImg;
                                extractXmlAttrCI(dtag, "RenderingMethod", d.renderingMethod);
                                d.x = extractXmlIntCI(dtag, "XOnLayer", 0);
                                d.y = extractXmlIntCI(dtag, "YOnLayer", 0);
                                d.origW = clamp(extractXmlIntCI(dtag, "OriginalWidth", 48), 8, 512);
                                d.origH = clamp(extractXmlIntCI(dtag, "OriginalHeight", 56), 8, 512);
                                d.inGameW = clamp(extractXmlIntCI(dtag, "InGameWidth", 32), 8, 256);
                                d.inGameH = clamp(extractXmlIntCI(dtag, "InGameHeight", 37), 8, 256);
                                d.offsetX = clamp(extractXmlIntCI(dtag, "ScreenOffsetX", 0), -128, 128);
                                d.offsetY = clamp(extractXmlIntCI(dtag, "ScreenOffsetY", 0), -128, 128);

                                if (_stricmp(where.c_str(), "back") == 0) {
                                    desc.backDeco = d;
                                }
                                else {
                                    desc.frontDeco = d;
                                }
                            }
                        }

                        if (closeSkin != string::npos) {
                            pos = closeSkin + 7;
                        }
                    }

                    if (!desc.imgPath.empty()) {
                        results.push_back(move(desc));
                    }
                }
            }

            return results;
        }

        // ---- Skin, Glyph, and Atlas types ----

        enum class StyleSlot : int {
            Normal = 0,
            Crit,
            Pet,
            PetCrit,
            Incoming,
            IncomingCrit,
            ManaShield,
            DoT,
            Other,
            OtherCrit,
            Count
        };

        enum class AnimPreset : int {
            MapleBounce = 0,
            ModernMabi,
            MabiClassic,
            ArcFountain
        };

        enum class StackMode : int {
            SkinDefault = 0,
            MapleCascade,
            FanArc,
            ClassicOverlap
        };

        enum class CritBurstStyle : int {
            None = 0,
            Starburst,
            DiagonalSlash,
            NeonRing,
            Custom
        };

        enum class SkinKind : int {
            BuiltinClassicNative = 0,
            CustomFont,
            CustomStrip,
            CustomLoose,
            OfficialMabi
        };

        struct SlotPalette {
            uint32_t topRgb{ 0xFFF6A8 };
            uint32_t midRgb{ 0xFFA61E };
            uint32_t botRgb{ 0xE85200 };
            uint32_t outlineRgb{ 0x4A1A06 };
            float scaleMul{ 1.0f };
            float opacityMul{ 1.0f };
            bool tintable{ true };
            bool hasCustomSet{ false };
            int glyphSetIndex{ 0 };
        };

        struct AtlasSprite {
            bool valid{ false };
            float u0{ 0.0f }, v0{ 0.0f }, u1{ 0.0f }, v1{ 0.0f };
            float w{ 0.0f }, h{ 0.0f };
            float offsetX{ 0.0f };
            float offsetY{ 0.0f }; // distance above baseline to top of sprite
        };

        struct GlyphEntry {
            bool valid{ false };
            AtlasSprite fill;
            AtlasSprite outline;
            float advanceX{ 0.0f };
        };

        struct GlyphSet {
            unordered_map<char, GlyphEntry> glyphs;
            float baseHeight{ 56.0f }; // typical digit ascent above baseline
            float avgWidth{ 36.0f };
            bool precolored{ false };  // true for painted PNGs; false for tintable gradient/font glyphs
        };

        struct DecoSpec {
            AtlasSprite sprite;
            float inGameW{ 32.0f };
            float inGameH{ 37.0f };
            float offsetX{ 0.0f };
            float offsetY{ 0.0f };
            bool additive{ false };
            bool behind{ false };
            bool critOnly{ false };
        };

        struct SkinMetadata {
            string id;
            string name;
            string groupName;
            SkinKind kind{ SkinKind::BuiltinClassicNative };
            fs::path sourcePath;
            bool isZip{ false };
            bool isBuiltin{ true };
            bool isOfficialPack{ false };
            OfficialSkinDesc officialDesc;
        };

        struct CompiledSkin {
            string id;
            string name;
            AnimPreset animPreset{ AnimPreset::MapleBounce };
            StackMode defaultStack{ StackMode::MapleCascade };
            CritBurstStyle critBurstStyle{ CritBurstStyle::Starburst };
            string critBadgeText;
            float baseScale{ 1.0f };
            float firstDigitScale{ 1.0f };
            float glyphSpacing{ -0.06f }; // fraction of avg digit width
            float durationMs{ 1020.0f };
            float risePx{ 54.0f };
            float shadowOffsetX{ 2.5f };
            float shadowOffsetY{ 3.5f };
            float shadowAlpha{ 0.45f };
            bool useAdditiveCritBurst{ true };
            bool usedNativeInterfaceDds{ false };
            bool digitsAdditive{ false };

            array<SlotPalette, (size_t)StyleSlot::Count> slots{};
            vector<GlyphSet> glyphSets;
            GlyphSet labelFont; // uppercase A-Z, 0-9, space, !, - for Finish / Critical badges
            AtlasSprite burstStarburst;
            AtlasSprite burstSlash;
            AtlasSprite burstNeon;
            AtlasSprite burstCustom;
            DecoSpec frontDeco;
            DecoSpec backDeco;
            DecoSpec behindDeco;

            IDirect3DTexture9* texture{ nullptr };
            int atlasWidth{ 0 };
            int atlasHeight{ 0 };
            string loadNote;

            void releaseTexture() {
                if (texture != nullptr) {
                    texture->Release();
                    texture = nullptr;
                }
            }
        };

        // ---- Simple Shelf Atlas Packer (RGBA8 -> D3DPOOL_MANAGED texture) ----

        class AtlasPacker {
        public:
            explicit AtlasPacker(int width = 1024)
                : m_width(width), m_height(256)
            {
                m_pixels.assign((size_t)m_width * (size_t)m_height * 4u, 0);
            }

            struct PackedRect {
                int x{ 0 }, y{ 0 }, w{ 0 }, h{ 0 };
                bool ok{ false };
            };

            PackedRect addRgba(const uint8_t* rgba, int w, int h) {
                if (rgba == nullptr || w <= 0 || h <= 0) {
                    return {};
                }

                const int pw = w + kAtlasGutter * 2;
                const int ph = h + kAtlasGutter * 2;

                if (pw > m_width) {
                    if (!growWidth(nextPow2(pw))) {
                        return {};
                    }
                }

                if (m_cursorX + pw > m_width) {
                    m_cursorX = 0;
                    m_cursorY += m_shelfH;
                    m_shelfH = 0;
                }

                if (m_cursorY + ph > m_height) {
                    int newH = nextPow2(m_cursorY + ph);
                    if (newH > kMaxAtlasDim) {
                        if (m_width < kMaxAtlasDim && growWidth(min(kMaxAtlasDim, m_width * 2))) {
                            // Retry on widened canvas
                            return addRgba(rgba, w, h);
                        }
                        return {};
                    }
                    m_height = newH;
                    m_pixels.resize((size_t)m_width * (size_t)m_height * 4u, 0);
                }

                const int dstX = m_cursorX + kAtlasGutter;
                const int dstY = m_cursorY + kAtlasGutter;

                for (int row = 0; row < h; ++row) {
                    memcpy(
                        &m_pixels[((size_t)(dstY + row) * m_width + dstX) * 4u],
                        rgba + (size_t)row * w * 4u,
                        (size_t)w * 4u);
                }

                m_cursorX += pw;
                if (ph > m_shelfH) {
                    m_shelfH = ph;
                }

                return PackedRect{ dstX, dstY, w, h, true };
            }

            PackedRect addGrayMaskWhite(const uint8_t* gray, int pitch, int w, int h) {
                if (gray == nullptr || w <= 0 || h <= 0) {
                    return {};
                }
                vector<uint8_t> rgba((size_t)w * (size_t)h * 4u, 255);
                for (int y = 0; y < h; ++y) {
                    const uint8_t* srcRow = gray + y * pitch;
                    uint8_t* dstRow = &rgba[(size_t)y * w * 4u];
                    for (int x = 0; x < w; ++x) {
                        dstRow[x * 4 + 0] = 255;
                        dstRow[x * 4 + 1] = 255;
                        dstRow[x * 4 + 2] = 255;
                        dstRow[x * 4 + 3] = srcRow[x];
                    }
                }
                return addRgba(rgba.data(), w, h);
            }

            void finalizeSprite(const PackedRect& r, float offX, float offY, AtlasSprite& out) const {
                if (!r.ok || m_width <= 0 || m_height <= 0) {
                    out = AtlasSprite{};
                    return;
                }
                out.valid = true;
                out.u0 = (float)r.x / (float)m_width;
                out.v0 = (float)r.y / (float)m_height;
                out.u1 = (float)(r.x + r.w) / (float)m_width;
                out.v1 = (float)(r.y + r.h) / (float)m_height;
                out.w = (float)r.w;
                out.h = (float)r.h;
                out.offsetX = offX;
                out.offsetY = offY;
            }

            IDirect3DTexture9* upload(IDirect3DDevice9* device, int& outW, int& outH) const {
                outW = m_width;
                outH = m_height;
                if (device == nullptr || m_width <= 0 || m_height <= 0) {
                    return nullptr;
                }

                IDirect3DTexture9* tex = nullptr;
                if (FAILED(device->CreateTexture((UINT)m_width, (UINT)m_height, 1, 0,
                    D3DFMT_A8R8G8B8, D3DPOOL_MANAGED, &tex, nullptr)) || tex == nullptr)
                {
                    return nullptr;
                }

                D3DLOCKED_RECT locked{};
                if (FAILED(tex->LockRect(0, &locked, nullptr, 0))) {
                    tex->Release();
                    return nullptr;
                }

                for (int y = 0; y < m_height; ++y) {
                    auto* dst = (uint32_t*)((uint8_t*)locked.pBits + y * locked.Pitch);
                    const uint8_t* src = &m_pixels[(size_t)y * m_width * 4u];
                    for (int x = 0; x < m_width; ++x) {
                        uint32_t r = src[x * 4 + 0];
                        uint32_t g = src[x * 4 + 1];
                        uint32_t b = src[x * 4 + 2];
                        uint32_t a = src[x * 4 + 3];
                        dst[x] = (a << 24) | (r << 16) | (g << 8) | b;
                    }
                }

                tex->UnlockRect(0);
                return tex;
            }

            int width() const { return m_width; }
            int height() const { return m_height; }

        private:
            static int nextPow2(int v) {
                int p = 64;
                while (p < v && p < kMaxAtlasDim) {
                    p <<= 1;
                }
                return min(p, kMaxAtlasDim);
            }

            bool growWidth(int newW) {
                if (newW <= m_width || newW > kMaxAtlasDim) {
                    return false;
                }
                vector<uint8_t> next((size_t)newW * (size_t)m_height * 4u, 0);
                for (int y = 0; y < m_height; ++y) {
                    memcpy(&next[(size_t)y * newW * 4u], &m_pixels[(size_t)y * m_width * 4u], (size_t)m_width * 4u);
                }
                m_pixels.swap(next);
                m_width = newW;
                return true;
            }

            int m_width{ 1024 };
            int m_height{ 256 };
            int m_cursorX{ 0 };
            int m_cursorY{ 0 };
            int m_shelfH{ 0 };
            vector<uint8_t> m_pixels;
        };

        // ---- Procedural Crit Burst Sprites (baked once into SkinAtlas) ----

        static AtlasPacker::PackedRect packProceduralStarburst(AtlasPacker& packer) {
            constexpr int S = 160;
            vector<uint8_t> img((size_t)S * S * 4u, 0);
            const float cx = S * 0.5f;
            const float cy = S * 0.5f;
            const float maxR = S * 0.47f;

            for (int y = 0; y < S; ++y) {
                for (int x = 0; x < S; ++x) {
                    const float dx = (x + 0.5f) - cx;
                    const float dy = (y + 0.5f) - cy;
                    const float dist = sqrtf(dx * dx + dy * dy);
                    const float ang = atan2f(dy, dx);

                    // 12-point comic starburst contour (alternating long & medium spikes)
                    const float wave12 = 0.5f + 0.5f * cosf(ang * 12.0f);
                    const float wave6 = 0.5f + 0.5f * cosf(ang * 6.0f + 0.3f);
                    const float spikeR = maxR * (0.36f + 0.44f * powf(wave12, 1.8f) + 0.16f * wave6);

                    // Soft radial bloom + crisp starburst body
                    const float normD = dist / maxR;
                    float glow = expf(-normD * normD * 3.8f) * 0.65f;
                    float body = clamp01((spikeR - dist) * 0.35f);
                    float core = clamp01((maxR * 0.36f - dist) * 0.16f);

                    float a = clamp01(max(body * 0.92f, glow));
                    if (a < 0.01f) continue;

                    // Warm fiery gold -> orange spikes, white-hot center
                    float r = 1.0f;
                    float g = clamp01(0.45f + 0.55f * core + 0.25f * (1.0f - normD));
                    float b = clamp01(0.08f + 0.85f * core * core);

                    uint8_t* p = &img[((size_t)y * S + x) * 4u];
                    p[0] = (uint8_t)clamp((int)(r * 255.0f), 0, 255);
                    p[1] = (uint8_t)clamp((int)(g * 255.0f), 0, 255);
                    p[2] = (uint8_t)clamp((int)(b * 255.0f), 0, 255);
                    p[3] = (uint8_t)clamp((int)(a * 255.0f), 0, 255);
                }
            }

            return packer.addRgba(img.data(), S, S);
        }

        static AtlasPacker::PackedRect packProceduralSlash(AtlasPacker& packer) {
            constexpr int W = 192;
            constexpr int H = 128;
            vector<uint8_t> img((size_t)W * H * 4u, 0);
            const float cx = W * 0.5f;
            const float cy = H * 0.5f;
            const float ca = cosf(-0.42f);
            const float sa = sinf(-0.42f);

            for (int y = 0; y < H; ++y) {
                for (int x = 0; x < W; ++x) {
                    const float dx = (x + 0.5f) - cx;
                    const float dy = (y + 0.5f) - cy;
                    const float rx = dx * ca - dy * sa;
                    const float ry = dx * sa + dy * ca;

                    // Tapered kinetic slash along rx
                    const float along = fabsf(rx) / (W * 0.48f);
                    const float halfThick = max(0.5f, (1.0f - along * along) * 14.0f);
                    float slash = along < 1.0f ? expf(-(ry * ry) / (halfThick * halfThick * 0.5f)) * (1.0f - along * 0.85f) : 0.0f;

                    // Subtle cross glint + radial crimson-gold aura
                    const float rad = sqrtf((dx / (W * 0.42f)) * (dx / (W * 0.42f)) + (dy / (H * 0.42f)) * (dy / (H * 0.42f)));
                    float aura = expf(-rad * rad * 2.6f) * 0.55f;
                    float core = clamp01(slash * 1.15f);

                    float a = clamp01(max(slash, aura));
                    if (a < 0.01f) continue;

                    float r = 1.0f;
                    float g = clamp01(0.25f + 0.75f * core);
                    float b = clamp01(0.18f + 0.78f * core * core);

                    uint8_t* p = &img[((size_t)y * W + x) * 4u];
                    p[0] = (uint8_t)clamp((int)(r * 255.0f), 0, 255);
                    p[1] = (uint8_t)clamp((int)(g * 255.0f), 0, 255);
                    p[2] = (uint8_t)clamp((int)(b * 255.0f), 0, 255);
                    p[3] = (uint8_t)clamp((int)(a * 255.0f), 0, 255);
                }
            }

            return packer.addRgba(img.data(), W, H);
        }

        static AtlasPacker::PackedRect packProceduralNeonRing(AtlasPacker& packer) {
            constexpr int S = 160;
            vector<uint8_t> img((size_t)S * S * 4u, 0);
            const float cx = S * 0.5f;
            const float cy = S * 0.5f;
            const float maxR = S * 0.46f;

            for (int y = 0; y < S; ++y) {
                for (int x = 0; x < S; ++x) {
                    const float dx = (x + 0.5f) - cx;
                    const float dy = (y + 0.5f) - cy;
                    const float dist = sqrtf(dx * dx + dy * dy);
                    const float normD = dist / maxR;

                    // Electric ring + 4-way cross lens flare
                    const float ringDelta = fabsf(normD - 0.68f);
                    float ring = expf(-(ringDelta * ringDelta) / 0.012f) * 0.90f;
                    float hFlare = expf(-fabsf(dy) * 0.18f) * expf(-fabsf(dx) * 0.025f);
                    float vFlare = expf(-fabsf(dx) * 0.18f) * expf(-fabsf(dy) * 0.025f);
                    float glow = expf(-normD * normD * 3.0f) * 0.55f;

                    float intensity = clamp01(max({ ring, (hFlare + vFlare) * 0.85f, glow }));
                    if (intensity < 0.01f) continue;

                    float hot = clamp01(hFlare + vFlare + expf(-normD * normD * 10.0f));
                    float r = clamp01(0.95f * ring + 1.0f * hot + 0.65f * glow);
                    float g = clamp01(0.35f * ring + 0.95f * hot + 0.78f * glow);
                    float b = clamp01(0.95f * ring + 0.60f * hot + 1.0f * glow);

                    uint8_t* p = &img[((size_t)y * S + x) * 4u];
                    p[0] = (uint8_t)clamp((int)(r * 255.0f), 0, 255);
                    p[1] = (uint8_t)clamp((int)(g * 255.0f), 0, 255);
                    p[2] = (uint8_t)clamp((int)(b * 255.0f), 0, 255);
                    p[3] = (uint8_t)clamp((int)(intensity * 255.0f), 0, 255);
                }
            }

            return packer.addRgba(img.data(), S, S);
        }

        // ---- FreeType Font Baking ----

        struct PendingSprite {
            AtlasPacker::PackedRect rect;
            float offX{ 0.0f };
            float offY{ 0.0f };
            AtlasSprite* target{ nullptr };
        };

        static fs::path findWindowsFont(const vector<const char*>& names) {
            wchar_t winDir[MAX_PATH]{};
            if (GetWindowsDirectoryW(winDir, MAX_PATH) == 0) {
                return {};
            }
            fs::path fontDir = fs::path(winDir) / L"Fonts";
            error_code ec;
            for (const char* name : names) {
                fs::path candidate = fontDir / widen(name);
                if (fs::exists(candidate, ec) && fs::is_regular_file(candidate, ec)) {
                    return candidate;
                }
            }
            return {};
        }

        static bool bakeFontGlyphSet(FT_Library ftLib, const vector<uint8_t>& fontBytes, int pixelHeight,
            float outlinePx, float italicShear, const string& charset,
            AtlasPacker& packer, GlyphSet& outSet, vector<PendingSprite>& pending)
        {
            if (ftLib == nullptr || fontBytes.empty()) {
                return false;
            }

            FT_Face face = nullptr;
            if (FT_New_Memory_Face(ftLib, fontBytes.data(), (FT_Long)fontBytes.size(), 0, &face) != 0 || face == nullptr) {
                return false;
            }

            FT_Set_Pixel_Sizes(face, 0, (FT_UInt)clamp(pixelHeight, 16, 160));

            if (fabsf(italicShear) > 0.001f) {
                FT_Matrix mat{};
                mat.xx = 0x10000L;
                mat.xy = (FT_Fixed)(italicShear * 65536.0f);
                mat.yx = 0;
                mat.yy = 0x10000L;
                FT_Set_Transform(face, &mat, nullptr);
            }

            FT_Stroker stroker = nullptr;
            if (outlinePx > 0.05f) {
                if (FT_Stroker_New(ftLib, &stroker) == 0 && stroker != nullptr) {
                    FT_Stroker_Set(stroker, (FT_Fixed)(outlinePx * 64.0f),
                        FT_STROKER_LINECAP_ROUND, FT_STROKER_LINEJOIN_ROUND, 0);
                }
            }

            outSet.glyphs.clear();
            outSet.precolored = false;

            float digitAscentSum = 0.0f;
            float digitWidthSum = 0.0f;
            int digitCount = 0;

            for (char ch : charset) {
                if (ch == ' ') {
                    if (FT_Load_Char(face, (FT_ULong)' ', FT_LOAD_DEFAULT) == 0) {
                        GlyphEntry ge{};
                        ge.valid = true;
                        ge.advanceX = (float)(face->glyph->advance.x >> 6);
                        outSet.glyphs[ch] = ge;
                    }
                    continue;
                }

                if (FT_Load_Char(face, (FT_ULong)(unsigned char)ch, FT_LOAD_NO_BITMAP) != 0) {
                    continue;
                }

                FT_Glyph baseGlyph = nullptr;
                if (FT_Get_Glyph(face->glyph, &baseGlyph) != 0 || baseGlyph == nullptr) {
                    continue;
                }

                GlyphEntry& ge = outSet.glyphs[ch];
                ge.advanceX = (float)(face->glyph->advance.x >> 6);

                // Bake outline first (copy from baseGlyph)
                if (stroker != nullptr) {
                    FT_Glyph strokeGlyph = nullptr;
                    if (FT_Glyph_Copy(baseGlyph, &strokeGlyph) == 0 && strokeGlyph != nullptr) {
                        if (FT_Glyph_StrokeBorder(&strokeGlyph, stroker, 0, 1) == 0 &&
                            FT_Glyph_To_Bitmap(&strokeGlyph, FT_RENDER_MODE_NORMAL, nullptr, 1) == 0)
                        {
                            auto* bg = (FT_BitmapGlyph)strokeGlyph;
                            if (bg->bitmap.width > 0 && bg->bitmap.rows > 0 && bg->bitmap.buffer != nullptr) {
                                auto r = packer.addGrayMaskWhite(bg->bitmap.buffer, bg->bitmap.pitch,
                                    (int)bg->bitmap.width, (int)bg->bitmap.rows);
                                if (r.ok) {
                                    pending.push_back(PendingSprite{ r, (float)bg->left, (float)bg->top, &ge.outline });
                                }
                            }
                        }
                        FT_Done_Glyph(strokeGlyph);
                    }
                }

                // Bake fill
                if (FT_Glyph_To_Bitmap(&baseGlyph, FT_RENDER_MODE_NORMAL, nullptr, 1) == 0) {
                    auto* bg = (FT_BitmapGlyph)baseGlyph;
                    if (bg->bitmap.width > 0 && bg->bitmap.rows > 0 && bg->bitmap.buffer != nullptr) {
                        auto r = packer.addGrayMaskWhite(bg->bitmap.buffer, bg->bitmap.pitch,
                            (int)bg->bitmap.width, (int)bg->bitmap.rows);
                        if (r.ok) {
                            pending.push_back(PendingSprite{ r, (float)bg->left, (float)bg->top, &ge.fill });
                            ge.valid = true;

                            if (ch >= '0' && ch <= '9') {
                                digitAscentSum += (float)bg->top;
                                digitWidthSum += ge.advanceX > 1.0f ? ge.advanceX : (float)bg->bitmap.width;
                                ++digitCount;
                            }
                        }
                    }
                }

                FT_Done_Glyph(baseGlyph);
            }

            if (digitCount > 0) {
                outSet.baseHeight = digitAscentSum / (float)digitCount;
                outSet.avgWidth = digitWidthSum / (float)digitCount;
            }
            else {
                outSet.baseHeight = pixelHeight * 0.72f;
                outSet.avgWidth = pixelHeight * 0.55f;
            }

            if (stroker != nullptr) {
                FT_Stroker_Done(stroker);
            }
            FT_Done_Face(face);
            return digitCount > 0 || !outSet.glyphs.empty();
        }

        // ---- PNG / DDS Sprite Sheet & Loose PNG Packing ----

        static bool packCroppedRgbaCell(const RgbaImage& img, int sx, int sy, int sw, int sh,
            bool autoTrim, AtlasPacker& packer, GlyphEntry& outGlyph, vector<PendingSprite>& pending)
        {
            if (img.empty() || sw <= 0 || sh <= 0) {
                return false;
            }
            sx = clamp(sx, 0, img.width - 1);
            sy = clamp(sy, 0, img.height - 1);
            sw = min(sw, img.width - sx);
            sh = min(sh, img.height - sy);
            if (sw <= 0 || sh <= 0) {
                return false;
            }

            int minX = sw, minY = sh, maxX = -1, maxY = -1;
            if (autoTrim) {
                for (int y = 0; y < sh; ++y) {
                    const uint8_t* row = &img.pixels[((size_t)(sy + y) * img.width + sx) * 4u];
                    for (int x = 0; x < sw; ++x) {
                        if (row[x * 4 + 3] > 8) {
                            if (x < minX) minX = x;
                            if (x > maxX) maxX = x;
                            if (y < minY) minY = y;
                            if (y > maxY) maxY = y;
                        }
                    }
                }
            }
            else {
                minX = 0; minY = 0; maxX = sw - 1; maxY = sh - 1;
            }

            if (maxX < minX || maxY < minY) {
                return false;
            }

            const int cw = maxX - minX + 1;
            const int ch = maxY - minY + 1;
            vector<uint8_t> sub((size_t)cw * (size_t)ch * 4u);
            for (int y = 0; y < ch; ++y) {
                memcpy(
                    &sub[(size_t)y * cw * 4u],
                    &img.pixels[((size_t)(sy + minY + y) * img.width + (sx + minX)) * 4u],
                    (size_t)cw * 4u);
            }

            auto r = packer.addRgba(sub.data(), cw, ch);
            if (!r.ok) {
                return false;
            }

            // Align bottom of the original cell (sh) to baseline: top is (sh - minY) above baseline.
            pending.push_back(PendingSprite{ r, 0.0f, (float)(sh - minY), &outGlyph.fill });
            outGlyph.advanceX = (float)cw;
            outGlyph.valid = true;
            return true;
        }

        // Native MabiPro G13 interface.dds 8x16 digits (x = digit * 8, y = 240..255, MODULATE2X gray -> 2x lift)
        static bool bakeNativeInterfaceDds(AtlasPacker& packer, GlyphSet& outSet, vector<PendingSprite>& pending) {
            ensureGameApis();
            const uint8_t* raw = nullptr;
            uint32_t rawSize = 0;
            if (!readGamePackFile(L"data/gfx/gui/interface.dds", raw, rawSize)) {
                return false;
            }

            RgbaImage img;
            bool ok = decodeDdsRgba(raw, rawSize, img);
            freeGamePackFile(raw);
            if (!ok || img.width < 80 || img.height < 256) {
                return false;
            }

            // Upscale 3x nearest-neighbor (8x16 -> 24x48) so pixel-art stays razor crisp,
            // and synthesize a 1-source-pixel (3px) dilated outline mask for contrast!
            constexpr int cellW = 8;
            constexpr int cellH = 16;
            constexpr int up = 3;
            constexpr int outW = cellW * up;
            constexpr int outH = cellH * up;
            constexpr int pad = up; // 1 source pixel border on all sides

            outSet.glyphs.clear();
            outSet.precolored = false;
            int loadedDigits = 0;

            for (int d = 0; d < 10; ++d) {
                const int srcX0 = d * cellW;
                const int srcY0 = 240;

                // Source 8x16 alpha + 2x-lifted luminance
                uint8_t srcAlpha[cellH][cellW]{};
                uint8_t srcLum[cellH][cellW]{};
                for (int y = 0; y < cellH; ++y) {
                    for (int x = 0; x < cellW; ++x) {
                        const uint8_t* p = &img.pixels[((size_t)(srcY0 + y) * img.width + (srcX0 + x)) * 4u];
                        srcAlpha[y][x] = p[3];
                        int lum = ((int)p[0] + (int)p[1] + (int)p[2]) / 3;
                        // Native uses MODULATE2X on ~132 mid-gray; lift 2x to crisp white-capable fill
                        srcLum[y][x] = (uint8_t)min(255, lum * 2);
                    }
                }

                // Fill RGBA (24x48)
                vector<uint8_t> fillRgba((size_t)outW * outH * 4u, 0);
                for (int y = 0; y < outH; ++y) {
                    int sy = y / up;
                    for (int x = 0; x < outW; ++x) {
                        int sx = x / up;
                        uint8_t a = srcAlpha[sy][sx];
                        uint8_t v = srcLum[sy][sx];
                        uint8_t* dst = &fillRgba[((size_t)y * outW + x) * 4u];
                        dst[0] = v;
                        dst[1] = v;
                        dst[2] = v;
                        dst[3] = a;
                    }
                }

                // Dilated 1-source-pixel outline mask ((cellW+2)*up x (cellH+2)*up)
                const int ow = outW + pad * 2;
                const int oh = outH + pad * 2;
                vector<uint8_t> outlineRgba((size_t)ow * oh * 4u, 0);
                for (int y = 0; y < cellH + 2; ++y) {
                    for (int x = 0; x < cellW + 2; ++x) {
                        bool hit = false;
                        for (int dy = -1; dy <= 1 && !hit; ++dy) {
                            for (int dx = -1; dx <= 1 && !hit; ++dx) {
                                int nx = x - 1 + dx;
                                int ny = y - 1 + dy;
                                if (nx >= 0 && nx < cellW && ny >= 0 && ny < cellH && srcAlpha[ny][nx] > 64) {
                                    hit = true;
                                }
                            }
                        }
                        if (!hit) continue;
                        for (int uy = 0; uy < up; ++uy) {
                            for (int ux = 0; ux < up; ++ux) {
                                uint8_t* dst = &outlineRgba[((size_t)(y * up + uy) * ow + (x * up + ux)) * 4u];
                                dst[0] = 255;
                                dst[1] = 255;
                                dst[2] = 255;
                                dst[3] = 255;
                            }
                        }
                    }
                }

                GlyphEntry& ge = outSet.glyphs[(char)('0' + d)];
                auto rf = packer.addRgba(fillRgba.data(), outW, outH);
                auto ro = packer.addRgba(outlineRgba.data(), ow, oh);
                if (rf.ok) {
                    pending.push_back(PendingSprite{ rf, 0.0f, (float)outH, &ge.fill });
                    if (ro.ok) {
                        pending.push_back(PendingSprite{ ro, -(float)pad, (float)(outH + pad), &ge.outline });
                    }
                    ge.advanceX = (float)outW;
                    ge.valid = true;
                    ++loadedDigits;
                }
            }

            if (loadedDigits == 10) {
                // Also synthesize crisp pixel-art comma, period, K, M matching the 8x16 style
                struct PixelGlyphSpec {
                    char ch;
                    int w;
                    const char* rows[16];
                };
                static const PixelGlyphSpec extras[] = {
                    { ',', 4, {
                        "....", "....", "....", "....",
                        "....", "....", "....", "....",
                        "....", "....", "....", ".##.",
                        ".##.", "..#.", ".#..", "...."
                    }},
                    { '.', 4, {
                        "....", "....", "....", "....",
                        "....", "....", "....", "....",
                        "....", "....", "....", "....",
                        ".##.", ".##.", "....", "...."
                    }},
                    { 'K', 7, {
                        ".......", ".......", ".#...#.", ".#..#..",
                        ".#.#...", ".##....", ".##....", ".#.#...",
                        ".#..#..", ".#...#.", ".#...#.", ".#...#.",
                        ".#...#.", ".......", ".......", "......."
                    }},
                    { 'M', 8, {
                        "........", "........", ".##..##.", ".######.",
                        ".##..##.", ".##..##.", ".##..##.", ".##..##.",
                        ".##..##.", ".##..##.", ".##..##.", ".##..##.",
                        ".##..##.", "........", "........", "........"
                    }},
                };

                for (const auto& ex : extras) {
                    int fw = ex.w * up;
                    int fh = cellH * up;
                    vector<uint8_t> fillRgba((size_t)fw * fh * 4u, 0);
                    int ow = fw + pad * 2;
                    int oh = fh + pad * 2;
                    vector<uint8_t> outRgba((size_t)ow * oh * 4u, 0);

                    for (int y = 0; y < cellH; ++y) {
                        for (int x = 0; x < ex.w; ++x) {
                            if (ex.rows[y][x] != '#') continue;
                            for (int uy = 0; uy < up; ++uy) {
                                for (int ux = 0; ux < up; ++ux) {
                                    uint8_t* dst = &fillRgba[((size_t)(y * up + uy) * fw + (x * up + ux)) * 4u];
                                    dst[0] = 255; dst[1] = 255; dst[2] = 255; dst[3] = 255;
                                }
                            }
                            for (int dy = -1; dy <= 1; ++dy) {
                                for (int dx = -1; dx <= 1; ++dx) {
                                    int ox = x + 1 + dx;
                                    int oy = y + 1 + dy;
                                    for (int uy = 0; uy < up; ++uy) {
                                        for (int ux = 0; ux < up; ++ux) {
                                            uint8_t* dst = &outRgba[((size_t)(oy * up + uy) * ow + (ox * up + ux)) * 4u];
                                            dst[0] = 255; dst[1] = 255; dst[2] = 255; dst[3] = 255;
                                        }
                                    }
                                }
                            }
                        }
                    }

                    GlyphEntry& ge = outSet.glyphs[ex.ch];
                    auto rf = packer.addRgba(fillRgba.data(), fw, fh);
                    auto ro = packer.addRgba(outRgba.data(), ow, oh);
                    if (rf.ok) {
                        pending.push_back(PendingSprite{ rf, 0.0f, (float)fh, &ge.fill });
                        if (ro.ok) {
                            pending.push_back(PendingSprite{ ro, -(float)pad, (float)(fh + pad), &ge.outline });
                        }
                        ge.advanceX = (float)fw;
                        ge.valid = true;
                    }
                }

                outSet.baseHeight = (float)outH;
                outSet.avgWidth = (float)outW;
                return true;
            }

            return false;
        }

        // ---- Default & Classic Native Palettes ----

        static void setupDefaultCustomSlots(CompiledSkin& s) {
            s.animPreset = AnimPreset::MapleBounce;
            s.defaultStack = StackMode::MapleCascade;
            s.critBurstStyle = CritBurstStyle::Starburst;
            s.critBadgeText = "";
            s.baseScale = 0.72f;
            s.firstDigitScale = 1.00f;
            s.glyphSpacing = -0.06f;
            s.durationMs = 1020.0f;
            s.risePx = 56.0f;
            s.shadowOffsetX = 2.5f;
            s.shadowOffsetY = 3.5f;
            s.shadowAlpha = 0.48f;
            s.useAdditiveCritBurst = true;

            s.slots[(int)StyleSlot::Normal]       = { 0xFFFFFF, 0xFFE699, 0xF59E0B, 0x1F1A14, 1.00f, 1.00f, true, false, 0 };
            s.slots[(int)StyleSlot::Crit]         = { 0xFFFFFF, 0xFF9F43, 0xEE2B2B, 0x33080C, 1.24f, 1.00f, true, false, 0 };
            s.slots[(int)StyleSlot::Pet]          = { 0xF0FFF4, 0x62E897, 0x16A34A, 0x0B331A, 0.94f, 1.00f, true, false, 0 };
            s.slots[(int)StyleSlot::PetCrit]      = { 0xFFFFFF, 0xA7F3D0, 0x059669, 0x063B27, 1.16f, 1.00f, true, false, 0 };
            s.slots[(int)StyleSlot::Incoming]     = { 0xFFE4F2, 0xF472B6, 0xC2185B, 0x3F0720, 0.96f, 1.00f, true, false, 0 };
            s.slots[(int)StyleSlot::IncomingCrit] = { 0xFFFFFF, 0xFB7185, 0xBE123C, 0x450516, 1.18f, 1.00f, true, false, 0 };
            s.slots[(int)StyleSlot::ManaShield]   = { 0xF0FBFF, 0x56D2FF, 0x1D6FEB, 0x072452, 0.98f, 1.00f, true, false, 0 };
            s.slots[(int)StyleSlot::DoT]          = { 0xF4FFE0, 0xA3E635, 0x3F9E18, 0x1A3806, 0.88f, 0.96f, true, false, 0 };
            s.slots[(int)StyleSlot::Other]        = { 0xF1F5F9, 0xCBD5E1, 0x94A3B8, 0x1E293B, 0.84f, 0.84f, true, false, 0 };
            s.slots[(int)StyleSlot::OtherCrit]    = { 0xFFFFFF, 0xFDE68A, 0xD97706, 0x451A03, 1.04f, 0.90f, true, false, 0 };
        }

        static void setupClassicNativeSlots(CompiledSkin& s) {
            s.animPreset = AnimPreset::MabiClassic;
            s.defaultStack = StackMode::ClassicOverlap;
            s.critBurstStyle = CritBurstStyle::Starburst;
            s.critBadgeText = "";
            s.baseScale = 0.56f; // 48px baked -> ~27px (slightly larger than vanilla 16px for clean readability)
            s.firstDigitScale = 1.00f;
            s.glyphSpacing = 0.02f;
            s.durationMs = 880.0f;
            s.risePx = 38.0f;
            s.shadowOffsetX = 1.5f;
            s.shadowOffsetY = 2.0f;
            s.shadowAlpha = 0.35f;
            s.useAdditiveCritBurst = true;

            s.slots[(int)StyleSlot::Normal]       = { 0xFF4D4D, 0xFF1414, 0xD40000, 0x1A0000, 1.00f, 1.00f, true, false, 0 };
            s.slots[(int)StyleSlot::Crit]         = { 0xFFF3A0, 0xFF4019, 0xCC0000, 0x260000, 1.24f, 1.00f, true, false, 0 };
            s.slots[(int)StyleSlot::Pet]          = { 0xFFE4A0, 0xFF9933, 0xD96600, 0x2A1200, 0.95f, 1.00f, true, false, 0 };
            s.slots[(int)StyleSlot::PetCrit]      = { 0xFFFFFF, 0xFFBB33, 0xE65C00, 0x2A1200, 1.18f, 1.00f, true, false, 0 };
            s.slots[(int)StyleSlot::Incoming]     = { 0xFF80B5, 0xE6195E, 0x990033, 0x24000D, 0.96f, 1.00f, true, false, 0 };
            s.slots[(int)StyleSlot::IncomingCrit] = { 0xFFFFFF, 0xFF3377, 0xB3003B, 0x24000D, 1.18f, 1.00f, true, false, 0 };
            s.slots[(int)StyleSlot::ManaShield]   = { 0x80E0FF, 0x0099FF, 0x0066CC, 0x001A33, 1.00f, 1.00f, true, false, 0 };
            s.slots[(int)StyleSlot::DoT]          = { 0xB8FF66, 0x55CC22, 0x228800, 0x0B2400, 0.90f, 0.96f, true, false, 0 };
            s.slots[(int)StyleSlot::Other]        = { 0xFF8888, 0xCC4444, 0x992222, 0x1A0000, 0.88f, 0.86f, true, false, 0 };
            s.slots[(int)StyleSlot::OtherCrit]    = { 0xFFE0A0, 0xE65533, 0xAA2211, 0x1A0000, 1.08f, 0.90f, true, false, 0 };
        }

        static bool loadFallbackFontBytes(vector<uint8_t>& out, const vector<const char*>& preferredWinFonts) {
            out.clear();
            auto p = findWindowsFont(preferredWinFonts);
            if (!p.empty() && readFileBytesW(p, out)) {
                return true;
            }
            // Fall back to standard Windows fonts
            p = findWindowsFont({ "segoeuib.ttf", "arialbd.ttf", "calibrib.ttf", "tahoma.ttf", "arial.ttf" });
            if (!p.empty() && readFileBytesW(p, out)) {
                return true;
            }
            // Final fallback: Mabinogi's own alphanumeric.ttf from packs
            ensureGameApis();
            const uint8_t* raw = nullptr;
            uint32_t rawSize = 0;
            if (readGamePackFile(L"data/gfx/font/alphanumeric.ttf", raw, rawSize)) {
                out.assign(raw, raw + rawSize);
                freeGamePackFile(raw);
                return !out.empty();
            }
            return false;
        }

        // ---- JSON helpers for custom skins ----

        static bool jsonHas(const json& obj, const char* key) {
            return obj.is_object() && obj.find(key) != obj.end();
        }

        static AnimPreset parseAnimPreset(const string& s, AnimPreset defVal) {
            if (s == "pop_bounce" || s == "bounce" || s == "maple_bounce" || s == "maple") return AnimPreset::MapleBounce;
            if (s == "crisp_snap" || s == "snap" || s == "modern_mabi" || s == "modern") return AnimPreset::ModernMabi;
            if (s == "retro_classic" || s == "mabi_classic" || s == "classic") return AnimPreset::MabiClassic;
            if (s == "arc_fountain" || s == "arc" || s == "fountain") return AnimPreset::ArcFountain;
            return defVal;
        }

        static StackMode parseStackMode(const string& s, StackMode defVal) {
            if (s == "cascade" || s == "vertical_cascade" || s == "maple_cascade") return StackMode::MapleCascade;
            if (s == "arc" || s == "fan" || s == "fan_arc") return StackMode::FanArc;
            if (s == "classic" || s == "overlap") return StackMode::ClassicOverlap;
            return defVal;
        }

        static const char* slotJsonKey(StyleSlot slot) {
            switch (slot) {
            case StyleSlot::Normal:       return "normal";
            case StyleSlot::Crit:         return "crit";
            case StyleSlot::Pet:          return "pet";
            case StyleSlot::PetCrit:      return "pet_crit";
            case StyleSlot::Incoming:     return "incoming";
            case StyleSlot::IncomingCrit: return "incoming_crit";
            case StyleSlot::ManaShield:   return "mana_shield";
            case StyleSlot::DoT:          return "dot";
            case StyleSlot::Other:        return "other";
            case StyleSlot::OtherCrit:    return "other_crit";
            default:                      return "normal";
            }
        }

        static StyleSlot slotFallbackParent(StyleSlot slot) {
            switch (slot) {
            case StyleSlot::Crit:         return StyleSlot::Normal;
            case StyleSlot::Pet:          return StyleSlot::Normal;
            case StyleSlot::PetCrit:      return StyleSlot::Pet;
            case StyleSlot::Incoming:     return StyleSlot::Normal;
            case StyleSlot::IncomingCrit: return StyleSlot::Incoming;
            case StyleSlot::ManaShield:   return StyleSlot::Incoming;
            case StyleSlot::DoT:          return StyleSlot::Normal;
            case StyleSlot::Other:        return StyleSlot::Normal;
            case StyleSlot::OtherCrit:    return StyleSlot::Other;
            default:                      return StyleSlot::Normal;
            }
        }

        static void applySlotColorJson(const json& obj, SlotPalette& pal) {
            uint32_t c{};
            if (jsonHas(obj, "top") && obj["top"].is_string() && parseHexColor(obj["top"].get<string>(), c)) {
                pal.topRgb = c;
            }
            if (jsonHas(obj, "topColor") && obj["topColor"].is_string() && parseHexColor(obj["topColor"].get<string>(), c)) {
                pal.topRgb = c;
            }
            if (jsonHas(obj, "mid") && obj["mid"].is_string() && parseHexColor(obj["mid"].get<string>(), c)) {
                pal.midRgb = c;
            }
            if (jsonHas(obj, "midColor") && obj["midColor"].is_string() && parseHexColor(obj["midColor"].get<string>(), c)) {
                pal.midRgb = c;
            }
            if (jsonHas(obj, "bottom") && obj["bottom"].is_string() && parseHexColor(obj["bottom"].get<string>(), c)) {
                pal.botRgb = c;
            }
            if (jsonHas(obj, "bottomColor") && obj["bottomColor"].is_string() && parseHexColor(obj["bottomColor"].get<string>(), c)) {
                pal.botRgb = c;
            }
            if (jsonHas(obj, "color") && obj["color"].is_string() && parseHexColor(obj["color"].get<string>(), c)) {
                pal.topRgb = pal.midRgb = pal.botRgb = c;
            }
            if (jsonHas(obj, "outline") && obj["outline"].is_string() && parseHexColor(obj["outline"].get<string>(), c)) {
                pal.outlineRgb = c;
            }
            if (jsonHas(obj, "outlineColor") && obj["outlineColor"].is_string() && parseHexColor(obj["outlineColor"].get<string>(), c)) {
                pal.outlineRgb = c;
            }
            if (jsonHas(obj, "scale") && obj["scale"].is_number()) {
                pal.scaleMul = clamp(obj["scale"].get<float>(), 0.3f, 2.5f);
            }
            if (jsonHas(obj, "opacity") && obj["opacity"].is_number()) {
                pal.opacityMul = clamp(obj["opacity"].get<float>(), 0.1f, 1.0f);
            }
            if (jsonHas(obj, "tintable") && obj["tintable"].is_boolean()) {
                pal.tintable = obj["tintable"].get<bool>();
            }
        }

        static bool packStripImageIntoSet(const RgbaImage& img, const string& glyphsStr, int cols, int rows,
            const json* rectsObj, bool autoTrim, bool precolored,
            AtlasPacker& packer, GlyphSet& outSet, vector<PendingSprite>& pending,
            int originX = 0, int originY = 0, int explicitCellW = 0, int explicitCellH = 0)
        {
            if (img.empty()) {
                return false;
            }

            outSet.glyphs.clear();
            outSet.precolored = precolored;

            float digitH = 0.0f;
            float digitW = 0.0f;
            int digitCount = 0;

            if (rectsObj != nullptr && rectsObj->is_object()) {
                for (auto it = rectsObj->begin(); it != rectsObj->end(); ++it) {
                    string key = it.key();
                    char ch = '\0';
                    if (key.size() == 1) ch = key[0];
                    else if (key == "comma") ch = ',';
                    else if (key == "dot" || key == "period") ch = '.';
                    else continue;

                    if (!it.value().is_array() || it.value().size() < 4) continue;
                    int rx = it.value()[0].get<int>();
                    int ry = it.value()[1].get<int>();
                    int rw = it.value()[2].get<int>();
                    int rh = it.value()[3].get<int>();

                    GlyphEntry& ge = outSet.glyphs[ch];
                    if (packCroppedRgbaCell(img, rx, ry, rw, rh, autoTrim, packer, ge, pending)) {
                        if (ch >= '0' && ch <= '9') {
                            digitH += (float)rh;
                            digitW += ge.advanceX;
                            ++digitCount;
                        }
                    }
                }
            }
            else {
                const string glyphs = glyphsStr.empty() ? string("0123456789") : glyphsStr;
                cols = cols > 0 ? cols : max(1, (int)glyphs.size());
                rows = rows > 0 ? rows : 1;
                const int cellW = explicitCellW > 0 ? explicitCellW : ((img.width - originX) / cols);
                const int cellH = explicitCellH > 0 ? explicitCellH : ((img.height - originY) / rows);
                if (cellW <= 0 || cellH <= 0) {
                    return false;
                }

                for (size_t i = 0; i < glyphs.size(); ++i) {
                    int col = (int)(i % (size_t)cols);
                    int row = (int)(i / (size_t)cols);
                    if (row >= rows) break;

                    char ch = glyphs[i];
                    GlyphEntry& ge = outSet.glyphs[ch];
                    if (packCroppedRgbaCell(img, originX + col * cellW, originY + row * cellH,
                        cellW, cellH, autoTrim, packer, ge, pending))
                    {
                        if (ch >= '0' && ch <= '9') {
                            digitH += (float)cellH;
                            digitW += ge.advanceX;
                            ++digitCount;
                        }
                    }
                }
            }

            if (digitCount > 0) {
                outSet.baseHeight = digitH / (float)digitCount;
                outSet.avgWidth = digitW / (float)digitCount;
            }
            else {
                outSet.baseHeight = 48.0f;
                outSet.avgWidth = 36.0f;
            }

            return digitCount > 0;
        }

        static bool packLooseSourceIntoSet(const SkinSource& src, const string& dirRel, bool autoTrim, bool precolored,
            AtlasPacker& packer, GlyphSet& outSet, vector<PendingSprite>& pending)
        {
            if (!src.hasAnyUnder(dirRel)) {
                return false;
            }

            const string prefix = (dirRel.empty() || dirRel == ".") ? "" : (normalizeRelPath(dirRel) + "/");

            struct LooseSpec {
                char ch;
                const char* names[3];
            };
            static const LooseSpec specs[] = {
                { '0', { "0.png", "0.dds", nullptr } },
                { '1', { "1.png", "1.dds", nullptr } },
                { '2', { "2.png", "2.dds", nullptr } },
                { '3', { "3.png", "3.dds", nullptr } },
                { '4', { "4.png", "4.dds", nullptr } },
                { '5', { "5.png", "5.dds", nullptr } },
                { '6', { "6.png", "6.dds", nullptr } },
                { '7', { "7.png", "7.dds", nullptr } },
                { '8', { "8.png", "8.dds", nullptr } },
                { '9', { "9.png", "9.dds", nullptr } },
                { ',', { "comma.png", "comma.dds", nullptr } },
                { '.', { "dot.png", "period.png", "dot.dds" } },
                { 'K', { "K.png", "k.png", "K.dds" } },
                { 'M', { "M.png", "m.png", "M.dds" } },
                { '+', { "plus.png", nullptr, nullptr } },
                { '-', { "minus.png", nullptr, nullptr } },
            };

            outSet.glyphs.clear();
            outSet.precolored = precolored;

            float digitH = 0.0f;
            float digitW = 0.0f;
            int digitCount = 0;

            for (const auto& sp : specs) {
                RgbaImage img;
                bool loaded = false;
                for (const char* fn : sp.names) {
                    if (fn == nullptr) break;
                    if (src.loadImage(prefix + fn, img)) {
                        loaded = true;
                        break;
                    }
                }
                if (!loaded) continue;

                GlyphEntry& ge = outSet.glyphs[sp.ch];
                if (packCroppedRgbaCell(img, 0, 0, img.width, img.height, autoTrim, packer, ge, pending)) {
                    if (sp.ch >= '0' && sp.ch <= '9') {
                        digitH += (float)img.height;
                        digitW += ge.advanceX;
                        ++digitCount;
                    }
                }
            }

            if (digitCount > 0) {
                outSet.baseHeight = digitH / (float)digitCount;
                outSet.avgWidth = digitW / (float)digitCount;
            }
            return digitCount > 0;
        }

        static bool packDecoRegion(const RgbaImage& img, int sx, int sy, int sw, int sh,
            AtlasPacker& packer, AtlasSprite& outSprite, vector<PendingSprite>& pending)
        {
            if (img.empty() || sw <= 0 || sh <= 0) {
                return false;
            }
            sx = clamp(sx, 0, img.width - 1);
            sy = clamp(sy, 0, img.height - 1);
            sw = min(sw, img.width - sx);
            sh = min(sh, img.height - sy);
            if (sw <= 0 || sh <= 0) {
                return false;
            }

            bool anyVisible = false;
            vector<uint8_t> sub((size_t)sw * (size_t)sh * 4u);
            for (int y = 0; y < sh; ++y) {
                const uint8_t* srcRow = &img.pixels[((size_t)(sy + y) * img.width + sx) * 4u];
                uint8_t* dstRow = &sub[(size_t)y * sw * 4u];
                memcpy(dstRow, srcRow, (size_t)sw * 4u);
                if (!anyVisible) {
                    for (int x = 0; x < sw; ++x) {
                        if (srcRow[x * 4 + 3] > 8) {
                            anyVisible = true;
                            break;
                        }
                    }
                }
            }
            if (!anyVisible) {
                return false;
            }

            auto r = packer.addRgba(sub.data(), sw, sh);
            if (!r.ok) {
                return false;
            }
            pending.push_back(PendingSprite{ r, 0.0f, 0.0f, &outSprite });
            return true;
        }

        // ---- Additive blend callback for crit burst FX ----

        static void setAdditiveBlendCallback(const ImDrawList*, const ImDrawCmd* cmd) {
            auto* device = (IDirect3DDevice9*)cmd->UserCallbackData;
            if (device != nullptr) {
                device->SetRenderState(D3DRS_ALPHABLENDENABLE, TRUE);
                device->SetRenderState(D3DRS_SRCBLEND, D3DBLEND_SRCALPHA);
                device->SetRenderState(D3DRS_DESTBLEND, D3DBLEND_ONE);
            }
        }

        // ---- Custom multi-stop gradient rotated quad primitive (1 draw call on shared SkinAtlas) ----

        static ImVec2 rotatePoint(ImVec2 p, ImVec2 center, float c, float s) {
            float dx = p.x - center.x;
            float dy = p.y - center.y;
            return ImVec2{ center.x + dx * c - dy * s, center.y + dx * s + dy * c };
        }

        static void drawQuad2Color(ImDrawList* dl, IDirect3DTexture9* tex,
            ImVec2 p0, ImVec2 p1, ImVec2 p2, ImVec2 p3,
            ImVec2 uv0, ImVec2 uv1, ImVec2 uv2, ImVec2 uv3,
            ImU32 colTop, ImU32 colBot)
        {
            if (tex == nullptr || (((colTop >> IM_COL32_A_SHIFT) & 0xFFu) == 0 && ((colBot >> IM_COL32_A_SHIFT) & 0xFFu) == 0)) {
                return;
            }

            dl->PushTexture(ImTextureRef((ImTextureID)tex));
            dl->PrimReserve(6, 4);
            const ImDrawIdx idx = (ImDrawIdx)dl->_VtxCurrentIdx;
            dl->PrimWriteIdx(idx + 0);
            dl->PrimWriteIdx(idx + 1);
            dl->PrimWriteIdx(idx + 2);
            dl->PrimWriteIdx(idx + 0);
            dl->PrimWriteIdx(idx + 2);
            dl->PrimWriteIdx(idx + 3);
            dl->PrimWriteVtx(p0, uv0, colTop);
            dl->PrimWriteVtx(p1, uv1, colTop);
            dl->PrimWriteVtx(p2, uv2, colBot);
            dl->PrimWriteVtx(p3, uv3, colBot);
            dl->PopTexture();
        }

        static void drawSpriteGradient3(ImDrawList* dl, IDirect3DTexture9* tex, const AtlasSprite& sp,
            float x, float y, float w, float h, ImVec2 pivot, float cosR, float sinR,
            ImU32 colTop, ImU32 colMid, ImU32 colBot, bool useGradient)
        {
            if (!sp.valid || tex == nullptr || w <= 0.1f || h <= 0.1f) {
                return;
            }

            const bool rotated = fabsf(sinR) > 0.0005f;
            auto xform = [&](float px, float py) -> ImVec2 {
                ImVec2 pt{ px, py };
                return rotated ? rotatePoint(pt, pivot, cosR, sinR) : pt;
            };

            if (!useGradient || (colTop == colMid && colMid == colBot)) {
                drawQuad2Color(dl, tex,
                    xform(x, y), xform(x + w, y), xform(x + w, y + h), xform(x, y + h),
                    ImVec2{ sp.u0, sp.v0 }, ImVec2{ sp.u1, sp.v0 },
                    ImVec2{ sp.u1, sp.v1 }, ImVec2{ sp.u0, sp.v1 },
                    colTop, colBot);
                return;
            }

            // 3-stop vertical gradient: top -> mid (at 48% height) -> bottom
            const float ym = y + h * 0.48f;
            const float vm = sp.v0 + (sp.v1 - sp.v0) * 0.48f;

            drawQuad2Color(dl, tex,
                xform(x, y), xform(x + w, y), xform(x + w, ym), xform(x, ym),
                ImVec2{ sp.u0, sp.v0 }, ImVec2{ sp.u1, sp.v0 },
                ImVec2{ sp.u1, vm }, ImVec2{ sp.u0, vm },
                colTop, colMid);

            drawQuad2Color(dl, tex,
                xform(x, ym), xform(x + w, ym), xform(x + w, y + h), xform(x, y + h),
                ImVec2{ sp.u0, vm }, ImVec2{ sp.u1, vm },
                ImVec2{ sp.u1, sp.v1 }, ImVec2{ sp.u0, sp.v1 },
                colMid, colBot);
        }

        // ---- Extra combat label string matching pleione::CDamageCaption::get_extra_string @ 0x63c3a3c0 ----

        static string formatExtraLabel(uint32_t flags, const string& skinCritBadge) {
            string label;
            if ((flags & (kFlagFirstAttack | kFlagFinish)) == (kFlagFirstAttack | kFlagFinish)) {
                label = "ONE SHOT FINISH";
            }
            else if ((flags & kFlagFinish) != 0) {
                label = "FINISH";
            }
            else if ((flags & kFlagLastBlow) != 0) {
                label = "LAST BLOW";
            }
            else if ((flags & kFlagFirstAttack) != 0) {
                label = "FIRST ATTACK";
            }
            else if ((flags & kFlagCleanHit) != 0) {
                label = "CLEAN HIT";
            }

            if ((flags & kFlagCrit) != 0) {
                if (!label.empty()) {
                    return "CRITICAL " + label;
                }
                if (!skinCritBadge.empty()) {
                    return skinCritBadge;
                }
            }

            return label;
        }

        // ---- Number formatting ----

        static string formatDamageNumber(int32_t value, int numberFormat, const GlyphSet& gs) {
            if (value < 0) value = -value;

            auto hasChar = [&](char c) {
                auto it = gs.glyphs.find(c);
                return it != gs.glyphs.end() && it->second.valid;
            };

            if (numberFormat == 2 && value >= 1000 && hasChar('K')) {
                char buf[32]{};
                const bool hasDot = hasChar('.');
                if (value >= 1000000 && hasChar('M')) {
                    double m = value / 1000000.0;
                    if (hasDot && value < 100000000) {
                        snprintf(buf, sizeof(buf), "%.2fM", m);
                    }
                    else {
                        snprintf(buf, sizeof(buf), "%.0fM", m);
                    }
                    return buf;
                }
                else {
                    double k = value / 1000.0;
                    if (hasDot && value < 100000) {
                        snprintf(buf, sizeof(buf), "%.1fK", k);
                    }
                    else {
                        snprintf(buf, sizeof(buf), "%.0fK", k);
                    }
                    return buf;
                }
            }

            string raw = to_string(value);
            if (numberFormat == 1 && raw.size() > 3 && hasChar(',')) {
                string out;
                out.reserve(raw.size() + raw.size() / 3);
                int rem = (int)(raw.size() % 3);
                for (size_t i = 0; i < raw.size(); ++i) {
                    if (i > 0 && (int)(i % 3) == rem) {
                        out.push_back(',');
                    }
                    out.push_back(raw[i]);
                }
                return out;
            }

            return raw;
        }

        // ---- Active Popup & Stacking State ----

        struct ActivePopup {
            bool active{ false };
            bool revealed{ false };
            bool isPreview{ false };
            bool isCrit{ false };
            bool hasWorldPos{ false };

            uint64_t targetId{ 0 };
            int32_t damage{ 0 };
            uint32_t flags{ 0 };
            StyleSlot slot{ StyleSlot::Normal };

            float worldX{ 0.0f }, worldY{ 0.0f }, worldZ{ 0.0f };
            float screenX{ 0.0f }, screenY{ 0.0f }; // fallback screen anchor or preview local coords
            float xOffset{ 0.0f };

            double enqueueTime{ 0.0 };
            double revealTime{ 0.0 };
            int stackLane{ 0 };
            float arcVx{ 0.0f };
            float tiltDeg{ 0.0f };
            uint32_t seed{ 0 };
        };

        struct TargetStackState {
            double lastRevealTime{ 0.0 };
            int lane{ 0 };
        };

        // Thread-local stack for ShowCombatDamage -> CCharacterSticker::ShowDamage pairing
        struct CombatContextStack {
            static constexpr int kMaxDepth = 8;
            RawCombatantSnapshot items[kMaxDepth]{};
            int depth{ 0 };
        };

        static thread_local CombatContextStack tl_combatStack{};

        // Global singleton bridge for hooks
        static DamageSkins::Impl* g_impl{ nullptr };
        static ShowCombatDamageFn g_origShowCombatDamage{ nullptr };
        static StickerShowDamageFn g_origStickerShowDamage{ nullptr };

        static double nowSeconds() {
            static LARGE_INTEGER s_freq{};
            if (s_freq.QuadPart == 0) {
                QueryPerformanceFrequency(&s_freq);
            }
            LARGE_INTEGER ctr{};
            QueryPerformanceCounter(&ctr);
            return (double)ctr.QuadPart / (double)s_freq.QuadPart;
        }

        static uint32_t nextPseudoRand(uint32_t& state) {
            state = state * 1664525u + 1013904223u;
            return state;
        }

        static const char* kSkinsReadmeText =
            "Kanan Damage Skins - Custom & Official Mabi Skin Folder\r\n"
            "=======================================================\r\n"
            "\r\n"
            "Drop a subfolder OR a .zip archive here (or use the \"Import...\" button in Kanan),\r\n"
            "then click \"Reload\" in Kanan -> Interface -> Damage Skins.\r\n"
            "\r\n"
            "Four formats are supported:\r\n"
            "\r\n"
            "1) HORIZONTAL PNG/DDS STRIP (easiest — 10 equal-width cells for 0-9):\r\n"
            "   Files: normal.png (and optional crit.png, pet.png, incoming.png,\r\n"
            "          mana_shield.png, dot.png, other.png, crit_burst.png,\r\n"
            "          front_deco.png, back_deco.png, behind_deco.png)\r\n"
            "   (Works with zero skin.json! Optional skin.json adds custom animations/offsets.)\r\n"
            "   {\r\n"
            "     \"name\": \"My Strip Skin\",\r\n"
            "     \"type\": \"strip\",\r\n"
            "     \"normal\": \"normal.png\",\r\n"
            "     \"crit\": \"crit.png\",\r\n"
            "     \"frontDeco\":  { \"file\": \"front_deco.png\",  \"scale\": 0.92, \"offsetX\": 8, \"offsetY\": 6, \"behind\": false, \"critOnly\": false },\r\n"
            "     \"backDeco\":   { \"file\": \"back_deco.png\",   \"scale\": 0.92, \"offsetX\": 4, \"offsetY\": 3, \"behind\": false, \"critOnly\": false },\r\n"
            "     \"behindDeco\": { \"file\": \"behind_deco.png\", \"scale\": 1.65, \"offsetX\": 0, \"offsetY\": 0, \"behind\": true,  \"critOnly\": true },\r\n"
            "     \"glyphs\": \"0123456789\",\r\n"
            "     \"animation\": \"pop_bounce\",\r\n"
            "     \"firstDigitScale\": 1.15\r\n"
            "   }\r\n"
            "\r\n"
            "2) LOOSE DIGIT PNGs (one digit per file — zero pixel measurements needed):\r\n"
            "   Files: normal/0.png .. 9.png (plus optional comma.png, dot.png, K.png, M.png)\r\n"
            "          crit/0.png .. 9.png, crit_burst.png, front_deco.png, back_deco.png, behind_deco.png\r\n"
            "   (Works automatically even without skin.json!)\r\n"
            "\r\n"
            "3) CUSTOM FONT (.ttf / .otf):\r\n"
            "   {\r\n"
            "     \"name\": \"My Font Skin\",\r\n"
            "     \"type\": \"font\",\r\n"
            "     \"font\": \"MyFont.ttf\",\r\n"
            "     \"fontSize\": 72,\r\n"
            "     \"outlineWidth\": 5.0,\r\n"
            "     \"italicShear\": 0.0,\r\n"
            "     \"animation\": \"crisp_snap\",\r\n"
            "     \"normal\": { \"top\": \"#FFFFFF\", \"mid\": \"#FFE9A3\", \"bottom\": \"#F5A623\", \"outline\": \"#141A2E\" },\r\n"
            "     \"crit\":   { \"top\": \"#FFFCE0\", \"mid\": \"#FF8547\", \"bottom\": \"#D91E36\", \"outline\": \"#2B0812\", \"scale\": 1.25 }\r\n"
            "   }\r\n"
            "\r\n"
            "4) MULTI-ROW .DDS SHEETS / DamageSkinDesc.xml:\r\n"
            "   Drop DamageSkinDesc.xml + GUI_damageskin_*.dds (or a bare 512x512 sheet)\r\n"
            "   into a subfolder or inside a .zip — every skin row loads automatically!\r\n"
            "\r\n"
            "Available animation presets: pop_bounce, crisp_snap, retro_classic, arc_fountain\r\n"
            "Available critBurst values : starburst, slash, neon, none, or a PNG filename (e.g. crit_burst.png)\r\n";
    }

    // ---- Impl definition ----

    struct DamageSkins::Impl {
        // User settings
        bool isEnabled{ false };
        string selectedSkinId{ "classic_native" };

        // Independent attribution toggles (unchecked categories stay vanilla)
        bool skinSelf{ true };
        bool skinPet{ true };
        bool skinIncoming{ true };
        bool skinOthers{ true };

        // Appearance & layout settings
        int scaleMode{ 0 };          // 0 = Auto (Bexon/UI scale), 1 = Manual
        float scale{ 1.0f };         // 0.40 .. 2.50
        float opacity{ 1.0f };       // 0.20 .. 1.00
        float verticalOffset{ 0.0f }; // -80 .. +80 px
        int numberFormat{ 1 };       // 0 = Raw, 1 = Commas, 2 = Compact K/M
        int stackMode{ 0 };          // 0 = Skin Default, 1 = Maple Cascade, 2 = Fan/Arc, 3 = Classic Overlap
        bool showExtraLabels{ true };
        bool showCritBurst{ true };
        bool showDecorations{ true };
        bool showManaShieldDual{ true };
        bool occludeByUI{ true };
        bool useFirstDigitScale{ true };
        float animSpeed{ 1.0f };

        // Hooks
        unique_ptr<FunctionHook> showCombatDamageHook;
        unique_ptr<FunctionHook> stickerShowDamageHook;
        bool hooksReady{ false };

        // FreeType & D3D9 atlas state
        FT_Library ftLib{ nullptr };
        IDirect3DDevice9* device{ nullptr };
        vector<SkinMetadata> catalog;
        CompiledSkin activeSkin;
        bool catalogScanned{ false };
        bool pendingAtlasRebuild{ true };
        bool pendingCatalogRescan{ false };
        bool retriedNativeDds{ false };
        bool uiOpened{ false };
        string uiStatus;

        // Scaling & transition tracking
        float interfaceScale{ 1.0f };
        float overlayScale{ 1.0f };
        DWORD lastScaleTick{ 0 };
        uint64_t lastLocalId{ 0 };
        bool hasLastLocalPos{ false };
        float lastLocalX{ 0.0f }, lastLocalY{ 0.0f }, lastLocalZ{ 0.0f };

        // Live popups ring buffer + stacking
        mutex popupsMutex;
        array<ActivePopup, kMaxPopups> popups{};
        unordered_map<uint64_t, TargetStackState> targetStacks;
        uint32_t rngState{ 0x1337C0DEu };

        // Loopback HTTP Bridge (127.0.0.1:47392) for 1-click import from Damage Skin Studio
        struct PendingBridgeImport {
            fs::path savedPath;
            string primaryId;
            string altOfficialId;
            bool equip{ true };
            string statusMsg;
        };
        atomic<bool> bridgeStop{ false };
        atomic<bool> bridgeRunning{ false };
        atomic<bool> hasPendingBridgeImport{ false };
        HANDLE bridgeOwnerEvent{ nullptr };
        uintptr_t bridgeListenSock{ ~uintptr_t(0) };
        thread bridgeThread;
        mutex bridgeMutex;
        PendingBridgeImport pendingBridgeImport{};
        string bridgeActiveSkinName{ "Classic Native (Enhanced)" };

        // Mini-preview popups (driven only when UI is open)
        array<ActivePopup, 32> previewPopups{};
        double lastPreviewAutoTime{ 0.0 };
        int previewCycleStep{ 0 };
        int previewLane{ 0 };
        double lastPreviewLaneTime{ 0.0 };

        Impl() {
            FT_Init_FreeType(&ftLib);
            ensureGameApis();
            installHooks();
            startBridgeServer();
        }

        ~Impl() {
            stopBridgeServer();
            g_impl = nullptr;
            showCombatDamageHook.reset();
            stickerShowDamageHook.reset();
            g_origShowCombatDamage = nullptr;
            g_origStickerShowDamage = nullptr;
            activeSkin.releaseTexture();
            if (ftLib != nullptr) {
                FT_Done_FreeType(ftLib);
                ftLib = nullptr;
            }
        }

        void startBridgeServer() {
            if (bridgeRunning.load()) return;
            if (bridgeThread.joinable()) {
                bridgeThread.join();
            }
            if (bridgeOwnerEvent == nullptr) {
                HANDLE ev = CreateEventW(nullptr, TRUE, FALSE, L"Local\\KananMabiPro_Bridge_DamageSkins_47392");
                if (ev != nullptr) {
                    if (GetLastError() == ERROR_ALREADY_EXISTS) {
                        CloseHandle(ev);
                        log("[DamageSkins] Studio bridge port %u already owned by another client; skipping duplicate listener.", kBridgePort);
                        return;
                    }
                    bridgeOwnerEvent = ev;
                }
            }
            bridgeStop.store(false);
            bridgeThread = thread([this]() { bridgeServerLoop(); });
        }

        void stopBridgeServer() {
            bridgeStop.store(true);
            if (bridgeListenSock != ~uintptr_t(0)) {
                closesocket((SOCKET)bridgeListenSock);
                bridgeListenSock = ~uintptr_t(0);
            }
            if (bridgeThread.joinable()) {
                bridgeThread.join();
            }
            bridgeRunning.store(false);
            if (bridgeOwnerEvent != nullptr) {
                CloseHandle(bridgeOwnerEvent);
                bridgeOwnerEvent = nullptr;
            }
        }

        void bridgeServerLoop() {
            auto releaseOwner = [this]() {
                if (bridgeOwnerEvent != nullptr) {
                    CloseHandle(bridgeOwnerEvent);
                    bridgeOwnerEvent = nullptr;
                }
            };

            WSADATA wsa{};
            if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) {
                releaseOwner();
                return;
            }

            SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
            if (s == INVALID_SOCKET) {
                WSACleanup();
                releaseOwner();
                return;
            }

            sockaddr_in addr{};
            addr.sin_family = AF_INET;
            addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK); // 127.0.0.1 ONLY
            addr.sin_port = htons(kBridgePort);

            if (::bind(s, (sockaddr*)&addr, sizeof(addr)) == SOCKET_ERROR || listen(s, SOMAXCONN) == SOCKET_ERROR) {
                log("[DamageSkins] Could not bind Studio bridge port %u (err %d)", kBridgePort, WSAGetLastError());
                closesocket(s);
                WSACleanup();
                releaseOwner();
                return;
            }

            bridgeListenSock = (uintptr_t)s;
            bridgeRunning.store(true);
            log("[DamageSkins] Studio import bridge listening on http://127.0.0.1:%u/", kBridgePort);

            while (!bridgeStop.load()) {
                fd_set readSet;
                FD_ZERO(&readSet);
                FD_SET(s, &readSet);
                timeval tv{ 0, 200000 };
                int ready = select(0, &readSet, nullptr, nullptr, &tv);
                if (ready <= 0) continue;

                SOCKET client = accept(s, nullptr, nullptr);
                if (client == INVALID_SOCKET) continue;

                DWORD timeoutMs = 10000;
                setsockopt(client, SOL_SOCKET, SO_RCVTIMEO, (const char*)&timeoutMs, sizeof(timeoutMs));
                setsockopt(client, SOL_SOCKET, SO_SNDTIMEO, (const char*)&timeoutMs, sizeof(timeoutMs));

                try {
                    handleBridgeClient(client);
                }
                catch (const exception& e) {
                    log("[DamageSkins] Bridge HTTP exception: %s", e.what());
                }
                catch (...) {
                }
                closesocket(client);
            }

            if (bridgeListenSock != ~uintptr_t(0)) {
                closesocket((SOCKET)bridgeListenSock);
                bridgeListenSock = ~uintptr_t(0);
            }
            bridgeRunning.store(false);
            WSACleanup();
        }

        void handleBridgeClient(SOCKET client) {
            string req;
            req.reserve(4096);
            char buf[4096]{};
            size_t headerEnd = string::npos;

            while (headerEnd == string::npos && req.size() < 65536u) {
                int n = recv(client, buf, sizeof(buf), 0);
                if (n <= 0) return;
                req.append(buf, (size_t)n);
                headerEnd = req.find("\r\n\r\n");
            }
            if (headerEnd == string::npos) {
                sendHttpJson(client, 400, "Bad Request", "{\"ok\":false,\"error\":\"Malformed HTTP header\"}");
                return;
            }

            const string headerBlock = req.substr(0, headerEnd);
            auto lineEnd = headerBlock.find("\r\n");
            const string reqLine = lineEnd == string::npos ? headerBlock : headerBlock.substr(0, lineEnd);

            size_t sp1 = reqLine.find(' ');
            size_t sp2 = sp1 == string::npos ? string::npos : reqLine.find(' ', sp1 + 1);
            if (sp1 == string::npos || sp2 == string::npos) {
                sendHttpJson(client, 400, "Bad Request", "{\"ok\":false,\"error\":\"Invalid request line\"}");
                return;
            }

            const string method = reqLine.substr(0, sp1);
            const string fullTarget = reqLine.substr(sp1 + 1, sp2 - sp1 - 1);
            size_t qPos = fullTarget.find('?');
            const string path = qPos == string::npos ? fullTarget : fullTarget.substr(0, qPos);
            const string query = qPos == string::npos ? "" : fullTarget.substr(qPos + 1);

            if (method == "OPTIONS") {
                sendHttpJson(client, 200, "OK", "{}");
                return;
            }

            if (method == "GET" && path == "/api/status") {
                string skinNameCopy;
                {
                    scoped_lock<mutex> lk(bridgeMutex);
                    skinNameCopy = bridgeActiveSkinName;
                }
                json resp = {
                    { "ok", true },
                    { "enabled", isEnabled },
                    { "folder", "KananDamageSkins" },
                    { "skin", skinNameCopy }
                };
                sendHttpJson(client, 200, "OK", resp.dump(-1, ' ', false, json::error_handler_t::replace));
                return;
            }

            if (method == "POST" && path == "/api/import") {
                // Parse Content-Length (case-insensitive)
                size_t contentLen = 0;
                string hdrLower = headerBlock;
                transform(hdrLower.begin(), hdrLower.end(), hdrLower.begin(), [](unsigned char c) { return (char)tolower(c); });
                auto clPos = hdrLower.find("content-length:");
                if (clPos != string::npos) {
                    contentLen = (size_t)strtoull(hdrLower.c_str() + clPos + 15, nullptr, 10);
                }

                if (contentLen == 0 || contentLen > kMaxBridgeUploadBytes) {
                    sendHttpJson(client, 413, "Payload Too Large", "{\"ok\":false,\"error\":\"Skin file must be between 1 byte and 32 MB\"}");
                    return;
                }

                vector<uint8_t> body;
                body.reserve(contentLen);
                const size_t bodyStart = headerEnd + 4;
                if (req.size() > bodyStart) {
                    size_t avail = min(contentLen, req.size() - bodyStart);
                    body.insert(body.end(), (const uint8_t*)req.data() + bodyStart, (const uint8_t*)req.data() + bodyStart + avail);
                }
                while (body.size() < contentLen) {
                    size_t want = min<size_t>(sizeof(buf), contentLen - body.size());
                    int n = recv(client, buf, (int)want, 0);
                    if (n <= 0) {
                        sendHttpJson(client, 400, "Bad Request", "{\"ok\":false,\"error\":\"Incomplete upload\"}");
                        return;
                    }
                    body.insert(body.end(), (const uint8_t*)buf, (const uint8_t*)buf + n);
                }

                // Extract query parameters: name=... & equip=1/0
                string rawName = "CustomSkin.zip";
                bool equip = true;
                size_t qp = 0;
                while (qp < query.size()) {
                    size_t amp = query.find('&', qp);
                    string kv = amp == string::npos ? query.substr(qp) : query.substr(qp, amp - qp);
                    qp = amp == string::npos ? query.size() : amp + 1;
                    size_t eq = kv.find('=');
                    if (eq == string::npos) continue;
                    string k = kv.substr(0, eq);
                    string v = kv.substr(eq + 1);
                    if (k == "name") rawName = v;
                    else if (k == "equip") equip = (v != "0" && v != "false");
                }

                string cleanName = sanitizeBridgeFilename(rawName);
                fs::path namePath(widen(cleanName));
                string ext = narrow(namePath.extension().wstring());
                transform(ext.begin(), ext.end(), ext.begin(), [](unsigned char c) { return (char)tolower(c); });
                string stem = narrow(namePath.stem().wstring());

                if (cleanName.empty() || stem.empty() ||
                    (ext != ".zip" && ext != ".png" && ext != ".dds" && ext != ".ttf" && ext != ".otf"))
                {
                    sendHttpJson(client, 400, "Bad Request", "{\"ok\":false,\"error\":\"Unsupported filename or extension\"}");
                    return;
                }

                ensureSkinsFolderAndReadme();
                fs::path root = skinsRootPath();
                if (root.empty()) {
                    sendHttpJson(client, 500, "Internal Server Error", "{\"ok\":false,\"error\":\"KananDamageSkins folder unavailable\"}");
                    return;
                }

                error_code ec;
                fs::path dstFile;
                string primaryId;
                string altOfficialId;

                if (ext == ".zip") {
                    dstFile = root / widen(cleanName);
                    primaryId = "zip:" + stem;
                }
                else if (ext == ".png" || ext == ".dds") {
                    fs::path dstDir = root / widen(stem);
                    fs::create_directories(dstDir, ec);
                    dstFile = dstDir / (ext == ".dds" ? L"normal.dds" : L"normal.png");
                    primaryId = "custom:" + stem;
                    altOfficialId = "official:" + stem + ":1";
                }
                else { // .ttf / .otf
                    fs::path dstDir = root / widen(stem);
                    fs::create_directories(dstDir, ec);
                    dstFile = dstDir / widen(cleanName);
                    primaryId = "custom:" + stem;
                }

                if (!writeFileBytesW(dstFile, body.data(), body.size())) {
                    sendHttpJson(client, 500, "Internal Server Error", "{\"ok\":false,\"error\":\"Failed to write file into KananDamageSkins\"}");
                    return;
                }

                {
                    scoped_lock<mutex> lk(bridgeMutex);
                    pendingBridgeImport.savedPath = dstFile;
                    pendingBridgeImport.primaryId = primaryId;
                    pendingBridgeImport.altOfficialId = altOfficialId;
                    pendingBridgeImport.equip = equip;
                    pendingBridgeImport.statusMsg = "Imported from Damage Skin Studio: " + cleanName;
                    hasPendingBridgeImport.store(true);
                }

                log("[DamageSkins] Studio imported '%s' (%zu bytes) -> %S", cleanName.c_str(), body.size(), dstFile.c_str());

                json resp = {
                    { "ok", true },
                    { "savedAs", cleanName },
                    { "equipped", equip },
                    { "folder", "KananDamageSkins" }
                };
                sendHttpJson(client, 200, "OK", resp.dump(-1, ' ', false, json::error_handler_t::replace));
                return;
            }

            sendHttpJson(client, 404, "Not Found", "{\"ok\":false,\"error\":\"Unknown endpoint\"}");
        }

        void installHooks();

        fs::path skinsRootPath() const {
            if (g_kanan == nullptr) {
                return {};
            }
            return fs::path(widen(g_kanan->getPath())) / L"KananDamageSkins";
        }

        void ensureSkinsFolderAndReadme() {
            auto root = skinsRootPath();
            if (root.empty()) {
                return;
            }
            error_code ec;
            fs::create_directories(root, ec);
            auto readme = root / L"README.txt";
            if (!fs::exists(readme, ec)) {
                writeFileUtf8W(readme, kSkinsReadmeText);
            }
        }

        static bool isQuick512x512Header(const vector<uint8_t>& bytes) {
            if (bytes.size() >= 128 && memcmp(bytes.data(), "DDS ", 4) == 0) {
                uint32_t h{}, w{};
                memcpy(&h, bytes.data() + 12, 4);
                memcpy(&w, bytes.data() + 16, 4);
                return w == 512 && h == 512;
            }
            if (bytes.size() >= 24 && bytes[0] == 0x89 && bytes[1] == 'P' && bytes[2] == 'N' && bytes[3] == 'G') {
                uint32_t w = ((uint32_t)bytes[16] << 24) | ((uint32_t)bytes[17] << 16) | ((uint32_t)bytes[18] << 8) | bytes[19];
                uint32_t h = ((uint32_t)bytes[20] << 24) | ((uint32_t)bytes[21] << 16) | ((uint32_t)bytes[22] << 8) | bytes[23];
                return w == 512 && h == 512;
            }
            return false;
        }

        // Verified on real modern Mabinogi GUI_damageskin_1..4.dds:
        // 512x512 sheets with up to 9 rows of 10 48x56 digits (480x504) and an unused 32px right gutter (<2% alpha>8).
        static bool detectMabiMultiRowSheet(const RgbaImage& img, const string& nameLower, vector<int>& outRows) {
            outRows.clear();
            if (img.width != 512 || img.height != 512 || nameLower.find("deco") != string::npos) {
                return false;
            }

            int marginVis = 0;
            constexpr int marginSampled = (504 / 2) * (32 / 2);
            for (int y = 0; y < 504; y += 2) {
                for (int x = 480; x < 512; x += 2) {
                    if (img.pixels[((size_t)y * 512u + (size_t)x) * 4u + 3u] > 8) {
                        ++marginVis;
                    }
                }
            }
            if (marginVis * 50 > marginSampled) { // > 2% visible in right gutter
                return false;
            }

            for (int r = 0; r < 9; ++r) {
                int populatedCells = 0;
                for (int c = 0; c < 10; ++c) {
                    bool hasPx = false;
                    for (int dy = 0; dy < 56 && !hasPx; dy += 4) {
                        const int py = r * 56 + dy;
                        for (int dx = 0; dx < 48; dx += 4) {
                            const int px = c * 48 + dx;
                            if (img.pixels[((size_t)py * 512u + (size_t)px) * 4u + 3u] > 8) {
                                hasPx = true;
                                break;
                            }
                        }
                    }
                    if (hasPx) {
                        ++populatedCells;
                    }
                }
                if (populatedCells >= 9) {
                    outRows.push_back(r);
                }
            }

            if (outRows.size() >= 2) {
                return true;
            }
            if (outRows.size() == 1) {
                const bool isNamedMabi = nameLower.rfind("gui_damageskin", 0) == 0;
                return isNamedMabi || outRows[0] == 0;
            }
            return false;
        }

        static bool tryEmitMabiSheetRows(const SkinSource& src, const string& relPath, const fs::path& srcPath,
            bool isZip, const string& labelPrefix, vector<SkinMetadata>& officialOut)
        {
            string lowerBase = baseFilename(relPath);
            if (lowerBase.find("deco") != string::npos) {
                return false;
            }
            vector<uint8_t> bytes;
            if (!src.readFile(relPath, bytes) || !isQuick512x512Header(bytes)) {
                return false;
            }
            RgbaImage img;
            if (!decodeImageMemory(bytes.data(), bytes.size(), img)) {
                return false;
            }
            vector<int> rows;
            if (!detectMabiMultiRowSheet(img, lowerBase, rows)) {
                return false;
            }

            for (int r : rows) {
                OfficialSkinDesc d{};
                d.id = r + 1;
                d.imgPath = relPath;
                d.renderingMethod = "rs_image_alpha_mod";
                d.x = 0;
                d.y = r * 56;
                d.origW = 48;
                d.origH = 56;
                d.inGameW = 34;
                d.inGameH = 40;
                d.widthSpaceOffset = -10;

                SkinMetadata m{};
                m.id = "official:" + labelPrefix + ":" + to_string(r + 1);
                m.name = labelPrefix + " (Row " + to_string(r + 1) + ")";
                m.groupName = labelPrefix;
                m.kind = SkinKind::OfficialMabi;
                m.sourcePath = srcPath;
                m.isZip = isZip;
                m.isBuiltin = false;
                m.isOfficialPack = (_stricmp(labelPrefix.c_str(), "officialmabi") == 0);
                m.officialDesc = d;
                officialOut.push_back(move(m));
            }
            return !rows.empty();
        }

        void scanSourceIntoCatalog(const fs::path& srcPath, bool isZip, const string& containerName,
            vector<SkinMetadata>& customOut, vector<SkinMetadata>& officialOut)
        {
            SkinSource src;
            if (!src.openAuto(srcPath, isZip)) {
                return;
            }

            // 1) Official modern Mabinogi format: DamageSkinDesc.xml + GUI_damageskin_*.dds
            string xmlRel;
            if (src.findFileByBasename("damageskindesc.xml", xmlRel)) {
                vector<uint8_t> xmlBytes;
                if (src.readFile(xmlRel, xmlBytes)) {
                    auto descs = parseOfficialDamageSkinXml(xmlBytes);
                    for (const auto& d : descs) {
                        // Quick check that the referenced DDS/PNG actually exists in this source
                        string base = baseFilename(d.imgPath);
                        string norm = normalizeRelPath(d.imgPath);
                        string stripped = norm.rfind("data/", 0) == 0 ? norm.substr(5) : norm;
                        string pngBase = (base.size() > 4 && base.substr(base.size() - 4) == ".dds")
                            ? (base.substr(0, base.size() - 4) + ".png") : "";

                        bool hasImg = src.exists(norm) || src.exists(stripped) || src.exists(base) ||
                            src.exists("gfx/gui/" + base) || src.exists("data/gfx/gui/" + base) ||
                            (!pngBase.empty() && (src.exists(pngBase) || src.exists("gfx/gui/" + pngBase)));
                        if (!hasImg) {
                            continue;
                        }

                        SkinMetadata meta{};
                        char idBuf[32]{};
                        snprintf(idBuf, sizeof(idBuf), "%02d", d.id);
                        const bool isOfficialFolder = containerName.empty() || _stricmp(containerName.c_str(), "officialmabi") == 0;
                        meta.id = "official:" + containerName + ":" + to_string(d.id);
                        meta.groupName = isOfficialFolder ? "Official Mabi" : containerName;
                        if (!d.name.empty()) {
                            meta.name = d.name;
                        }
                        else if (isOfficialFolder) {
                            meta.name = string("Official Skin #") + idBuf;
                        }
                        else {
                            meta.name = containerName + " #" + idBuf;
                        }
                        meta.kind = SkinKind::OfficialMabi;
                        meta.sourcePath = srcPath;
                        meta.isZip = isZip;
                        meta.isBuiltin = false;
                        meta.isOfficialPack = isOfficialFolder;
                        meta.officialDesc = d;
                        officialOut.push_back(move(meta));
                    }
                    if (!descs.empty()) {
                        return;
                    }
                }
            }

            // 2) Kanan skin.json manifest (supports strip, loose, font — in folder or .zip!)
            if (containerName.empty()) {
                return; // root folder only auto-scans DamageSkinDesc.xml
            }

            SkinMetadata meta{};
            meta.id = (isZip ? "zip:" : "custom:") + containerName;
            meta.name = containerName;
            meta.groupName = "Custom Skins";
            meta.sourcePath = srcPath;
            meta.isZip = isZip;
            meta.isBuiltin = false;

            if (src.exists("skin.json")) {
                vector<uint8_t> bytes;
                if (src.readFile("skin.json", bytes)) {
                    try {
                        auto j = json::parse(bytes.begin(), bytes.end());
                        if (jsonHas(j, "name") && j["name"].is_string() && !j["name"].get<string>().empty()) {
                            meta.name = j["name"].get<string>();
                        }
                        string type = j.value("type", "strip");
                        if (type == "font") meta.kind = SkinKind::CustomFont;
                        else if (type == "loose") meta.kind = SkinKind::CustomLoose;
                        else meta.kind = SkinKind::CustomStrip;
                        customOut.push_back(move(meta));
                        return;
                    }
                    catch (const exception& e) {
                        log("[DamageSkins] Invalid skin.json in %s: %s", containerName.c_str(), e.what());
                    }
                }
            }

            // 3) Zero-config auto-detection: Mabi 512x512 multi-row sheet, normal.png/.dds (strip), 0.png/.dds (loose), or lone .ttf/.otf (font)
            string foundFont;
            if (src.exists("normal.dds") || src.exists("normal.png")) {
                string normRel = src.exists("normal.dds") ? "normal.dds" : "normal.png";
                if (tryEmitMabiSheetRows(src, normRel, srcPath, isZip, containerName, officialOut)) {
                    return;
                }
                meta.kind = SkinKind::CustomStrip;
                customOut.push_back(move(meta));
            }
            else if (src.exists("0.png") || src.exists("0.dds") || src.exists("normal/0.png") || src.exists("normal/0.dds")) {
                meta.kind = SkinKind::CustomLoose;
                customOut.push_back(move(meta));
            }
            else if (src.findFirstByExtension(".ttf", foundFont) || src.findFirstByExtension(".otf", foundFont)) {
                meta.kind = SkinKind::CustomFont;
                customOut.push_back(move(meta));
            }
            else {
                // Also detect a bare GUI_damageskin_*.dds/.png inside a folder or .zip without DamageSkinDesc.xml
                string firstImg;
                if (src.findFirstByExtension(".dds", firstImg) || src.findFirstByExtension(".png", firstImg)) {
                    tryEmitMabiSheetRows(src, firstImg, srcPath, isZip, containerName, officialOut);
                }
            }
        }

        void scanCatalog() {
            catalog.clear();
            // Only the game's own Classic Native (Enhanced) skin is built into Kanan.asi;
            // all custom font, PNG, ZIP, and Official Mabi skins live in KananDamageSkins/.
            catalog.push_back(SkinMetadata{ "classic_native", "Classic Native (Enhanced)", "", SkinKind::BuiltinClassicNative, {}, false, true, false, {} });

            auto root = skinsRootPath();
            error_code ec;
            if (!root.empty() && fs::exists(root, ec) && fs::is_directory(root, ec)) {
                vector<SkinMetadata> customSkins;
                vector<SkinMetadata> officialSkins;

                // Allow placing DamageSkinDesc.xml + GUI_damageskin_*.dds directly in KananDamageSkins/
                const size_t beforeRootOfficial = officialSkins.size();
                scanSourceIntoCatalog(root, false, "", customSkins, officialSkins);
                const bool rootHadOfficialXml = officialSkins.size() > beforeRootOfficial;

                SkinSource rootSrc;
                rootSrc.openFolder(root);

                for (const auto& entry : fs::directory_iterator(root, ec)) {
                    if (ec) continue;
                    fs::path p = entry.path();

                    if (entry.is_directory()) {
                        string folderId = narrow(p.filename().wstring());
                        if (folderId.empty() || folderId[0] == '.' || folderId[0] == '_') continue;
                        scanSourceIntoCatalog(p, false, folderId, customSkins, officialSkins);
                    }
                    else if (entry.is_regular_file()) {
                        string ext = narrow(p.extension().wstring());
                        transform(ext.begin(), ext.end(), ext.begin(), [](unsigned char c) { return (char)tolower(c); });
                        if (ext == ".zip") {
                            string zipStem = narrow(p.stem().wstring());
                            if (zipStem.empty() || zipStem[0] == '.' || zipStem[0] == '_') continue;
                            scanSourceIntoCatalog(p, true, zipStem, customSkins, officialSkins);
                        }
                        else if (!rootHadOfficialXml && (ext == ".dds" || ext == ".png")) {
                            // Auto-detect bare 512x512 Mabi multi-row sheet dropped directly into KananDamageSkins/
                            string fn = narrow(p.filename().wstring());
                            string stem = narrow(p.stem().wstring());
                            tryEmitMabiSheetRows(rootSrc, fn, root, false, stem, officialSkins);
                        }
                    }
                }

                sort(customSkins.begin(), customSkins.end(), [](const SkinMetadata& a, const SkinMetadata& b) {
                    return _stricmp(a.name.c_str(), b.name.c_str()) < 0;
                });

                sort(officialSkins.begin(), officialSkins.end(), [](const SkinMetadata& a, const SkinMetadata& b) {
                    // Keep custom DDS/XML packs (e.g. Example_Starlight_DDS) cleanly separated from Official Mabi!
                    if (a.isOfficialPack != b.isOfficialPack) return !a.isOfficialPack;
                    int grpCmp = _stricmp(a.groupName.c_str(), b.groupName.c_str());
                    if (grpCmp != 0) return grpCmp < 0;
                    if (a.officialDesc.id != b.officialDesc.id) return a.officialDesc.id < b.officialDesc.id;
                    return _stricmp(a.name.c_str(), b.name.c_str()) < 0;
                });

                for (auto& s : customSkins) {
                    catalog.push_back(move(s));
                }
                for (auto& s : officialSkins) {
                    catalog.push_back(move(s));
                }
            }

            catalogScanned = true;

            // Ensure selectedSkinId still exists (migrate old built-in IDs if matching folder exists)
            auto hasId = [&](const string& id) {
                for (const auto& m : catalog) {
                    if (m.id == id) return true;
                }
                return false;
            };
            if (!hasId(selectedSkinId)) {
                if ((selectedSkinId == "maple_classic" || selectedSkinId == "custom:Maple Classic") && hasId("custom:Golden Pop")) selectedSkinId = "custom:Golden Pop";
                else if ((selectedSkinId == "modern_mabi" || selectedSkinId == "custom:Modern Mabi") && hasId("custom:Crisp Silver")) selectedSkinId = "custom:Crisp Silver";
                else if (selectedSkinId == "neon_arcade" && hasId("custom:Neon Arcade")) selectedSkinId = "custom:Neon Arcade";
                else selectedSkinId = "classic_native";
            }
        }

        const SkinMetadata* findSkinMeta(const string& id) const {
            for (const auto& m : catalog) {
                if (m.id == id) {
                    return &m;
                }
            }
            return catalog.empty() ? nullptr : &catalog[0];
        }

        void rebuildAtlas(IDirect3DDevice9* dev) {
            if (dev == nullptr) {
                return;
            }
            if (!catalogScanned) {
                scanCatalog();
            }

            const SkinMetadata* meta = findSkinMeta(selectedSkinId);
            if (meta == nullptr) {
                return;
            }

            CompiledSkin next{};
            next.id = meta->id;
            next.name = meta->name;

            AtlasPacker packer(1024);
            vector<PendingSprite> pending;

            // Bake procedural crit bursts into the shared atlas (small cost, 1 draw call!)
            auto rStar = packProceduralStarburst(packer);
            auto rSlash = packProceduralSlash(packer);
            auto rNeon = packProceduralNeonRing(packer);
            pending.push_back(PendingSprite{ rStar, 0.0f, 0.0f, &next.burstStarburst });
            pending.push_back(PendingSprite{ rSlash, 0.0f, 0.0f, &next.burstSlash });
            pending.push_back(PendingSprite{ rNeon, 0.0f, 0.0f, &next.burstNeon });

            // Always bake a crisp small uppercase label font into the same atlas (Finish / Critical badges)
            vector<uint8_t> labelFontBytes;
            if (loadFallbackFontBytes(labelFontBytes, { "segoeuib.ttf", "arialbd.ttf", "calibrib.ttf" })) {
                bakeFontGlyphSet(ftLib, labelFontBytes, 26, 2.4f, 0.06f,
                    "ABCDEFGHIJKLMNOPQRSTUVWXYZ 0123456789!-", packer, next.labelFont, pending);
            }

            const size_t basePendingCount = pending.size();
            bool builtPrimary = false;
            const string digitCharset = "0123456789,.KM+-!";

            if (meta->kind == SkinKind::BuiltinClassicNative) {
                setupClassicNativeSlots(next);
                next.glyphSets.resize(1);
                if (bakeNativeInterfaceDds(packer, next.glyphSets[0], pending)) {
                    builtPrimary = true;
                    next.usedNativeInterfaceDds = true;
                    next.loadNote = "Loaded native MabiPro digits from interface.dds";
                }
                else {
                    // Fallback crisp monospace font
                    vector<uint8_t> fontBytes;
                    if (loadFallbackFontBytes(fontBytes, { "consolab.ttf", "courbd.ttf", "lucon.ttf", "arialbd.ttf" })) {
                        builtPrimary = bakeFontGlyphSet(ftLib, fontBytes, 52, 2.5f, 0.0f,
                            digitCharset, packer, next.glyphSets[0], pending);
                        next.loadNote = "Using crisp fallback font (interface.dds not ready yet)";
                    }
                }
            }
            else if (meta->kind == SkinKind::OfficialMabi) {
                builtPrimary = buildOfficialMabiSkin(*meta, packer, next, pending);
            }
            else {
                builtPrimary = buildCustomSkin(*meta, packer, next, pending);
            }

            // Graceful fallback to Classic Native if a custom skin failed to load any digits
            if (!builtPrimary) {
                string reason = next.loadNote.empty() ? "Skin failed to load digits; fell back to Classic Native." : next.loadNote;
                log("[DamageSkins] %s (%s)", reason.c_str(), meta->id.c_str());
                pending.resize(basePendingCount);
                next.glyphSets.clear();
                setupClassicNativeSlots(next);
                next.glyphSets.resize(1);
                if (!bakeNativeInterfaceDds(packer, next.glyphSets[0], pending)) {
                    vector<uint8_t> fontBytes;
                    if (loadFallbackFontBytes(fontBytes, { "consolab.ttf", "segoeuib.ttf", "arialbd.ttf" })) {
                        bakeFontGlyphSet(ftLib, fontBytes, 52, 2.5f, 0.0f,
                            digitCharset, packer, next.glyphSets[0], pending);
                    }
                }
                next.loadNote = reason;
            }

            // Finalize UV coordinates now that final atlas dimensions are known
            for (const auto& ps : pending) {
                if (ps.target != nullptr) {
                    packer.finalizeSprite(ps.rect, ps.offX, ps.offY, *ps.target);
                }
            }

            next.texture = packer.upload(dev, next.atlasWidth, next.atlasHeight);
            if (next.texture == nullptr) {
                log("[DamageSkins] Failed to upload D3D9 atlas texture (%dx%d).", next.atlasWidth, next.atlasHeight);
                return;
            }

            activeSkin.releaseTexture();
            activeSkin = move(next);
            {
                scoped_lock<mutex> lk(bridgeMutex);
                bridgeActiveSkinName = activeSkin.name;
            }
            device = dev;
            pendingAtlasRebuild = false;

            if (!activeSkin.loadNote.empty()) {
                uiStatus = activeSkin.loadNote;
            }
            log("[DamageSkins] Built atlas for '%s' (%dx%d).", activeSkin.name.c_str(), activeSkin.atlasWidth, activeSkin.atlasHeight);
        }

        bool buildOfficialMabiSkin(const SkinMetadata& meta, AtlasPacker& packer, CompiledSkin& out,
            vector<PendingSprite>& pending)
        {
            SkinSource src;
            if (!src.openAuto(meta.sourcePath, meta.isZip)) {
                out.loadNote = "Failed to open Official Mabi skin source.";
                return false;
            }

            const auto& d = meta.officialDesc;
            RgbaImage sheet;
            if (!src.loadMabiAsset(d.imgPath, sheet)) {
                out.loadNote = "Missing DDS/PNG image: " + baseFilename(d.imgPath);
                return false;
            }

            setupDefaultCustomSlots(out);
            out.animPreset = AnimPreset::ModernMabi;
            out.defaultStack = StackMode::MapleCascade;
            out.critBurstStyle = CritBurstStyle::Starburst;
            out.critBadgeText = "";
            out.firstDigitScale = 1.0f;
            out.baseScale = (float)d.inGameH / (float)max(1, d.origH);
            out.glyphSpacing = (float)d.widthSpaceOffset / (float)max(1, d.inGameW);
            out.digitsAdditive = (d.renderingMethod.find("add") != string::npos);

            // Preserve painted artwork colors; subtle tint only on Mana Shield / DoT / Other so types stay readable
            for (int si = 0; si < (int)StyleSlot::Count; ++si) {
                out.slots[si].tintable = false;
                out.slots[si].topRgb = 0xFFFFFF;
                out.slots[si].midRgb = 0xFFFFFF;
                out.slots[si].botRgb = 0xFFFFFF;
                out.slots[si].hasCustomSet = true;
                out.slots[si].glyphSetIndex = 0;
            }
            out.slots[(int)StyleSlot::ManaShield].topRgb = 0x99E6FF;
            out.slots[(int)StyleSlot::ManaShield].midRgb = 0x55CCFF;
            out.slots[(int)StyleSlot::ManaShield].botRgb = 0x2288FF;
            out.slots[(int)StyleSlot::DoT].topRgb = 0xD9FF99;
            out.slots[(int)StyleSlot::DoT].midRgb = 0x99EE55;
            out.slots[(int)StyleSlot::DoT].botRgb = 0x55BB22;

            out.glyphSets.resize(1);
            // Official Mabi DamageSkinDesc.xml cells (48x56) use explicit WidthSpaceOffset without cropping cell bounds!
            if (!packStripImageIntoSet(sheet, "0123456789", 10, 1, nullptr, false, true,
                packer, out.glyphSets[0], pending, d.x, d.y, d.origW, d.origH))
            {
                out.loadNote = "Failed to slice official digit row (" + to_string(d.x) + "," + to_string(d.y) + ").";
                return false;
            }

            // Pack front & back decorations (e.g. GUI_damageskin_deco.dds)
            auto loadOfficialDeco = [&](const OfficialDecoDesc& dd, DecoSpec& dst) {
                if (!dd.valid || dd.imgPath.empty()) return;
                RgbaImage decoImg;
                if (!src.loadMabiAsset(dd.imgPath, decoImg)) return;
                if (packDecoRegion(decoImg, dd.x, dd.y, dd.origW, dd.origH, packer, dst.sprite, pending)) {
                    dst.inGameW = (float)dd.inGameW;
                    dst.inGameH = (float)dd.inGameH;
                    dst.offsetX = (float)dd.offsetX;
                    dst.offsetY = (float)dd.offsetY;
                    dst.additive = (dd.renderingMethod.find("add") != string::npos);
                }
            };

            loadOfficialDeco(d.frontDeco, out.frontDeco);
            loadOfficialDeco(d.backDeco, out.backDeco);

            out.loadNote = "Loaded Official Mabi skin #" + to_string(d.id) + " from " + baseFilename(d.imgPath);
            return true;
        }

        bool buildCustomSkin(const SkinMetadata& meta, AtlasPacker& packer, CompiledSkin& out,
            vector<PendingSprite>& pending)
        {
            SkinSource src;
            if (!src.openAuto(meta.sourcePath, meta.isZip)) {
                out.loadNote = "Failed to open custom skin source.";
                return false;
            }

            // Start from clean default custom settings so omitted fields behave sensibly
            setupDefaultCustomSlots(out);
            out.firstDigitScale = 1.0f;
            out.glyphSpacing = 0.02f;
            out.baseScale = 0.72f;

            json j = json::object();
            if (src.exists("skin.json")) {
                vector<uint8_t> bytes;
                if (src.readFile("skin.json", bytes)) {
                    try {
                        j = json::parse(bytes.begin(), bytes.end());
                    }
                    catch (const exception& e) {
                        out.loadNote = string("JSON error: ") + e.what();
                        return false;
                    }
                }
            }

            if (jsonHas(j, "animation") && j["animation"].is_string()) {
                out.animPreset = parseAnimPreset(j["animation"].get<string>(), out.animPreset);
            }
            if (jsonHas(j, "stackMode") && j["stackMode"].is_string()) {
                out.defaultStack = parseStackMode(j["stackMode"].get<string>(), out.defaultStack);
            }
            if (jsonHas(j, "scale") && j["scale"].is_number()) {
                out.baseScale = clamp(j["scale"].get<float>(), 0.15f, 3.0f);
            }
            if (jsonHas(j, "firstDigitScale") && j["firstDigitScale"].is_number()) {
                out.firstDigitScale = clamp(j["firstDigitScale"].get<float>(), 0.7f, 1.8f);
            }
            if (jsonHas(j, "glyphSpacing") && j["glyphSpacing"].is_number()) {
                out.glyphSpacing = clamp(j["glyphSpacing"].get<float>(), -0.45f, 0.5f);
            }
            if (jsonHas(j, "durationMs") && j["durationMs"].is_number()) {
                out.durationMs = clamp(j["durationMs"].get<float>(), 400.0f, 2500.0f);
            }
            if (jsonHas(j, "risePx") && j["risePx"].is_number()) {
                out.risePx = clamp(j["risePx"].get<float>(), 0.0f, 200.0f);
            }
            if (jsonHas(j, "critScale") && j["critScale"].is_number()) {
                out.slots[(int)StyleSlot::Crit].scaleMul = clamp(j["critScale"].get<float>(), 0.8f, 2.2f);
            }
            if (jsonHas(j, "critBadge") && j["critBadge"].is_string()) {
                out.critBadgeText = j["critBadge"].get<string>();
            }
            if (jsonHas(j, "shadowOffset") && j["shadowOffset"].is_array() && j["shadowOffset"].size() >= 2) {
                out.shadowOffsetX = clamp(j["shadowOffset"][0].get<float>(), -16.0f, 16.0f);
                out.shadowOffsetY = clamp(j["shadowOffset"][1].get<float>(), -16.0f, 16.0f);
            }
            if (jsonHas(j, "shadowAlpha") && j["shadowAlpha"].is_number()) {
                out.shadowAlpha = clamp(j["shadowAlpha"].get<float>(), 0.0f, 1.0f);
            }
            if (jsonHas(j, "additiveCritBurst") && j["additiveCritBurst"].is_boolean()) {
                out.useAdditiveCritBurst = j["additiveCritBurst"].get<bool>();
            }

            // Custom crit burst image or preset name
            if (jsonHas(j, "critBurst") && j["critBurst"].is_string()) {
                string cb = j["critBurst"].get<string>();
                if (cb == "none") out.critBurstStyle = CritBurstStyle::None;
                else if (cb == "starburst") out.critBurstStyle = CritBurstStyle::Starburst;
                else if (cb == "slash") out.critBurstStyle = CritBurstStyle::DiagonalSlash;
                else if (cb == "neon") out.critBurstStyle = CritBurstStyle::NeonRing;
                else {
                    RgbaImage burstImg;
                    if (src.loadImage(cb, burstImg)) {
                        auto r = packer.addRgba(burstImg.pixels.data(), burstImg.width, burstImg.height);
                        if (r.ok) {
                            pending.push_back(PendingSprite{ r, 0.0f, 0.0f, &out.burstCustom });
                            out.critBurstStyle = CritBurstStyle::Custom;
                            if (!jsonHas(j, "additiveCritBurst")) {
                                out.useAdditiveCritBurst = false;
                            }
                        }
                    }
                }
            }
            else if (src.exists("crit_burst.png") || src.exists("crit_burst.dds")) {
                RgbaImage burstImg;
                if (src.loadImage(src.exists("crit_burst.png") ? "crit_burst.png" : "crit_burst.dds", burstImg)) {
                    auto r = packer.addRgba(burstImg.pixels.data(), burstImg.width, burstImg.height);
                    if (r.ok) {
                        pending.push_back(PendingSprite{ r, 0.0f, 0.0f, &out.burstCustom });
                        out.critBurstStyle = CritBurstStyle::Custom;
                        out.useAdditiveCritBurst = false;
                    }
                }
            }

            // Front / Back / Behind Decorations (auto-detect front_deco / back_deco / behind_deco OR configure via JSON)
            auto loadCustomDeco = [&](const char* jsonKey, const char* defaultPng, const char* defaultDds,
                DecoSpec& dst, bool defaultBehind, float defaultScale)
            {
                string file;
                int rx = 0, ry = 0, rw = 0, rh = 0;
                float scaleMul = defaultScale;
                float offX = 0.0f, offY = 0.0f;
                bool additive = false;
                bool behind = defaultBehind;
                bool critOnly = false;

                if (jsonHas(j, jsonKey)) {
                    if (j[jsonKey].is_string()) {
                        file = j[jsonKey].get<string>();
                    }
                    else if (j[jsonKey].is_object()) {
                        const auto& obj = j[jsonKey];
                        if (jsonHas(obj, "file") && obj["file"].is_string()) file = obj["file"].get<string>();
                        if (jsonHas(obj, "x") && obj["x"].is_number_integer()) rx = obj["x"].get<int>();
                        if (jsonHas(obj, "y") && obj["y"].is_number_integer()) ry = obj["y"].get<int>();
                        if (jsonHas(obj, "width") && obj["width"].is_number_integer()) rw = obj["width"].get<int>();
                        if (jsonHas(obj, "height") && obj["height"].is_number_integer()) rh = obj["height"].get<int>();
                        if (jsonHas(obj, "scale") && obj["scale"].is_number()) scaleMul = clamp(obj["scale"].get<float>(), 0.15f, 4.0f);
                        if (jsonHas(obj, "offsetX") && obj["offsetX"].is_number()) offX = clamp(obj["offsetX"].get<float>(), -512.0f, 512.0f);
                        if (jsonHas(obj, "offsetY") && obj["offsetY"].is_number()) offY = clamp(obj["offsetY"].get<float>(), -512.0f, 512.0f);
                        if (jsonHas(obj, "additive") && obj["additive"].is_boolean()) additive = obj["additive"].get<bool>();
                        if (jsonHas(obj, "behind") && obj["behind"].is_boolean()) behind = obj["behind"].get<bool>();
                        if (jsonHas(obj, "critOnly") && obj["critOnly"].is_boolean()) critOnly = obj["critOnly"].get<bool>();
                    }
                }
                else if (src.exists(defaultPng)) {
                    file = defaultPng;
                }
                else if (src.exists(defaultDds)) {
                    file = defaultDds;
                }

                if (file.empty()) return;
                RgbaImage decoImg;
                if (!src.loadImage(file, decoImg)) return;
                int sw = rw > 0 ? rw : decoImg.width;
                int sh = rh > 0 ? rh : decoImg.height;
                if (packDecoRegion(decoImg, rx, ry, sw, sh, packer, dst.sprite, pending)) {
                    const float aspect = (float)sw / (float)max(1, sh);
                    dst.inGameH = 40.0f * scaleMul;
                    dst.inGameW = dst.inGameH * aspect;
                    dst.offsetX = offX;
                    dst.offsetY = offY;
                    dst.additive = additive;
                    dst.behind = behind;
                    dst.critOnly = critOnly;
                }
            };

            loadCustomDeco("frontDeco", "front_deco.png", "front_deco.dds", out.frontDeco, false, 0.92f);
            loadCustomDeco("backDeco", "back_deco.png", "back_deco.dds", out.backDeco, false, 0.92f);
            loadCustomDeco("behindDeco", "behind_deco.png", "behind_deco.dds", out.behindDeco, true, 1.65f);

            if (meta.kind == SkinKind::CustomFont) {
                int fontSize = clamp(j.value("fontSize", 72), 24, 128);
                float outlineW = clamp(j.value("outlineWidth", 5.0f), 0.0f, 16.0f);
                float shear = clamp(j.value("italicShear", 0.0f), -0.45f, 0.45f);
                if (!jsonHas(j, "glyphSpacing")) {
                    out.glyphSpacing = -0.06f;
                }

                vector<uint8_t> fontBytes;
                vector<string> fontCandidates;
                if (jsonHas(j, "font") && j["font"].is_string() && !j["font"].get<string>().empty()) {
                    fontCandidates.push_back(j["font"].get<string>());
                }
                if (jsonHas(j, "fonts") && j["fonts"].is_array()) {
                    for (const auto& item : j["fonts"]) {
                        if (item.is_string() && !item.get<string>().empty()) {
                            fontCandidates.push_back(item.get<string>());
                        }
                    }
                }
                for (const auto& fc : fontCandidates) {
                    if (src.readFile(fc, fontBytes)) {
                        break;
                    }
                    auto sysFont = findWindowsFont({ fc.c_str() });
                    if (!sysFont.empty() && readFileBytesW(sysFont, fontBytes)) {
                        break;
                    }
                }
                // Zero-config font folder/.zip fallback: auto-pick first .ttf/.otf inside the source
                if (fontBytes.empty()) {
                    string autoFontRel;
                    if (src.findFirstByExtension(".ttf", autoFontRel) || src.findFirstByExtension(".otf", autoFontRel)) {
                        src.readFile(autoFontRel, fontBytes);
                    }
                }
                if (fontBytes.empty()) {
                    loadFallbackFontBytes(fontBytes, { "segoeuib.ttf", "arialbd.ttf" });
                }

                for (int si = 0; si < (int)StyleSlot::Count; ++si) {
                    const char* key = slotJsonKey((StyleSlot)si);
                    if (jsonHas(j, key) && j[key].is_object()) {
                        applySlotColorJson(j[key], out.slots[si]);
                    }
                }

                out.glyphSets.resize(1);
                if (!bakeFontGlyphSet(ftLib, fontBytes, fontSize, outlineW, shear,
                    "0123456789,.KM+-!", packer, out.glyphSets[0], pending))
                {
                    out.loadNote = "Failed to bake custom font.";
                    return false;
                }
                out.loadNote = meta.isZip ? "Loaded custom font skin (.zip)" : "Loaded custom font skin";
                return true;
            }

            // Custom Strip / Sheet or Loose PNGs
            const bool autoTrim = j.value("autoTrim", true);
            const bool defaultTintable = j.value("tintable", false);
            const string defaultGlyphs = j.value("glyphs", "0123456789");
            const int defaultCols = j.value("cols", 0);
            const int defaultRows = j.value("rows", 1);
            const int defaultOriginX = j.value("x", 0);
            const int defaultOriginY = j.value("y", 0);
            const int defaultCellW = j.value("cellWidth", 0);
            const int defaultCellH = j.value("cellHeight", 0);
            const json* rootRects = jsonHas(j, "rects") && j["rects"].is_object() ? &j["rects"] : nullptr;

            // Default custom PNG slots are pre-colored (white tint) unless tintable=true
            for (int si = 0; si < (int)StyleSlot::Count; ++si) {
                out.slots[si].tintable = defaultTintable;
                if (!defaultTintable) {
                    out.slots[si].topRgb = 0xFFFFFF;
                    out.slots[si].midRgb = 0xFFFFFF;
                    out.slots[si].botRgb = 0xFFFFFF;
                }
                out.slots[si].hasCustomSet = false;
                out.slots[si].glyphSetIndex = 0;
            }
            if (!defaultTintable) {
                out.slots[(int)StyleSlot::ManaShield].topRgb = 0x99E6FF;
                out.slots[(int)StyleSlot::ManaShield].midRgb = 0x55CCFF;
                out.slots[(int)StyleSlot::ManaShield].botRgb = 0x2288FF;
                out.slots[(int)StyleSlot::DoT].topRgb = 0xD9FF99;
                out.slots[(int)StyleSlot::DoT].midRgb = 0x88EE44;
                out.slots[(int)StyleSlot::DoT].botRgb = 0x44AA22;
            }

            // Reserve slots up front so pointers inside vector<GlyphSet> stay stable while building
            out.glyphSets.reserve((size_t)StyleSlot::Count);

            auto tryLoadSlot = [&](StyleSlot slot) -> bool {
                const char* key = slotJsonKey(slot);
                auto& pal = out.slots[(int)slot];
                string fileOrDir;
                string glyphs = defaultGlyphs;
                int cols = defaultCols;
                int rows = defaultRows;
                int ox = defaultOriginX;
                int oy = defaultOriginY;
                int cw = defaultCellW;
                int ch = defaultCellH;
                const json* rects = rootRects;

                if (jsonHas(j, key)) {
                    if (j[key].is_string()) {
                        fileOrDir = j[key].get<string>();
                    }
                    else if (j[key].is_object()) {
                        const auto& obj = j[key];
                        applySlotColorJson(obj, pal);
                        if (jsonHas(obj, "file") && obj["file"].is_string()) fileOrDir = obj["file"].get<string>();
                        else if (jsonHas(obj, "dir") && obj["dir"].is_string()) fileOrDir = obj["dir"].get<string>();
                        if (jsonHas(obj, "glyphs") && obj["glyphs"].is_string()) glyphs = obj["glyphs"].get<string>();
                        if (jsonHas(obj, "cols") && obj["cols"].is_number_integer()) cols = obj["cols"].get<int>();
                        if (jsonHas(obj, "rows") && obj["rows"].is_number_integer()) rows = obj["rows"].get<int>();
                        if (jsonHas(obj, "x") && obj["x"].is_number_integer()) ox = obj["x"].get<int>();
                        if (jsonHas(obj, "y") && obj["y"].is_number_integer()) oy = obj["y"].get<int>();
                        if (jsonHas(obj, "cellWidth") && obj["cellWidth"].is_number_integer()) cw = obj["cellWidth"].get<int>();
                        if (jsonHas(obj, "cellHeight") && obj["cellHeight"].is_number_integer()) ch = obj["cellHeight"].get<int>();
                        if (jsonHas(obj, "rects") && obj["rects"].is_object()) rects = &obj["rects"];
                    }
                }
                else if (slot == StyleSlot::Normal && jsonHas(j, "sheet") && j["sheet"].is_string()) {
                    fileOrDir = j["sheet"].get<string>();
                }
                else {
                    // Auto-discover conventional filenames/folders (<slot>.png, <slot>.dds, <slot>/)
                    if (meta.kind == SkinKind::CustomStrip) {
                        if (src.exists(string(key) + ".png")) fileOrDir = string(key) + ".png";
                        else if (src.exists(string(key) + ".dds")) fileOrDir = string(key) + ".dds";
                    }
                    else {
                        if (src.hasAnyUnder(key) && (src.exists(string(key) + "/0.png") || src.exists(string(key) + "/0.dds"))) {
                            fileOrDir = key;
                        }
                        else if (slot == StyleSlot::Normal && (src.exists("0.png") || src.exists("0.dds"))) {
                            fileOrDir = ".";
                        }
                    }
                }

                if (fileOrDir.empty()) {
                    return false;
                }

                out.glyphSets.emplace_back();
                const int setIdx = (int)out.glyphSets.size() - 1;
                bool ok = false;

                if (meta.kind == SkinKind::CustomStrip) {
                    RgbaImage img;
                    if (src.loadImage(fileOrDir, img)) {
                        ok = packStripImageIntoSet(img, glyphs, cols, rows, rects, autoTrim, !pal.tintable,
                            packer, out.glyphSets[setIdx], pending, ox, oy, cw, ch);
                    }
                }
                else {
                    ok = packLooseSourceIntoSet(src, fileOrDir, autoTrim, !pal.tintable,
                        packer, out.glyphSets[setIdx], pending);
                }

                if (ok) {
                    pal.hasCustomSet = true;
                    pal.glyphSetIndex = setIdx;
                    if (!pal.tintable) {
                        pal.topRgb = pal.midRgb = pal.botRgb = 0xFFFFFF;
                    }
                    return true;
                }
                else {
                    out.glyphSets.pop_back();
                    return false;
                }
            };

            bool loadedNormal = tryLoadSlot(StyleSlot::Normal);
            for (int si = 1; si < (int)StyleSlot::Count; ++si) {
                tryLoadSlot((StyleSlot)si);
            }

            if (!loadedNormal && out.glyphSets.empty()) {
                out.loadNote = "No valid digit PNG/DDS images found in skin.";
                return false;
            }

            // Resolve fallback chain for slots without dedicated art
            for (int si = 0; si < (int)StyleSlot::Count; ++si) {
                if (out.slots[si].hasCustomSet) continue;
                StyleSlot cur = (StyleSlot)si;
                int guard = 0;
                while (!out.slots[(int)cur].hasCustomSet && cur != StyleSlot::Normal && guard++ < 8) {
                    cur = slotFallbackParent(cur);
                }
                out.slots[si].glyphSetIndex = out.slots[(int)cur].glyphSetIndex;
            }

            // Normalize scale so ~44px tall digits render cleanly at 1.0x regardless of source resolution
            if (!jsonHas(j, "scale") && !out.glyphSets.empty() && out.glyphSets[0].baseHeight > 8.0f) {
                out.baseScale = clamp(44.0f / out.glyphSets[0].baseHeight, 0.30f, 2.20f);
            }

            out.loadNote = string("Loaded custom skin (") + to_string(out.glyphSets.size()) +
                (out.glyphSets.size() == 1 ? " set" : " sets") + (meta.isZip ? ", .zip)" : ")");
            return true;
        }

        // ---- Scale & transition updates ----

        void updateBexonScales() {
            DWORD now = GetTickCount();
            if (lastScaleTick != 0 && now - lastScaleTick < 1000) {
                return;
            }
            lastScaleTick = now == 0 ? 1 : now;

            static const bool hasBexon = (GetModuleHandleA("Bexon.dll") != nullptr);
            if (!hasBexon) {
                interfaceScale = overlayScale = UIScale::current();
                return;
            }

            long iface = readBexonOption(L"MabiProInterfaceScale");
            long ovl = readBexonOption(L"MabiProOverlayScale");
            if (iface < 50 || iface > 1000) iface = 100;
            if (ovl < 50 || ovl > 1000) ovl = iface;
            interfaceScale = iface / 100.0f;
            overlayScale = ovl / 100.0f;
        }

        void checkRegionOrChannelJump() {
            uint64_t lid = ground::localId();
            if (lid != lastLocalId) {
                lastLocalId = lid;
                hasLastLocalPos = false;
                clearLivePopups();
                return;
            }

            void* localChar = ground::localCharacter();
            if (localChar == nullptr) {
                hasLastLocalPos = false;
                return;
            }

            float lx = 0.0f, ly = 0.0f, lz = 0.0f;
            if (ground::feetPosition(localChar, lx, ly, lz)) {
                if (hasLastLocalPos) {
                    float dx = lx - lastLocalX;
                    float dz = lz - lastLocalZ;
                    if (dx * dx + dz * dz > 1500.0f * 1500.0f) {
                        clearLivePopups();
                    }
                }
                lastLocalX = lx;
                lastLocalY = ly;
                lastLocalZ = lz;
                hasLastLocalPos = true;
            }
        }

        void clearLivePopups() {
            scoped_lock<mutex> lock(popupsMutex);
            for (auto& p : popups) {
                p.active = false;
            }
            targetStacks.clear();
        }

        // ---- Popup enqueuing (called from CCharacterSticker::ShowDamage hook & test buttons) ----

        void enqueuePopupLocked(ActivePopup p) {
            // Find free slot, or evict oldest non-crit (then oldest overall)
            int freeIdx = -1;
            int oldestNonCrit = -1;
            double oldestNonCritTime = 1e30;
            int oldestAny = 0;
            double oldestAnyTime = 1e30;

            for (int i = 0; i < kMaxPopups; ++i) {
                if (!popups[i].active) {
                    freeIdx = i;
                    break;
                }
                if (popups[i].revealTime < oldestAnyTime) {
                    oldestAnyTime = popups[i].revealTime;
                    oldestAny = i;
                }
                if (!popups[i].isCrit && popups[i].revealTime < oldestNonCritTime) {
                    oldestNonCritTime = popups[i].revealTime;
                    oldestNonCrit = i;
                }
            }

            int dst = freeIdx >= 0 ? freeIdx : (oldestNonCrit >= 0 ? oldestNonCrit : oldestAny);
            p.active = true;
            p.seed = nextPseudoRand(rngState);
            popups[dst] = p;
        }

        // Returns true if the popup was captured by Kanan (caller should suppress vanilla),
        // or false if this source category is unchecked / mod is disabled (caller invokes original).
        bool handleNativeShowDamage(void* sticker, int32_t damage, uint32_t flags, int32_t xOffset,
            uint32_t color, uint32_t delayMs)
        {
            if (!isEnabled || activeSkin.texture == nullptr) {
                return false;
            }

            RawStickerSnapshot st{};
            readStickerSafe(sticker, st);

            const bool hasCombatCtx = tl_combatStack.depth > 0 && tl_combatStack.items[tl_combatStack.depth - 1].valid;
            RawCombatantSnapshot ctx{};
            if (hasCombatCtx) {
                ctx = tl_combatStack.items[tl_combatStack.depth - 1];
            }

            const uint64_t targetId = st.targetId != 0 ? st.targetId : ctx.targetCharId;
            const uint64_t localId = ground::localId();
            void* localChar = ground::localCharacter();

            uint64_t attackerId = 0;
            if (hasCombatCtx) {
                attackerId = ctx.attackerId != 0 ? ctx.attackerId : ctx.indirectAttackerId;
            }

            const bool targetIsLocal = (localId != 0 && targetId == localId);
            const bool targetIsOwnPet = (!targetIsLocal && isLocalSlaveSafe(localChar, targetId));
            const bool attackerIsLocal = (localId != 0 && attackerId == localId);
            const bool attackerIsOwnPet = (!attackerIsLocal && isLocalSlaveSafe(localChar, attackerId));

            // Source attribution & independent user filter checkboxes
            bool shouldSkin = false;
            if (targetIsLocal || targetIsOwnPet) {
                shouldSkin = skinIncoming;
            }
            else if (attackerIsLocal) {
                shouldSkin = skinSelf;
            }
            else if (attackerIsOwnPet) {
                shouldSkin = skinPet;
            }
            else {
                shouldSkin = skinOthers;
            }

            if (!shouldSkin) {
                return false;
            }

            // World anchor resolution: prefer sticker headWorldPos -> bodyWorldPos -> character feet + 155
            auto isFiniteWorld = [](float x, float y, float z) {
                return isfinite(x) && isfinite(y) && isfinite(z) && (fabsf(x) + fabsf(y) + fabsf(z) > 1.0f);
            };

            float wx = 0.0f, wy = 0.0f, wz = 0.0f;
            bool hasWorld = false;
            if (st.valid && isFiniteWorld(st.headX, st.headY, st.headZ)) {
                wx = st.headX; wy = st.headY; wz = st.headZ;
                hasWorld = true;
            }
            else if (st.valid && isFiniteWorld(st.bodyX, st.bodyY, st.bodyZ)) {
                wx = st.bodyX; wy = st.bodyY; wz = st.bodyZ;
                hasWorld = true;
            }
            else {
                void* ch = st.character != nullptr ? st.character : ctx.targetChar;
                float fx = 0.0f, fy = 0.0f, fz = 0.0f;
                if (ch != nullptr && ground::feetPosition(ch, fx, fy, fz)) {
                    wx = fx; wy = fy + 155.0f; wz = fz;
                    hasWorld = true;
                }
            }

            const double now = nowSeconds();
            const bool isCrit = (flags & kFlagCrit) != 0;
            const bool isManaShieldColor = (color == kNativeManaShieldColor);

            auto pickSlot = [&](bool manaShield) -> StyleSlot {
                if (manaShield) return StyleSlot::ManaShield;
                if (!hasCombatCtx) {
                    // 7 PlayEffect DoTs (Poison, Sulfur, Mirage, Ice Spear shatter, Alchemy Shock, Rage of Wings)
                    return (targetIsLocal || targetIsOwnPet) ? StyleSlot::Incoming : StyleSlot::DoT;
                }
                if (targetIsLocal || targetIsOwnPet) {
                    return isCrit ? StyleSlot::IncomingCrit : StyleSlot::Incoming;
                }
                if (attackerIsLocal) {
                    return isCrit ? StyleSlot::Crit : StyleSlot::Normal;
                }
                if (attackerIsOwnPet) {
                    return isCrit ? StyleSlot::PetCrit : StyleSlot::Pet;
                }
                return isCrit ? StyleSlot::OtherCrit : StyleSlot::Other;
            };

            auto makePopup = [&](int32_t val, uint32_t fl, StyleSlot sl, double delaySec, bool critFx) -> ActivePopup {
                ActivePopup p{};
                p.targetId = targetId;
                p.damage = val;
                p.flags = fl;
                p.slot = sl;
                p.isCrit = critFx;
                p.hasWorldPos = hasWorld;
                p.worldX = wx;
                p.worldY = wy;
                p.worldZ = wz;
                p.screenX = st.anchorX * overlayScale;
                p.screenY = st.anchorY * overlayScale;
                p.xOffset = (float)xOffset;
                p.enqueueTime = now;
                p.revealTime = now + delaySec;
                p.revealed = false;
                return p;
            };

            scoped_lock<mutex> lock(popupsMutex);

            // Fix vanilla Mana Shield break drop: when both manaDamage > 0 and HP overflow damage > 0,
            // native code overwrites the blue Mana Shield number with red overflow + 500ms delay.
            // Emit BOTH the blue Mana Shield absorbed number (0ms) and the HP overflow number (180ms)!
            if (showManaShieldDual && hasCombatCtx &&
                (ctx.defenderFlag & kFlagManaShield) != 0 &&
                ctx.manaDamage > 0 && damage > 0 && color == kNativeRedColor)
            {
                enqueuePopupLocked(makePopup((int32_t)ctx.manaDamage, 0, StyleSlot::ManaShield, 0.0, false));
                double overflowDelay = delayMs > 0 ? min(0.22, delayMs * 0.001) : 0.18;
                enqueuePopupLocked(makePopup(damage, flags, pickSlot(false), overflowDelay, isCrit));
            }
            else {
                enqueuePopupLocked(makePopup(damage, flags, pickSlot(isManaShieldColor), delayMs * 0.001, isCrit && !isManaShieldColor));
            }

            return true;
        }

        // ---- Animation & Rendering ----

        StackMode effectiveStackMode() const {
            if (stackMode == 0) {
                return activeSkin.defaultStack;
            }
            return (StackMode)stackMode;
        }

        void assignRevealPhysics(ActivePopup& p, double now, bool isPreview) {
            p.revealed = true;
            const StackMode sm = effectiveStackMode();

            if (isPreview) {
                if (now - lastPreviewLaneTime > 0.48) {
                    previewLane = 0;
                }
                p.stackLane = previewLane % 6;
                ++previewLane;
                lastPreviewLaneTime = now;
            }
            else {
                auto& st = targetStacks[p.targetId];
                if (now - st.lastRevealTime > 0.42) {
                    st.lane = 0;
                }
                p.stackLane = st.lane % 8;
                ++st.lane;
                st.lastRevealTime = now;
            }

            // Deterministic per-popup horizontal velocity / slight tilt for FanArc mode
            const float u = ((float)(p.seed & 0xFFFFu) / 65535.0f) * 2.0f - 1.0f; // -1..+1
            if (sm == StackMode::FanArc || activeSkin.animPreset == AnimPreset::ArcFountain) {
                p.arcVx = u * 44.0f + (float)((p.stackLane % 2 == 0 ? 1 : -1) * 14);
                p.tiltDeg = u * 5.5f;
            }
            else {
                p.arcVx = 0.0f;
                p.tiltDeg = p.isCrit ? (u * 2.4f) : 0.0f;
            }
        }

        void renderSinglePopup(ImDrawList* dl, IDirect3DDevice9* dev, const ActivePopup& p,
            float baseX, float baseY, float uiScale, double now) const
        {
            if (activeSkin.texture == nullptr || activeSkin.glyphSets.empty()) {
                return;
            }

            const auto& pal = activeSkin.slots[(int)p.slot];
            const int gsIdx = clamp(pal.glyphSetIndex, 0, (int)activeSkin.glyphSets.size() - 1);
            const auto& gs = activeSkin.glyphSets[gsIdx];

            const float durationSec = max(0.35f, (activeSkin.durationMs * 0.001f) / max(0.25f, animSpeed));
            const float elapsed = (float)(now - p.revealTime);
            const float t = elapsed / durationSec;
            if (t < 0.0f || t > 1.0f) {
                return;
            }

            // Animation curve evaluation
            float animScale = 1.0f;
            float dy = 0.0f;
            float dx = 0.0f;
            float alpha = 1.0f;
            float shakeX = 0.0f;
            float shakeY = 0.0f;
            float burstScale = 0.0f;
            float burstAlpha = 0.0f;
            float burstAngle = 0.0f;

            const float rise = activeSkin.risePx * uiScale;
            const StackMode sm = effectiveStackMode();

            switch (activeSkin.animPreset) {
            case AnimPreset::MapleBounce: {
                if (t < 0.14f) {
                    float k = t / 0.14f;
                    animScale = 0.46f + 0.54f * easeOutBack(k, 2.3f);
                }
                else if (t < 0.24f) {
                    float k = (t - 0.14f) / 0.10f;
                    animScale = 1.0f + 0.05f * sinf(k * kPi);
                }
                dy = -rise * easeOutCubic(t);
                if (t > 0.72f) {
                    alpha = 1.0f - (t - 0.72f) / 0.28f;
                }
                break;
            }
            case AnimPreset::ModernMabi: {
                if (t < 0.12f) {
                    float k = easeOutCubic(t / 0.12f);
                    animScale = 1.48f - 0.48f * k;
                }
                dy = -rise * powf(t, 0.72f);
                if (t > 0.65f) {
                    float k = (t - 0.65f) / 0.35f;
                    alpha = 1.0f - k * k;
                }
                break;
            }
            case AnimPreset::MabiClassic: {
                animScale = (t < 0.125f) ? 1.85f : 1.0f;
                dy = -rise * t;
                if (t > 0.78f) {
                    alpha = 1.0f - (t - 0.78f) / 0.22f;
                }
                break;
            }
            case AnimPreset::ArcFountain: {
                if (t < 0.13f) {
                    animScale = 0.55f + 0.45f * easeOutBack(t / 0.13f, 1.9f);
                }
                const float dt = elapsed * animSpeed;
                dx = p.arcVx * dt * uiScale;
                dy = (-125.0f * dt + 85.0f * dt * dt) * uiScale;
                if (t > 0.68f) {
                    alpha = 1.0f - (t - 0.68f) / 0.32f;
                }
                break;
            }
            }

            // Stack offset
            const float totalScale = activeSkin.baseScale * pal.scaleMul * uiScale * animScale;
            const float baseDigitH = gs.baseHeight * activeSkin.baseScale * pal.scaleMul * uiScale;

            if (sm == StackMode::MapleCascade) {
                dy -= (float)p.stackLane * baseDigitH * 0.88f;
                dx += (float)((p.stackLane % 2 == 0) ? -1 : 1) * (p.stackLane > 0 ? 6.0f * uiScale : 0.0f);
            }
            else if (sm == StackMode::FanArc) {
                if (activeSkin.animPreset != AnimPreset::ArcFountain) {
                    const float dt = elapsed * animSpeed;
                    dx += p.arcVx * dt * uiScale;
                    dy -= (float)p.stackLane * baseDigitH * 0.42f;
                }
                else {
                    dy -= (float)p.stackLane * baseDigitH * 0.38f;
                }
            }
            else {
                // Classic overlap: native xOffset + subtle vertical step so multi-hits remain readable
                dx += p.xOffset * uiScale;
                dy -= (float)(p.stackLane % 4) * baseDigitH * 0.45f;
            }

            // Crit impact micro-shake & burst timing
            if (p.isCrit && elapsed < 0.10f) {
                float decay = 1.0f - (elapsed / 0.10f);
                shakeX = sinf(elapsed * 190.0f + (float)(p.seed & 0xFFu)) * 3.0f * uiScale * decay;
                shakeY = cosf(elapsed * 230.0f) * 2.2f * uiScale * decay;
            }
            if (p.isCrit && showCritBurst && activeSkin.critBurstStyle != CritBurstStyle::None) {
                if (t < 0.18f) {
                    burstScale = easeOutBack(t / 0.18f, 1.5f);
                }
                else {
                    burstScale = 1.0f + (t - 0.18f) * 0.25f;
                }
                burstAlpha = t < 0.55f ? 1.0f : clamp01(1.0f - (t - 0.55f) / 0.35f);
                burstAngle = t * 0.35f;
            }

            alpha = clamp01(alpha) * opacity * pal.opacityMul;
            if (alpha <= 0.01f) {
                return;
            }

            // Format string & measure total width
            const string text = formatDamageNumber(p.damage, numberFormat, gs);
            if (text.empty()) {
                return;
            }

            const float firstMul = (useFirstDigitScale && activeSkin.firstDigitScale > 1.001f)
                ? activeSkin.firstDigitScale : 1.0f;
            const float kerningPx = gs.avgWidth * activeSkin.glyphSpacing;

            struct LaidOutChar {
                const GlyphEntry* ge;
                float penX;
                float charScale;
            };
            LaidOutChar layout[32]{};
            int count = 0;
            float cursorX = 0.0f;

            for (size_t i = 0; i < text.size() && count < 32; ++i) {
                auto it = gs.glyphs.find(text[i]);
                if (it == gs.glyphs.end() || !it->second.valid) {
                    continue;
                }
                const float cs = (count == 0) ? (totalScale * firstMul) : totalScale;
                layout[count++] = LaidOutChar{ &it->second, cursorX, cs };
                cursorX += it->second.advanceX * cs;
                if (i + 1 < text.size()) {
                    cursorX += kerningPx * totalScale;
                }
            }
            if (count == 0) {
                return;
            }

            const float totalW = cursorX;
            const float centerX = baseX + dx + shakeX;
            const float centerY = baseY + dy + shakeY;
            const float startX = centerX - totalW * 0.5f;
            const float baselineY = centerY + gs.baseHeight * 0.5f * totalScale;

            const float tiltRad = p.tiltDeg * (kPi / 180.0f);
            const float cosR = cosf(tiltRad);
            const float sinR = sinf(tiltRad);
            const ImVec2 pivot{ centerX, centerY };

            // 1) Optional Crit Burst FX behind digits
            if (p.isCrit && showCritBurst && burstAlpha > 0.01f && activeSkin.critBurstStyle != CritBurstStyle::None) {
                const AtlasSprite* burstSp = nullptr;
                switch (activeSkin.critBurstStyle) {
                case CritBurstStyle::Starburst:     burstSp = &activeSkin.burstStarburst; break;
                case CritBurstStyle::DiagonalSlash: burstSp = &activeSkin.burstSlash; break;
                case CritBurstStyle::NeonRing:      burstSp = &activeSkin.burstNeon; break;
                case CritBurstStyle::Custom:        burstSp = &activeSkin.burstCustom; break;
                default: break;
                }

                if (burstSp != nullptr && burstSp->valid) {
                    float bw = 0.0f, bh = 0.0f, bx = centerX, by = centerY;
                    if (activeSkin.critBurstStyle == CritBurstStyle::Starburst) {
                        // MapleStory style: positioned at top-left of leading digit
                        float sz = gs.baseHeight * totalScale * 1.65f * burstScale;
                        bw = sz;
                        bh = sz;
                        bx = startX + gs.avgWidth * totalScale * 0.15f;
                        by = baselineY - gs.baseHeight * totalScale * firstMul * 0.85f;
                    }
                    else if (activeSkin.critBurstStyle == CritBurstStyle::DiagonalSlash) {
                        bw = max(totalW * 1.45f, gs.baseHeight * totalScale * 2.4f) * burstScale;
                        bh = gs.baseHeight * totalScale * 1.55f * burstScale;
                        bx = centerX;
                        by = centerY;
                    }
                    else {
                        float sz = max(totalW * 1.25f, gs.baseHeight * totalScale * 2.1f) * burstScale;
                        bw = sz;
                        bh = sz * (burstSp->h / max(1.0f, burstSp->w));
                        bx = centerX;
                        by = centerY;
                    }

                    const uint8_t ba = (uint8_t)clamp((int)lroundf(burstAlpha * alpha * 255.0f), 0, 255);
                    const ImU32 bcol = IM_COL32(255, 255, 255, ba);

                    if (activeSkin.useAdditiveCritBurst && dev != nullptr) {
                        dl->AddCallback(setAdditiveBlendCallback, (void*)dev, 0);
                    }

                    const float bCos = cosf(burstAngle);
                    const float bSin = sinf(burstAngle);
                    drawSpriteGradient3(dl, activeSkin.texture, *burstSp,
                        bx - bw * 0.5f, by - bh * 0.5f, bw, bh,
                        ImVec2{ bx, by }, bCos, bSin, bcol, bcol, bcol, false);

                    if (activeSkin.useAdditiveCritBurst && dev != nullptr) {
                        dl->AddCallback(ImDrawCallback_ResetRenderState, nullptr);
                    }
                }
            }

            // Shared helper for Left (0), Right (1), and Center/Behind (2) decorations
            const uint8_t aByte = (uint8_t)clamp((int)lroundf(alpha * 255.0f), 0, 255);
            const bool hasAnyDeco = showDecorations &&
                (activeSkin.frontDeco.sprite.valid || activeSkin.backDeco.sprite.valid || activeSkin.behindDeco.sprite.valid);
            const float decoScale = uiScale * animScale * pal.scaleMul;
            const float digitTopY = baselineY - gs.baseHeight * totalScale;
            const ImU32 decoCol = IM_COL32(255, 255, 255, aByte);

            auto drawDecoPass = [&](bool behindPass) {
                if (!hasAnyDeco) return;
                auto drawOne = [&](const DecoSpec& deco, int anchor) {
                    if (!deco.sprite.valid || deco.behind != behindPass) return;
                    if (deco.critOnly && !p.isCrit) return;
                    const float dw = deco.inGameW * decoScale;
                    const float dh = deco.inGameH * decoScale;
                    float dxPos = 0.0f;
                    float dyPos = 0.0f;
                    if (anchor == 2) { // Center / Behind
                        dxPos = centerX - dw * 0.5f + deco.offsetX * decoScale;
                        dyPos = centerY - dh * 0.5f + deco.offsetY * decoScale;
                    }
                    else if (anchor == 1) { // Right (backDeco)
                        dxPos = startX + totalW + deco.offsetX * decoScale;
                        dyPos = digitTopY + deco.offsetY * decoScale;
                    }
                    else { // Left (frontDeco)
                        dxPos = startX - dw + deco.offsetX * decoScale;
                        dyPos = digitTopY + deco.offsetY * decoScale;
                    }

                    if (deco.additive && dev != nullptr) {
                        dl->AddCallback(setAdditiveBlendCallback, (void*)dev, 0);
                    }
                    drawSpriteGradient3(dl, activeSkin.texture, deco.sprite,
                        dxPos, dyPos, dw, dh,
                        pivot, cosR, sinR, decoCol, decoCol, decoCol, false);
                    if (deco.additive && dev != nullptr) {
                        dl->AddCallback(ImDrawCallback_ResetRenderState, nullptr);
                    }
                };

                if (behindPass) {
                    drawOne(activeSkin.behindDeco, 2);
                    drawOne(activeSkin.frontDeco, 0);
                    drawOne(activeSkin.backDeco, 1);
                }
                else {
                    drawOne(activeSkin.frontDeco, 0);
                    drawOne(activeSkin.backDeco, 1);
                    drawOne(activeSkin.behindDeco, 2);
                }
            };

            // 1b) Behind-digit decorations (behind_deco.png and any side icon marked behind: true)
            drawDecoPass(true);

            // 2) Shadow + Outline pass (drawn behind all fills so tight overlapping kerning looks super clean!)
            const ImU32 shadowCol = IM_COL32(0, 0, 0, (uint8_t)clamp((int)lroundf(alpha * activeSkin.shadowAlpha * 255.0f), 0, 255));
            const ImU32 outlineCol = makeImCol(pal.outlineRgb, aByte);

            if (!gs.precolored) {
                // Drop shadow pass
                if (activeSkin.shadowAlpha > 0.01f &&
                    (fabsf(activeSkin.shadowOffsetX) > 0.05f || fabsf(activeSkin.shadowOffsetY) > 0.05f))
                {
                    for (int i = 0; i < count; ++i) {
                        const auto& lc = layout[i];
                        const AtlasSprite& sp = lc.ge->outline.valid ? lc.ge->outline : lc.ge->fill;
                        if (!sp.valid) continue;
                        float gx = startX + lc.penX + (sp.offsetX + activeSkin.shadowOffsetX) * lc.charScale;
                        float gy = baselineY - (sp.offsetY - activeSkin.shadowOffsetY) * lc.charScale;
                        drawSpriteGradient3(dl, activeSkin.texture, sp,
                            gx, gy, sp.w * lc.charScale, sp.h * lc.charScale,
                            pivot, cosR, sinR, shadowCol, shadowCol, shadowCol, false);
                    }
                }

                // Outline pass
                for (int i = 0; i < count; ++i) {
                    const auto& lc = layout[i];
                    if (!lc.ge->outline.valid) continue;
                    const AtlasSprite& sp = lc.ge->outline;
                    float gx = startX + lc.penX + sp.offsetX * lc.charScale;
                    float gy = baselineY - sp.offsetY * lc.charScale;
                    drawSpriteGradient3(dl, activeSkin.texture, sp,
                        gx, gy, sp.w * lc.charScale, sp.h * lc.charScale,
                        pivot, cosR, sinR, outlineCol, outlineCol, outlineCol, false);
                }
            }

            // 3) Fill pass (3-stop vertical gradient for font/tintable skins, full artwork colors for PNG/DDS skins)
            const ImU32 colTop = makeImCol(pal.topRgb, aByte);
            const ImU32 colMid = makeImCol(pal.midRgb, aByte);
            const ImU32 colBot = makeImCol(pal.botRgb, aByte);
            const bool useGrad = !gs.precolored || pal.tintable;

            if (activeSkin.digitsAdditive && dev != nullptr) {
                dl->AddCallback(setAdditiveBlendCallback, (void*)dev, 0);
            }

            for (int i = 0; i < count; ++i) {
                const auto& lc = layout[i];
                const AtlasSprite& sp = lc.ge->fill;
                if (!sp.valid) continue;
                float gx = startX + lc.penX + sp.offsetX * lc.charScale;
                float gy = baselineY - sp.offsetY * lc.charScale;
                drawSpriteGradient3(dl, activeSkin.texture, sp,
                    gx, gy, sp.w * lc.charScale, sp.h * lc.charScale,
                    pivot, cosR, sinR, colTop, colMid, colBot, useGrad);
            }

            if (activeSkin.digitsAdditive && dev != nullptr) {
                dl->AddCallback(ImDrawCallback_ResetRenderState, nullptr);
            }

            // 3b) Front-layered Decorations (Official Mabi <Decoration> & custom decos with behind: false)
            drawDecoPass(false);

            // 4) Extra Combat Label (Finish / One Shot Finish / First Attack / Clean Hit / Last Blow / skin CRITICAL badge)
            if (showExtraLabels && !activeSkin.labelFont.glyphs.empty()) {
                const string label = formatExtraLabel(p.flags, activeSkin.critBadgeText);
                if (!label.empty()) {
                    const float labelScale = clamp(uiScale * animScale * 0.62f, 0.35f, 1.8f);
                    float lw = 0.0f;
                    for (char ch : label) {
                        auto it = activeSkin.labelFont.glyphs.find(ch);
                        if (it != activeSkin.labelFont.glyphs.end() && it->second.valid) {
                            lw += it->second.advanceX * labelScale;
                        }
                    }

                    float lx = centerX - lw * 0.5f;
                    const float ly = baselineY - gs.baseHeight * totalScale * firstMul - 6.0f * uiScale;
                    const ImU32 lOut = IM_COL32(12, 10, 22, aByte);
                    const ImU32 lTop = makeImCol(p.isCrit ? 0xFFF7B2 : 0xFFFFFF, aByte);
                    const ImU32 lBot = makeImCol(p.isCrit ? 0xFF6B35 : pal.midRgb, aByte);

                    float pen = lx;
                    for (char ch : label) {
                        auto it = activeSkin.labelFont.glyphs.find(ch);
                        if (it == activeSkin.labelFont.glyphs.end() || !it->second.valid) continue;
                        const auto& ge = it->second;
                        if (ge.outline.valid) {
                            drawSpriteGradient3(dl, activeSkin.texture, ge.outline,
                                pen + ge.outline.offsetX * labelScale,
                                ly - ge.outline.offsetY * labelScale,
                                ge.outline.w * labelScale, ge.outline.h * labelScale,
                                pivot, 1.0f, 0.0f, lOut, lOut, lOut, false);
                        }
                        if (ge.fill.valid) {
                            drawSpriteGradient3(dl, activeSkin.texture, ge.fill,
                                pen + ge.fill.offsetX * labelScale,
                                ly - ge.fill.offsetY * labelScale,
                                ge.fill.w * labelScale, ge.fill.h * labelScale,
                                pivot, 1.0f, 0.0f, lTop, lTop, lBot, true);
                        }
                        pen += ge.advanceX * labelScale;
                    }
                }
            }
        }

        // ---- Test popup spawners ----

        void spawnPreviewPopup(int32_t dmg, uint32_t flags, StyleSlot slot, double delaySec, float xNorm = 0.5f) {
            const double now = nowSeconds();
            int freeIdx = 0;
            double oldest = 1e30;
            for (int i = 0; i < (int)previewPopups.size(); ++i) {
                if (!previewPopups[i].active) {
                    freeIdx = i;
                    break;
                }
                if (previewPopups[i].revealTime < oldest) {
                    oldest = previewPopups[i].revealTime;
                    freeIdx = i;
                }
            }

            ActivePopup p{};
            p.active = true;
            p.isPreview = true;
            p.revealed = false;
            p.damage = dmg;
            p.flags = flags;
            p.slot = slot;
            p.isCrit = (flags & kFlagCrit) != 0;
            p.screenX = xNorm; // normalized X (0..1) inside preview box
            p.screenY = 0.72f; // normalized Y inside preview box
            p.enqueueTime = now;
            p.revealTime = now + delaySec;
            p.seed = nextPseudoRand(rngState);
            previewPopups[freeIdx] = p;
        }

        void spawnWorldTestPopup(int32_t dmg, uint32_t flags, StyleSlot slot, double delaySec) {
            void* localChar = ground::localCharacter();
            if (localChar == nullptr) {
                return;
            }
            float fx = 0.0f, fy = 0.0f, fz = 0.0f;
            if (!ground::feetPosition(localChar, fx, fy, fz)) {
                return;
            }

            const double now = nowSeconds();
            ActivePopup p{};
            p.targetId = ground::localId();
            p.damage = dmg;
            p.flags = flags;
            p.slot = slot;
            p.isCrit = (flags & kFlagCrit) != 0;
            p.hasWorldPos = true;
            p.worldX = fx;
            p.worldY = fy + 165.0f;
            p.worldZ = fz;
            p.enqueueTime = now;
            p.revealTime = now + delaySec;
            p.revealed = false;

            scoped_lock<mutex> lock(popupsMutex);
            enqueuePopupLocked(p);
        }

        // ---- Per-frame live overlay rendering ----

        void onFrame() {
            auto d3d9 = g_kanan != nullptr ? g_kanan->getD3D9Hook() : nullptr;
            IDirect3DDevice9* dev = d3d9 != nullptr ? d3d9->getDevice() : nullptr;
            if (dev == nullptr) {
                return;
            }

            if (dev != device) {
                activeSkin.releaseTexture();
                device = dev;
                if (isEnabled || uiOpened) {
                    pendingAtlasRebuild = true;
                }
            }

            // Defer ESL pack reads and D3D9 atlas allocation while Damage Skins is disabled.
            if (!isEnabled) {
                return;
            }

            // Rebuild atlas if it hasn't been built yet (safe here BEFORE emitting any draw cmds)
            if (activeSkin.texture == nullptr) {
                if (!catalogScanned) {
                    scanCatalog();
                }
                rebuildAtlas(dev);
            }

            // If user selected Classic Native before ESL pack filesystem finished mounting, retry once
            if (selectedSkinId == "classic_native" && !activeSkin.usedNativeInterfaceDds && !retriedNativeDds &&
                ground::localId() != 0)
            {
                retriedNativeDds = true;
                pendingAtlasRebuild = true;
            }

            if (activeSkin.texture == nullptr) {
                return;
            }

            updateBexonScales();
            checkRegionOrChannelJump();

            const double now = nowSeconds();
            const float durationSec = max(0.35f, (activeSkin.durationMs * 0.001f) / max(0.25f, animSpeed));

            // Collect visible popups sorted oldest -> newest so newer cascade hits draw cleanly on top
            ActivePopup* visible[kMaxPopups]{};
            int visCount = 0;

            {
                scoped_lock<mutex> lock(popupsMutex);
                for (int i = 0; i < kMaxPopups; ++i) {
                    auto& p = popups[i];
                    if (!p.active) continue;

                    if (now < p.revealTime) {
                        continue; // delayed popup: stay invisible until reveal time
                    }

                    if (!p.revealed) {
                        assignRevealPhysics(p, now, false);
                    }

                    if ((float)(now - p.revealTime) > durationSec) {
                        p.active = false;
                        continue;
                    }

                    visible[visCount++] = &p;
                }

                // Prune stale target stack trackers occasionally
                if (targetStacks.size() > 64) {
                    for (auto it = targetStacks.begin(); it != targetStacks.end();) {
                        if (now - it->second.lastRevealTime > 2.0) {
                            it = targetStacks.erase(it);
                        }
                        else {
                            ++it;
                        }
                    }
                }
            }

            if (visCount == 0) {
                return;
            }

            sort(visible, visible + visCount, [](const ActivePopup* a, const ActivePopup* b) {
                if (a->revealTime != b->revealTime) return a->revealTime < b->revealTime;
                return a->stackLane < b->stackLane;
            });

            // Query view-projection matrix ONCE for the entire frame
            float vp[16]{};
            const bool hasVp = ground::viewProjectionMatrix(vp);
            const ImVec2 disp = ImGui::GetIO().DisplaySize;
            const float dispW = disp.x;
            const float dispH = disp.y;

            // Optional UI window occlusion (matching EntityHP.cpp)
            UiOccluder occluders[64]{};
            int occluderCount = 0;
            if (occludeByUI) {
                occluderCount = readUiOccludersSafe(interfaceScale, occluders, 64);
            }

            const float effectiveUiScale = (scaleMode == 0 ? overlayScale : 1.0f) * scale;
            ImDrawList* dl = ImGui::GetBackgroundDrawList();

            for (int i = 0; i < visCount; ++i) {
                const ActivePopup& p = *visible[i];
                float sx = p.screenX;
                float sy = p.screenY;

                if (p.hasWorldPos && hasVp && dispW > 1.0f && dispH > 1.0f) {
                    const float cx = p.worldX * vp[0] + p.worldY * vp[4] + p.worldZ * vp[8] + vp[12];
                    const float cy = p.worldX * vp[1] + p.worldY * vp[5] + p.worldZ * vp[9] + vp[13];
                    const float cw = p.worldX * vp[3] + p.worldY * vp[7] + p.worldZ * vp[11] + vp[15];
                    if (cw <= 0.001f) {
                        continue; // behind camera
                    }
                    const float invW = 1.0f / cw;
                    sx = (cx * invW * 0.5f + 0.5f) * dispW;
                    sy = (0.5f - cy * invW * 0.5f) * dispH;
                }

                sy += verticalOffset * effectiveUiScale - 16.0f * effectiveUiScale;

                if (sx < -180.0f || sx > dispW + 180.0f || sy < -180.0f || sy > dispH + 180.0f) {
                    continue;
                }

                if (occluderCount > 0) {
                    bool hidden = false;
                    for (int w = 0; w < occluderCount; ++w) {
                        const auto& r = occluders[w];
                        if (sx >= r.x1 && sx <= r.x2 && sy >= r.y1 && sy <= r.y2) {
                            hidden = true;
                            break;
                        }
                    }
                    if (hidden) {
                        continue;
                    }
                }

                renderSinglePopup(dl, dev, p, sx, sy, effectiveUiScale, now);
            }
        }

        // Safe point AFTER ImGui_ImplDX9_RenderDrawData() to swap/rebuild D3D9 textures!
        void onFrameDrawn() {
            if (hasPendingBridgeImport.exchange(false)) {
                PendingBridgeImport req{};
                {
                    scoped_lock<mutex> lk(bridgeMutex);
                    req = move(pendingBridgeImport);
                }
                scanCatalog();
                for (const auto& m : catalog) {
                    if (m.id == req.primaryId ||
                        (!req.altOfficialId.empty() && m.id == req.altOfficialId) ||
                        (!req.savedPath.empty() && m.sourcePath == req.savedPath))
                    {
                        selectedSkinId = m.id;
                        break;
                    }
                }
                if (req.equip) {
                    isEnabled = true;
                }
                uiStatus = req.statusMsg;
                retriedNativeDds = false;
                pendingCatalogRescan = false;
                pendingAtlasRebuild = true;
            }

            if ((!isEnabled && !uiOpened) || (!pendingAtlasRebuild && !pendingCatalogRescan)) {
                return;
            }

            if (pendingCatalogRescan) {
                pendingCatalogRescan = false;
                scanCatalog();
                pendingAtlasRebuild = true;
            }

            if (pendingAtlasRebuild) {
                auto d3d9 = g_kanan != nullptr ? g_kanan->getD3D9Hook() : nullptr;
                IDirect3DDevice9* dev = d3d9 != nullptr ? d3d9->getDevice() : nullptr;
                if (dev != nullptr) {
                    rebuildAtlas(dev);
                }
            }
        }

        // ---- UI & Live Animated Mini-Preview ----

        void drawPreviewBox(IDirect3DDevice9* dev) {
            const float availW = max(240.0f, ImGui::GetContentRegionAvail().x);
            const float boxH = 128.0f;
            const ImVec2 p0 = ImGui::GetCursorScreenPos();
            const ImVec2 p1{ p0.x + availW, p0.y + boxH };

            ImDrawList* dl = ImGui::GetWindowDrawList();
            dl->AddRectFilledMultiColor(p0, p1,
                IM_COL32(18, 22, 34, 240), IM_COL32(22, 26, 42, 240),
                IM_COL32(12, 14, 22, 245), IM_COL32(14, 16, 26, 245));
            dl->AddRect(p0, p1, IM_COL32(95, 110, 145, 110), 6.0f);

            // Subtle arena floor line
            const float floorY = p1.y - 22.0f;
            dl->AddLine(ImVec2{ p0.x + 12.0f, floorY }, ImVec2{ p1.x - 12.0f, floorY },
                IM_COL32(120, 140, 185, 45), 1.0f);

            // Auto-play a lively showcase cycle every ~0.85s while UI is open
            const double now = nowSeconds();
            if (now - lastPreviewAutoTime > 0.85) {
                lastPreviewAutoTime = now;
                switch (previewCycleStep % 5) {
                case 0: spawnPreviewPopup(12450, 0, StyleSlot::Normal, 0.0, 0.48f); break;
                case 1: spawnPreviewPopup(38920, kFlagCrit, StyleSlot::Crit, 0.0, 0.52f); break;
                case 2: spawnPreviewPopup(6480, 0, StyleSlot::Pet, 0.0, 0.36f); break;
                case 3: spawnPreviewPopup(1820, 0, StyleSlot::ManaShield, 0.0, 0.64f); break;
                case 4: spawnPreviewPopup(54210, kFlagCrit | kFlagFinish, StyleSlot::Crit, 0.0, 0.50f); break;
                }
                ++previewCycleStep;
            }

            const float durationSec = max(0.35f, (activeSkin.durationMs * 0.001f) / max(0.25f, animSpeed));
            ActivePopup* vis[32]{};
            int visN = 0;

            for (auto& p : previewPopups) {
                if (!p.active) continue;
                if (now < p.revealTime) continue;
                if (!p.revealed) {
                    assignRevealPhysics(p, now, true);
                }
                if ((float)(now - p.revealTime) > durationSec) {
                    p.active = false;
                    continue;
                }
                vis[visN++] = &p;
            }

            sort(vis, vis + visN, [](const ActivePopup* a, const ActivePopup* b) {
                return a->revealTime < b->revealTime;
            });

            dl->PushClipRect(p0, p1, true);
            const float previewScale = clamp(scale * 0.82f, 0.45f, 1.35f);
            for (int i = 0; i < visN; ++i) {
                const auto& p = *vis[i];
                float bx = p0.x + availW * p.screenX;
                float by = p0.y + boxH * p.screenY;
                renderSinglePopup(dl, dev, p, bx, by, previewScale, now);
            }
            dl->PopClipRect();

            ImGui::Dummy(ImVec2{ availW, boxH });
        }

        void openSkinStudioInBrowser() {
            if (!bridgeRunning.load()) {
                startBridgeServer();
            }
            constexpr wchar_t kStudioPage[] = L"MabiDamageSkinStudio_Standalone.html";
            vector<fs::path> searchDirs;

            wchar_t exePath[MAX_PATH]{};
            if (GetModuleFileNameW(nullptr, exePath, MAX_PATH) > 0) {
                searchDirs.push_back(fs::path(exePath).parent_path());
            }
            auto root = skinsRootPath();
            if (!root.empty()) {
                searchDirs.push_back(root);
                searchDirs.push_back(root.parent_path());
            }

            error_code ec;
            fs::path found;
            for (const auto& d : searchDirs) {
                if (d.empty()) continue;
                fs::path cand = d / kStudioPage;
                if (fs::exists(cand, ec) && fs::is_regular_file(cand, ec)) {
                    found = cand;
                    break;
                }
            }

            if (found.empty()) {
                uiStatus = "MabiDamageSkinStudio_Standalone.html not found in your Mabinogi folder.";
                return;
            }

            // Launch via C:\Windows\explorer.exe so the browser never inherits the game's admin rights
            wchar_t winDir[MAX_PATH]{};
            DWORD winLen = GetWindowsDirectoryW(winDir, MAX_PATH);
            wstring explorer = (winLen > 0 && winLen < MAX_PATH ? (wstring(winDir) + L"\\") : wstring{}) + L"explorer.exe";
            wstring quoted = L"\"" + found.wstring() + L"\"";
            auto res = (intptr_t)ShellExecuteW(nullptr, L"open", explorer.c_str(), quoted.c_str(), nullptr, SW_SHOWNORMAL);
            uiStatus = res > 32 ? "Opened Damage Skin Studio in your browser." : "Failed to launch Damage Skin Studio.";
        }

        void importSkinFromDialog() {
            ensureSkinsFolderAndReadme();
            auto root = skinsRootPath();
            if (root.empty()) {
                return;
            }

            wchar_t fileBuf[MAX_PATH * 4]{};
            OPENFILENAMEW ofn{};
            ofn.lStructSize = sizeof(ofn);
            ofn.hwndOwner = g_kanan != nullptr ? g_kanan->getWindow() : nullptr;
            ofn.lpstrFilter = L"Damage Skins (*.zip;*.png;*.dds;*.ttf;*.otf;DamageSkinDesc.xml)\0*.zip;*.png;*.dds;*.ttf;*.otf;DamageSkinDesc.xml\0All Files (*.*)\0*.*\0";
            ofn.lpstrFile = fileBuf;
            ofn.nMaxFile = (DWORD)(sizeof(fileBuf) / sizeof(fileBuf[0]));
            ofn.lpstrTitle = L"Import Damage Skin (.zip, PNG/DDS strip, .ttf/.otf font, or DamageSkinDesc.xml)";
            ofn.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR;

            if (!GetOpenFileNameW(&ofn)) {
                return;
            }

            fs::path picked(fileBuf);
            string ext = narrow(picked.extension().wstring());
            transform(ext.begin(), ext.end(), ext.begin(), [](unsigned char c) { return (char)tolower(c); });
            string fname = narrow(picked.filename().wstring());
            string fnameLower = fname;
            transform(fnameLower.begin(), fnameLower.end(), fnameLower.begin(), [](unsigned char c) { return (char)tolower(c); });

            error_code ec;
            string importedId;

            if (ext == ".zip") {
                fs::path dst = root / picked.filename();
                if (fs::copy_file(picked, dst, fs::copy_options::overwrite_existing, ec)) {
                    importedId = "zip:" + narrow(picked.stem().wstring());
                    uiStatus = "Imported ZIP skin: " + fname;
                }
                else {
                    uiStatus = "Failed to copy ZIP file into KananDamageSkins/.";
                    return;
                }
            }
            else if (fnameLower == "damageskindesc.xml") {
                fs::path dstDir = root / L"OfficialMabi";
                fs::create_directories(dstDir, ec);
                fs::copy_file(picked, dstDir / L"DamageSkinDesc.xml", fs::copy_options::overwrite_existing, ec);

                // Copy any sibling or ../gfx/gui/ GUI_damageskin*.dds/.png files automatically
                int copiedSheets = 0;
                vector<fs::path> searchDirs{ picked.parent_path(), picked.parent_path().parent_path() / L"gfx" / L"gui" };
                for (const auto& sd : searchDirs) {
                    if (!fs::exists(sd, ec) || !fs::is_directory(sd, ec)) continue;
                    for (const auto& e : fs::directory_iterator(sd, ec)) {
                        if (ec || !e.is_regular_file()) continue;
                        string n = narrow(e.path().filename().wstring());
                        string nl = n;
                        transform(nl.begin(), nl.end(), nl.begin(), [](unsigned char c) { return (char)tolower(c); });
                        if (nl.rfind("gui_damageskin", 0) == 0) {
                            if (fs::copy_file(e.path(), dstDir / e.path().filename(), fs::copy_options::overwrite_existing, ec)) {
                                ++copiedSheets;
                            }
                        }
                    }
                }
                uiStatus = "Imported Official Mabi pack (DamageSkinDesc.xml + " + to_string(copiedSheets) + " texture sheets).";
                importedId = "official:OfficialMabi:1";
            }
            else if (ext == ".png" || ext == ".dds") {
                wstring stem = picked.stem().wstring();
                fs::path dstDir = root / stem;
                fs::create_directories(dstDir, ec);
                fs::path dstFile = dstDir / (ext == ".dds" ? L"normal.dds" : L"normal.png");
                if (fs::copy_file(picked, dstFile, fs::copy_options::overwrite_existing, ec)) {
                    importedId = "custom:" + narrow(stem);
                    uiStatus = "Imported strip skin: " + narrow(stem);
                }
                else {
                    uiStatus = "Failed to import image into KananDamageSkins/.";
                    return;
                }
            }
            else if (ext == ".ttf" || ext == ".otf") {
                wstring stem = picked.stem().wstring();
                fs::path dstDir = root / stem;
                fs::create_directories(dstDir, ec);
                fs::path dstFile = dstDir / picked.filename();
                if (fs::copy_file(picked, dstFile, fs::copy_options::overwrite_existing, ec)) {
                    importedId = "custom:" + narrow(stem);
                    uiStatus = "Imported font skin: " + narrow(stem);
                }
                else {
                    uiStatus = "Failed to import font into KananDamageSkins/.";
                    return;
                }
            }
            else {
                uiStatus = "Unsupported file type. Pick a .zip, .png/.dds strip, .ttf/.otf font, or DamageSkinDesc.xml.";
                return;
            }

            scanCatalog();
            if (!importedId.empty()) {
                string stemAltOfficial = (ext == ".png" || ext == ".dds")
                    ? ("official:" + narrow(picked.stem().wstring()) + ":1") : "";
                for (const auto& m : catalog) {
                    if (m.id == importedId || (!stemAltOfficial.empty() && m.id == stemAltOfficial) ||
                        (ext == ".zip" && m.sourcePath == (root / picked.filename())))
                    {
                        selectedSkinId = m.id;
                        if (!stemAltOfficial.empty() && m.id == stemAltOfficial) {
                            uiStatus = "Imported Mabi multi-row sheet: " + narrow(picked.stem().wstring()) + " (all rows listed in dropdown).";
                        }
                        break;
                    }
                }
            }
            pendingAtlasRebuild = true;
        }

        void onUI() {
            uiOpened = true;
            if (!catalogScanned) {
                scanCatalog();
            }
            if (activeSkin.texture == nullptr) {
                pendingAtlasRebuild = true;
            }

            if (ImGui::Checkbox("Enable Damage Skins", &isEnabled)) {
                if (!isEnabled) {
                    clearLivePopups();
                }
                else if (activeSkin.texture == nullptr) {
                    pendingAtlasRebuild = true;
                }
            }

            ImGui::SameLine();
            if (hooksReady) {
                ImGui::TextColored(ImVec4(0.45f, 0.90f, 0.55f, 1.0f), "(Hooks Active)");
            }
            else {
                ImGui::TextColored(ImVec4(1.0f, 0.45f, 0.40f, 1.0f), "(Hooks Unavailable - check Kanan log)");
            }

            // Skin dropdown
            const SkinMetadata* currentMeta = findSkinMeta(selectedSkinId);
            const char* currentLabel = currentMeta != nullptr ? currentMeta->name.c_str() : "Classic Native (Enhanced)";

            ImGui::SetNextItemWidth(max(180.0f, ImGui::GetContentRegionAvail().x - 42.0f));
            if (ImGui::BeginCombo("Skin##DamageSkin", currentLabel)) {
                string lastGroup;
                for (const auto& m : catalog) {
                    if (!m.groupName.empty() && m.groupName != lastGroup) {
                        ImGui::Separator();
                        ImGui::TextDisabled("%s", m.groupName.c_str());
                        lastGroup = m.groupName;
                    }
                    bool selected = (m.id == selectedSkinId);
                    if (ImGui::Selectable((m.name + "##" + m.id).c_str(), selected)) {
                        if (selectedSkinId != m.id) {
                            selectedSkinId = m.id;
                            retriedNativeDds = false;
                            pendingAtlasRebuild = true;
                            uiStatus.clear();
                        }
                    }
                    if (selected) {
                        ImGui::SetItemDefaultFocus();
                    }
                }
                ImGui::EndCombo();
            }

            if (ImGui::Button("Import...")) {
                importSkinFromDialog();
            }
            if (ImGui::IsItemHovered()) {
                ImGui::SetTooltip("Import a .zip skin pack, a .png/.dds strip, a .ttf/.otf font, or Official Mabi's DamageSkinDesc.xml.");
            }

            ImGui::SameLine();
            if (ImGui::Button("Skin Studio")) {
                openSkinStudioInBrowser();
            }
            if (ImGui::IsItemHovered()) {
                ImGui::SetTooltip("Open MabiDamageSkinStudio_Standalone.html in your browser to sculpt PNGs, create font skins, and validate packs.");
            }

            ImGui::SameLine();
            if (ImGui::Button("Reload")) {
                pendingCatalogRescan = true;
                retriedNativeDds = false;
                uiStatus = "Reloaded skins folder.";
            }
            if (ImGui::IsItemHovered()) {
                ImGui::SetTooltip("Rescan KananDamageSkins/ (folders, .zip packs, DamageSkinDesc.xml) and rebuild the active skin.");
            }

            ImGui::SameLine();
            if (ImGui::Button("Folder")) {
                ensureSkinsFolderAndReadme();
                auto root = skinsRootPath();
                if (!root.empty()) {
                    ShellExecuteW(nullptr, L"open", root.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
                    uiStatus = "Opened KananDamageSkins/ (see README.txt for custom & official skin guide).";
                }
            }
            if (ImGui::IsItemHovered()) {
                ImGui::SetTooltip("Open KananDamageSkins/ in Explorer (creates README.txt with examples for all formats).");
            }

            // Live animated preview + interactive test buttons
            auto d3d9 = g_kanan != nullptr ? g_kanan->getD3D9Hook() : nullptr;
            IDirect3DDevice9* dev = d3d9 != nullptr ? d3d9->getDevice() : nullptr;
            drawPreviewBox(dev);

            if (ImGui::Button("Test Hit")) {
                spawnPreviewPopup(12480, 0, StyleSlot::Normal, 0.0, 0.50f);
                spawnWorldTestPopup(12480, 0, StyleSlot::Normal, 0.0);
            }
            ImGui::SameLine();
            if (ImGui::Button("Test Crit")) {
                spawnPreviewPopup(48750, kFlagCrit | kFlagFinish, StyleSlot::Crit, 0.0, 0.50f);
                spawnWorldTestPopup(48750, kFlagCrit | kFlagFinish, StyleSlot::Crit, 0.0);
            }
            ImGui::SameLine();
            if (ImGui::Button("Test 5x Combo")) {
                const int32_t vals[5] = { 8420, 11290, 29540, 13810, 52600 };
                const uint32_t flgs[5] = { 0, 0, kFlagCrit, 0, kFlagCrit | kFlagFinish };
                const StyleSlot sls[5] = { StyleSlot::Normal, StyleSlot::Normal, StyleSlot::Crit, StyleSlot::Normal, StyleSlot::Crit };
                for (int i = 0; i < 5; ++i) {
                    spawnPreviewPopup(vals[i], flgs[i], sls[i], i * 0.09, 0.50f);
                    spawnWorldTestPopup(vals[i], flgs[i], sls[i], i * 0.09);
                }
            }
            ImGui::SameLine();
            if (ImGui::Button("Pet & Shield")) {
                spawnPreviewPopup(7340, 0, StyleSlot::Pet, 0.0, 0.34f);
                spawnPreviewPopup(2450, 0, StyleSlot::ManaShield, 0.05, 0.66f);
                spawnPreviewPopup(610, 0, StyleSlot::Incoming, 0.23, 0.66f);
                spawnWorldTestPopup(7340, 0, StyleSlot::Pet, 0.0);
                spawnWorldTestPopup(2450, 0, StyleSlot::ManaShield, 0.08);
                spawnWorldTestPopup(610, 0, StyleSlot::Incoming, 0.26);
            }

            ImGui::Separator();

            // Attribution toggles (separate Self, Pet, Incoming, All Other Numbers)
            ImGui::TextUnformatted("Apply Damage Skin To (unchecked stays vanilla):");
            ImGui::Checkbox("Self", &skinSelf);
            if (ImGui::IsItemHovered()) {
                ImGui::SetTooltip("Damage dealt by your own character.");
            }
            ImGui::SameLine();
            ImGui::Checkbox("Pet", &skinPet);
            if (ImGui::IsItemHovered()) {
                ImGui::SetTooltip("Damage dealt by your summoned pets, golems, and RP characters.");
            }
            ImGui::SameLine();
            ImGui::Checkbox("Incoming", &skinIncoming);
            if (ImGui::IsItemHovered()) {
                ImGui::SetTooltip("Damage taken by you or your pet (including Mana Shield).");
            }
            ImGui::SameLine();
            ImGui::Checkbox("All Other Numbers", &skinOthers);
            if (ImGui::IsItemHovered()) {
                ImGui::SetTooltip("Damage dealt by party members, other players, NPCs, and enemy DoTs.");
            }

            ImGui::Separator();

            // Formatting & Layout controls
            static const char* formatItems[] = { "Raw (12345)", "Commas (12,345)", "Compact (12.3K / 1.2M)" };
            ImGui::Combo("Number Format", &numberFormat, formatItems, IM_ARRAYSIZE(formatItems));

            static const char* stackItems[] = { "Skin Default", "Vertical Cascade (No Overlap)", "Fan / Arc Fountain", "Classic Stagger" };
            ImGui::Combo("Stacking Style", &stackMode, stackItems, IM_ARRAYSIZE(stackItems));

            static const char* scaleModeItems[] = { "Auto (Match Game Overlay Scale)", "Manual" };
            ImGui::Combo("Scaling Mode", &scaleMode, scaleModeItems, IM_ARRAYSIZE(scaleModeItems));

            float scalePct = scale * 100.0f;
            if (ImGui::SliderFloat("Scale", &scalePct, 40.0f, 250.0f, "%.0f%%")) {
                scale = clamp(scalePct / 100.0f, 0.4f, 2.5f);
            }

            float opacityPct = opacity * 100.0f;
            if (ImGui::SliderFloat("Opacity", &opacityPct, 20.0f, 100.0f, "%.0f%%")) {
                opacity = clamp(opacityPct / 100.0f, 0.2f, 1.0f);
            }

            ImGui::SliderFloat("Vertical Offset", &verticalOffset, -80.0f, 80.0f, "%.0f px");
            ImGui::SliderFloat("Animation Speed", &animSpeed, 0.5f, 2.0f, "%.2fx");

            ImGui::Checkbox("Crit Burst FX", &showCritBurst);
            ImGui::SameLine();
            ImGui::Checkbox("Decorations (Front/Back)", &showDecorations);
            ImGui::SameLine();
            ImGui::Checkbox("Extra Labels", &showExtraLabels);
            if (ImGui::IsItemHovered()) {
                ImGui::SetTooltip("Show Finish, One Shot Finish, First Attack, Clean Hit, Last Blow, and skin Critical badges.");
            }

            ImGui::Checkbox("Show Both Numbers on Mana Shield Break", &showManaShieldDual);
            if (ImGui::IsItemHovered()) {
                ImGui::SetTooltip("Vanilla MabiPro drops the blue Mana Shield number when a hit breaks your shield and overflows into HP. This shows both.");
            }

            ImGui::Checkbox("Hide Behind Game UI Windows", &occludeByUI);
            ImGui::SameLine();
            ImGui::Checkbox("Taller First Digit", &useFirstDigitScale);
            if (ImGui::IsItemHovered()) {
                ImGui::SetTooltip("Enlarged leading digit (when supported by the selected skin).");
            }

            if (!uiStatus.empty()) {
                ImGui::TextDisabled("%s", uiStatus.c_str());
            }
        }
    };

    // ---- Native Hook Trampolines ----

    static void onEnterShowCombatDamage(void* combatant, void* targetChar) noexcept {
        if (tl_combatStack.depth < CombatContextStack::kMaxDepth) {
            auto& slot = tl_combatStack.items[tl_combatStack.depth];
            readCombatantSafe(combatant, targetChar, slot);
            ++tl_combatStack.depth;
        }
    }

    static void onLeaveShowCombatDamage() noexcept {
        if (tl_combatStack.depth > 0) {
            --tl_combatStack.depth;
            tl_combatStack.items[tl_combatStack.depth].valid = false;
        }
    }

    // 700.2 x64: pleione::ShowCombatDamage, Pleione.dll 0x18030EEB4 (FUN_18030eeb4, 777 bytes).
    // __fastcall void(void* combatant /*rcx*/, CCharacter* target /*rdx*/, int xOffset /*r8d*/).
    // The old 606.1 __usercall had an extra bool forceShowZero ([esp+8]) that 700.2 no longer takes,
    // and the function returns void. The old naked asm trampoline is a plain C++ detour now.
    static void __fastcall hookedShowCombatDamage(void* combatant, void* targetChar, int32_t xOffset) noexcept {
        onEnterShowCombatDamage(combatant, targetChar);

        if (g_origShowCombatDamage != nullptr) {
            g_origShowCombatDamage(combatant, targetChar, xOffset);
        }

        onLeaveShowCombatDamage();
    }

    // 700.2 x64: hooked CCharacterSticker::ShowDamage stub, Pleione.dll 0x1803B5D42. It receives the
    // CAppearance_Human* in rcx (the old 606.1 stub received the CCharacterSticker* itself); the
    // sticker is at [appearance+18h]. damage = edx, flags = r8d, xOffset = r9d, color = [rsp+28h],
    // delayMs = [rsp+30h].
    static void __fastcall hookedStickerShowDamage(void* appearance, int32_t damage, uint32_t flags,
        int32_t xOffset, uint32_t color, uint32_t delayMs)
    {
        if (appearance == nullptr) {
            return;
        }

        auto sticker = *(void**)(reinterpret_cast<char*>(appearance) + appearanceStickerOffset);

        if (sticker != nullptr && g_impl != nullptr && g_impl->handleNativeShowDamage(sticker, damage, flags, xOffset, color, delayMs)) {
            return; // Cleanly suppressed — no CDamageCaption::_caption_ node inserted or leaked
        }

        if (g_origStickerShowDamage != nullptr) {
            g_origStickerShowDamage(appearance, damage, flags, xOffset, color, delayMs);
        }
    }

    void DamageSkins::Impl::installHooks() {
        g_impl = this;

        if (!ground::init()) {
            log("[DamageSkins] ground::init() failed; world-space anchoring may fall back to 2D sticker coords.");
        }

        if (auto addr = scan("Pleione.dll", showCombatDamagePattern)) {
            auto hook = make_unique<FunctionHook>(*addr, (uintptr_t)&hookedShowCombatDamage);
            if (hook->isValid()) {
                g_origShowCombatDamage = (ShowCombatDamageFn)hook->getOriginal();
                showCombatDamageHook = move(hook);
                log("[DamageSkins] Hooked ShowCombatDamage @ %p", (void*)*addr);
            }
            else {
                log("[DamageSkins] Failed to install ShowCombatDamage hook @ %p", (void*)*addr);
            }
        }
        else {
            log("[DamageSkins] Pattern for ShowCombatDamage not found in Pleione.dll.");
        }

        if (auto addr = scan("Pleione.dll", stickerShowDamagePattern)) {
            auto hook = make_unique<FunctionHook>(*addr, (uintptr_t)&hookedStickerShowDamage);
            if (hook->isValid()) {
                g_origStickerShowDamage = (StickerShowDamageFn)hook->getOriginal();
                stickerShowDamageHook = move(hook);
                log("[DamageSkins] Hooked CCharacterSticker::ShowDamage @ %p", (void*)*addr);
            }
            else {
                log("[DamageSkins] Failed to install CCharacterSticker::ShowDamage hook @ %p", (void*)*addr);
            }
        }
        else {
            log("[DamageSkins] Pattern for CCharacterSticker::ShowDamage not found in Pleione.dll.");
        }

        hooksReady = (showCombatDamageHook != nullptr && stickerShowDamageHook != nullptr);
    }

    // ---- Public DamageSkins Mod forwarding ----

    DamageSkins::DamageSkins()
        : m_impl{ make_unique<Impl>() }
    {
    }

    DamageSkins::~DamageSkins() = default;

    void DamageSkins::onFrame() {
        m_impl->onFrame();
    }

    void DamageSkins::onFrameDrawn() {
        m_impl->onFrameDrawn();
    }

    void DamageSkins::onUI() {
        m_impl->onUI();
    }

    void DamageSkins::onConfigLoad(const Config& cfg) {
        m_impl->isEnabled = cfg.get<bool>("DamageSkins.Enabled").value_or(false);
        m_impl->selectedSkinId = cfg.get("DamageSkins.Skin").value_or("classic_native");
        m_impl->skinSelf = cfg.get<bool>("DamageSkins.Self").value_or(true);
        m_impl->skinPet = cfg.get<bool>("DamageSkins.Pet").value_or(true);
        m_impl->skinIncoming = cfg.get<bool>("DamageSkins.Incoming").value_or(true);
        m_impl->skinOthers = cfg.get<bool>("DamageSkins.Others").value_or(true);
        m_impl->scaleMode = clamp(cfg.get<int>("DamageSkins.ScaleMode").value_or(0), 0, 1);
        m_impl->scale = clamp(cfg.get<float>("DamageSkins.Scale").value_or(1.0f), 0.4f, 2.5f);
        m_impl->opacity = clamp(cfg.get<float>("DamageSkins.Opacity").value_or(1.0f), 0.2f, 1.0f);
        m_impl->verticalOffset = clamp(cfg.get<float>("DamageSkins.VerticalOffset").value_or(0.0f), -80.0f, 80.0f);
        m_impl->numberFormat = clamp(cfg.get<int>("DamageSkins.NumberFormat").value_or(1), 0, 2);
        m_impl->stackMode = clamp(cfg.get<int>("DamageSkins.StackMode").value_or(0), 0, 3);
        m_impl->showExtraLabels = cfg.get<bool>("DamageSkins.ShowExtraLabels").value_or(true);
        m_impl->showCritBurst = cfg.get<bool>("DamageSkins.ShowCritBurst").value_or(true);
        m_impl->showDecorations = cfg.get<bool>("DamageSkins.ShowDecorations").value_or(true);
        m_impl->showManaShieldDual = cfg.get<bool>("DamageSkins.ShowManaShieldDual").value_or(true);
        m_impl->occludeByUI = cfg.get<bool>("DamageSkins.OccludeByUI").value_or(true);
        m_impl->useFirstDigitScale = cfg.get<bool>("DamageSkins.UseFirstDigitScale").value_or(true);
        m_impl->animSpeed = clamp(cfg.get<float>("DamageSkins.AnimSpeed").value_or(1.0f), 0.5f, 2.0f);
        m_impl->pendingCatalogRescan = true;
    }

    void DamageSkins::onConfigSave(Config& cfg) {
        cfg.set<bool>("DamageSkins.Enabled", m_impl->isEnabled);
        cfg.set("DamageSkins.Skin", m_impl->selectedSkinId);
        cfg.set<bool>("DamageSkins.Self", m_impl->skinSelf);
        cfg.set<bool>("DamageSkins.Pet", m_impl->skinPet);
        cfg.set<bool>("DamageSkins.Incoming", m_impl->skinIncoming);
        cfg.set<bool>("DamageSkins.Others", m_impl->skinOthers);
        cfg.set<int>("DamageSkins.ScaleMode", m_impl->scaleMode);
        cfg.set<float>("DamageSkins.Scale", m_impl->scale);
        cfg.set<float>("DamageSkins.Opacity", m_impl->opacity);
        cfg.set<float>("DamageSkins.VerticalOffset", m_impl->verticalOffset);
        cfg.set<int>("DamageSkins.NumberFormat", m_impl->numberFormat);
        cfg.set<int>("DamageSkins.StackMode", m_impl->stackMode);
        cfg.set<bool>("DamageSkins.ShowExtraLabels", m_impl->showExtraLabels);
        cfg.set<bool>("DamageSkins.ShowCritBurst", m_impl->showCritBurst);
        cfg.set<bool>("DamageSkins.ShowDecorations", m_impl->showDecorations);
        cfg.set<bool>("DamageSkins.ShowManaShieldDual", m_impl->showManaShieldDual);
        cfg.set<bool>("DamageSkins.OccludeByUI", m_impl->occludeByUI);
        cfg.set<bool>("DamageSkins.UseFirstDigitScale", m_impl->useFirstDigitScale);
        cfg.set<float>("DamageSkins.AnimSpeed", m_impl->animSpeed);
    }
}

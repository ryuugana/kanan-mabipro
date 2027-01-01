#include <algorithm>
#include <cmath>
#include <cstring>
#include <memory>

#include <imgui.h>

#include <Scan.hpp>

#include <FunctionHook.hpp>

#include "Kanan.hpp"
#include "Log.hpp"
#include "GroundDrawing.hpp"

using namespace std;

namespace kanan {
namespace ground {
    // 700.2 x64 layout (see recon/G4.md).
    // Where the character keeps its appearance (pleione::CAppearance: FUN_1801C3544 stores the new
    // CAppearance_Human/CAppearance_Beast at char+0x2C8; old x86: +0x198), whose +0x10 is its model
    // (pleione::CFramework: CAppearance::_CreateFramework FUN_1803B24EA / FUN_1803B40DA store it
    // there and FUN_18035B97E / FUN_1803B59E8 read it as a CFramework*; old x86: +8).
    constexpr uintptr_t characterAppearance = 0x2C8;
    constexpr uintptr_t appearanceFramework = 0x10;
    // The appearance points back at the character it belongs to at +8 (CAppearance ctor
    // FUN_1803B0CE0 writes appearance[1] = character; CAppearance::_CreateFramework reads
    // *(appearance+8)+0xA8). A pointer that doesn't own this appearance isn't a live character (it
    // was freed and its memory reused): don't read a model out of it.
    constexpr uintptr_t appearanceOwner = 8;
    // core::IParameter* of a character: field CCharacter +0xA8 in 700.2 (the same value as the old
    // vtable slot 14 / byte 0x38 in x86).
    constexpr uintptr_t characterParameter = 0xA8;
    // core::stdapi_FindCharacter (Standard.dll, named export in 700.2: the old ordinal 12859 is
    // gone), and your character's id at CInterfaceMgr +0x120 (old x86: +0xC0).
    constexpr uintptr_t interfaceMgrMyId = 0x120;
    // The terrain the world hands the scene: CWorld +0x18 (old +0xC), then CGameTerrain's ITerrain
    // interface subobject at +0x1D0 (old +0xF0; x64 RTTI complete object locator offset).
    // Its virtual at +4 is the ground height at x, z, as characters are put on the ground with.
    constexpr uintptr_t worldTerrain = 0x18;
    constexpr uintptr_t terrainInterface = 0x1D0;
    // The game's character manager is TSingleton<pleione::CFactory> (Pleione .data block at RVA
    // 0xD401B8, the 8-byte pointer variable; exported TSingleton blocks for CWorld/CInterfaceMgr
    // are gone in 700.2). It keeps every character in a hash map at +0x48 whose elements are
    // chained in an intrusive list starting at +0x50; each element is {next at +0, id at +8,
    // character at +0x10}.
    constexpr uintptr_t characterFactoryBlock = 0xD401B8;
    constexpr uintptr_t worldBlock = 0xD40180;
    constexpr uintptr_t interfaceMgrBlock = 0xD40178;
    constexpr uintptr_t managerFirstCharacter = 0x50;
    constexpr uintptr_t nodeId = 8;
    constexpr uintptr_t nodeCharacter = 0x10;

    // pleione::CWorld::GetScene (Pleione, size 29 at 0x180017A9A; __fastcall on the world).
    // 700.2: checks CWorld +0x11 == 1, loads the renderer block, tail-jumps through vtable slot
    // +0xA0 (the slot displacement is wildcarded: whatever slot it moves to still calls the scene).
    constexpr auto getScenePattern = "80 79 11 01 75 ? 48 8B 05 ? ? ? ? 48 8B 08 48 8B 01 48 FF A0 ? ? ? ? 31 C0 C3";

    // How far above the ground discs are drawn.
    constexpr float lift = 4.0f;
    // Walking out from the middle to the rim: the ground is looked at about every spokeLength
    // (between minSpokeSteps and maxSpokeSteps times per line), the steepest slope taken as ground
    // (rise per distance), and the small rise always allowed (a curb, a step). The inside is filled
    // following every one of those points, so the ground between them can't rise through it.
    constexpr float spokeLength = 60.0f;
    constexpr int minSpokeSteps = 3;
    constexpr int maxSpokeSteps = 24;
    constexpr float maxSlope = 1.0f;
    constexpr float maxStep = 20.0f;
    // How many pieces each bar of a cross is made of (each follows the ground).
    constexpr int crossPieces = 4;
    // How long the character under the mouse counts as hovered after the cursor check last saw it.
    constexpr DWORD hoverLifetime = 300;
    // A target that's a spot on the ground (pleione's click handler, ground picks): this in its top 16
    // bits, then the region, then x / 20 and z / 20.
    constexpr uint32_t spotKind = 0x3000;
    constexpr float spotStep = 20.0f;
    // How long each piece of a strip on the ground is.
    constexpr float stripPiece = 25.0f;
    // The grid the ground's height is remembered on (its spacing), and the size of the fixed table
    // it's remembered in (heightSlots by heightSlots, so 4096 by 4096 at once).
    constexpr float heightCell = 32.0f;
    constexpr int32_t heightSlots = 128;
    // Triangles are cut off at the camera's near plane and at this many screen sizes around the
    // screen, instead of being left out when a corner is behind the camera.
    constexpr float guardBand = 2.0f;
    // The stencil bit used so every pixel of a disc is coloured once, even where its triangles
    // overlap (on steep ground they can fold over each other). It's cleared again after each disc.
    constexpr DWORD stencilBit = 0x80;
    // How much nearer the camera discs count as, for what covers them: bumps of the ground smaller
    // than this can't cut into them; characters and objects in front of them still cover them.
    constexpr float depthPull = 50.0f;
    // The same for small shapes under a character (Depth::Close): they cover so little ground that it
    // barely bumps under them, and the character's legs and clothing (well within 50 of the ground
    // under them, from above) cover them.
    constexpr float closeDepthPull = 8.0f;

    // A point as it's drawn: on the screen, with its depth.
    struct Vertex {
        float x, y, z, rhw;
        DWORD color;
    };

    // 700.2 x64: every game function is __fastcall (arguments in RCX, RDX, R8, R9, XMM1..; floats
    // in XMMn). The old __thiscall/__cdecl markers are gone from the ABI.
    using FindCharacterFn = void*(__fastcall*)(uint64_t id);
    using MeleeRangeFn = float(__fastcall*)(void* me, void* target);
    using IsStatusDeadFn = bool(__fastcall*)(void* parameter);
    using TargetFn = uint64_t(__fastcall*)(void* character);
    using HittableFn = bool(__fastcall*)(void* me, uint64_t id);
    using GetSceneFn = void*(__fastcall*)(void* world);
    using SceneCameraFn = void*(__fastcall*)(void* scene);
    using ViewProjectionFn = const float*(__fastcall*)(void* camera);
    // pleione::CFramework::GetPosition (Renderer2 0x18013F96C, 30 bytes, export
    // ?GetPosition@CFramework@pleione@@UEBA?BV?$_vector@U?$__vector4@M@esl@@@esl@@XZ). MSVC x64 keeps
    // `this` in RCX and passes the hidden return buffer for the 16-byte _vector<__vector4<float>> in
    // RDX (after `this`, not before it): the body is
    //   mov rsi,rdx; mov rcx,[rcx+0x48]; mov rax,[rcx]; call [rax+0xd8]; mov rax,rsi; ret
    // and every sibling GetPosition that returns the same vector (0x1800AAABA, 0x1800ABA4E,
    // 0x180048BA4...) reads `this` from RCX and writes the result through RDX.
    using FrameworkPositionFn = void(__fastcall*)(void* framework, float* out);
    using TerrainHeightFn = float(__fastcall*)(void* terrain, uint64_t* cache1, uint64_t* cache2, float* cache3,
        float* cache4, float x, float z, uint32_t flag);
    using RenderDecalsFn = void(__fastcall*)(void* self);

    static bool g_isInitialized{ false };
    static bool g_isReady{ false };
    static bool g_waitLogged{ false };
    static uintptr_t g_pleioneBase{ 0 };
    static FindCharacterFn g_findCharacter{ nullptr };
    // Addresses of Pleione's TSingleton pointer variables (8-byte slots filled at runtime).
    static uintptr_t g_interfaceMgr{ 0 };
    static uintptr_t g_world{ 0 };
    static MeleeRangeFn g_meleeRange{ nullptr };
    static IsStatusDeadFn g_isStatusDead{ nullptr };
    static TargetFn g_aimingTarget{ nullptr };
    static TargetFn g_engagingTarget{ nullptr };
    static HittableFn g_isHittableEnemy{ nullptr };
    static GetSceneFn g_getScene{ nullptr };
    static SceneCameraFn g_sceneCamera{ nullptr };
    static ViewProjectionFn g_viewProjection{ nullptr };
    static FrameworkPositionFn g_frameworkPosition{ nullptr };

    // Address of TSingleton<CFactory>'s pointer variable (the character manager).
    static uintptr_t* g_characterMgr{ nullptr };
    static DWORD g_characterMgrTick{ 0 };

    // The ground's height at grid corners. A fixed table (256 KB, never allocated or freed): each
    // corner has one slot, by its position wrapped around the table, and a slot is only used when it
    // holds that corner from the current map (generation); otherwise it's read again and replaced.
    struct CachedHeight {
        int32_t x;
        int32_t z;
        uint32_t generation;
        float height;
    };

    static CachedHeight g_heightCache[heightSlots * heightSlots]{};
    static uint32_t g_heightGeneration{ 1 };
    static void* g_heightTerrain{ nullptr };

    // The triangles of the disc being drawn (reused; given back when nothing draws).
    static std::vector<Vertex> g_triangles{};
    // 701.1: this frame's screen-space triangles, painted with ImGui (see drawToImGui).
    static std::vector<Vertex> g_imguiTriangles{};

    // The drawers, the hook on the game's ground drawing, and the frame counts.
    static std::vector<Drawer*> g_drawers{};
    static std::unique_ptr<FunctionHook> g_drawHook{};
    static uint32_t g_frame{ 0 };
    static uint32_t g_drawnFrame{ 0xFFFFFFFF };

    bool init() {
        if (g_isInitialized) {
            return g_isReady;
        }

        // The game loads these three around the time Kanan starts. Until all are there nothing is
        // looked up and the next call tries again (Weapon Range and Hurtboxes ask from their
        // constructors, before anything has had a chance to retry); a miss after they are loaded is
        // final.
        auto standard = GetModuleHandleA("Standard.dll");
        auto renderer = GetModuleHandleA("Renderer2.dll");
        auto pleione = GetModuleHandleA("Pleione.dll");

        if (standard == nullptr || renderer == nullptr || pleione == nullptr) {
            if (!g_waitLogged) {
                g_waitLogged = true;
                log("[Ground] Waiting for the game's libraries (Standard.dll %d, Renderer2.dll %d, Pleione.dll %d)",
                    standard != nullptr, renderer != nullptr, pleione != nullptr);
            }

            return false;
        }

        g_isInitialized = true;

        // 700.2 x64 export mangling: pointer params gain `E` (PBV -> PEBV), __thiscall const
        // QBE -> QEBA, non-const QAE -> QEAA, virtual UBE -> UEBA. All names below verified in the
        // 700.2 export tables.
        g_meleeRange = (MeleeRangeFn)GetProcAddress(standard, "?stdapi_GetMeleeAttackRange@core@@YAMPEBVICharacter@1@0@Z");
        g_isStatusDead = (IsStatusDeadFn)GetProcAddress(standard, "?IsStatusDead@IParameter@core@@QEBA_NXZ");
        g_aimingTarget = (TargetFn)GetProcAddress(standard, "?GetAimingTarget@ICharacter@core@@QEAA_KXZ");
        g_engagingTarget = (TargetFn)GetProcAddress(standard, "?GetEngagingTarget@ICharacter@core@@QEAA_KXZ");
        g_isHittableEnemy = (HittableFn)GetProcAddress(standard, "?IsHittableEnemy@ICharacter@core@@QEAA_N_K@Z");

        // core::stdapi_FindCharacter is a named export in 700.2 (old ordinal 12859 is out of range;
        // it takes the uint64 id in RCX).
        g_findCharacter = (FindCharacterFn)GetProcAddress(standard, "?stdapi_FindCharacter@core@@YAPEAVICharacter@1@_K@Z");

        g_sceneCamera = (SceneCameraFn)GetProcAddress(renderer, "?Camera@CScene@pleione@@QEAAAEAVcamera@2@XZ");
        g_viewProjection = (ViewProjectionFn)GetProcAddress(renderer,
            "?GetD3DViewProjectionMatrix@camera@pleione@@QEBAAEBV?$_matrix4@MV?$matrix4_operator@M@esl@@@esl@@XZ");
        g_frameworkPosition = (FrameworkPositionFn)GetProcAddress(renderer,
            "?GetPosition@CFramework@pleione@@UEBA?BV?$_vector@U?$__vector4@M@esl@@@esl@@XZ");

        // TSingleton<CInterfaceMgr> / TSingleton<CWorld> s_pInstanceBlock are no longer exported
        // from Pleione (only CPleione and CAccount remain); they live at fixed RVAs in Pleione's
        // .data as 8-byte pointer variables.
        g_pleioneBase = (uintptr_t)pleione;
        g_interfaceMgr = g_pleioneBase + interfaceMgrBlock;
        g_world = g_pleioneBase + worldBlock;

        g_getScene = (GetSceneFn)scan("Pleione.dll", getScenePattern).value_or(0);

        g_isReady = g_findCharacter != nullptr && g_interfaceMgr != 0 && g_world != 0 &&
            g_meleeRange != nullptr && g_isStatusDead != nullptr && g_getScene != nullptr &&
            g_sceneCamera != nullptr && g_viewProjection != nullptr && g_frameworkPosition != nullptr;

        if (!g_isReady) {
            log("[Ground] Missing: character %d, blocks %d, size %d, dead %d, scene %d, camera %d %d, position %d",
                g_findCharacter != nullptr, g_interfaceMgr != 0 && g_world != 0,
                g_meleeRange != nullptr, g_isStatusDead != nullptr, g_getScene != nullptr,
                g_sceneCamera != nullptr, g_viewProjection != nullptr, g_frameworkPosition != nullptr);
        }

        // Optional: what's missing here only turns those lookups off.
        if (g_aimingTarget == nullptr || g_engagingTarget == nullptr || g_isHittableEnemy == nullptr) {
            log("[Ground] Optional exports missing: aim %d, engage %d, hittable %d",
                g_aimingTarget != nullptr, g_engagingTarget != nullptr, g_isHittableEnemy != nullptr);
        }

        return g_isReady;
    }

    uint64_t localId() {
        __try {
            auto mgr = *(uintptr_t*)g_interfaceMgr;

            return mgr != 0 ? *(uint64_t*)(mgr + interfaceMgrMyId) : 0;
        }
        __except (EXCEPTION_EXECUTE_HANDLER) {
            return 0;
        }
    }

    // A pet's id: its top 32 bits are 0x0010 then 0x0100 or 0x0200 (ICharacter::IsStaticPet).
    constexpr uint32_t petIdKind = 0x00100100;
    constexpr uint32_t otherPetIdKind = 0x00100200;

    bool isPet(uint64_t id) {
        auto kind = (uint32_t)(id >> 32);

        return kind == petIdKind || kind == otherPetIdKind;
    }

    void* localCharacter() {
        auto id = localId();

        if (id == 0) {
            return nullptr;
        }

        __try {
            return g_findCharacter(id);
        }
        __except (EXCEPTION_EXECUTE_HANDLER) {
            return nullptr;
        }
    }

    bool feetPosition(void* character, float& x, float& y, float& z) {
        if (character == nullptr || g_frameworkPosition == nullptr) {
            return false;
        }

        float out[4]{};

        __try {
            auto appearance = *(uintptr_t*)((uintptr_t)character + characterAppearance);

            // A character that's gone (or not a character at all) has no appearance here, or one
            // that belongs to someone else.
            if (appearance == 0 || *(uintptr_t*)(appearance + appearanceOwner) != (uintptr_t)character) {
                return false;
            }

            // Null until the model is built (CAppearance::_CreateFramework is lazy): no ring yet.
            auto framework = *(void**)(appearance + appearanceFramework);

            if (framework == nullptr) {
                return false;
            }

            // `this` (CFramework) in RCX, out in RDX (see FrameworkPositionFn).
            g_frameworkPosition(framework, out);
        }
        __except (EXCEPTION_EXECUTE_HANDLER) {
            return false;
        }

        x = out[0];
        y = out[1];
        z = out[2];

        return isfinite(x) && isfinite(y) && isfinite(z);
    }

    float attackSize(void* character) {
        __try {
            // Against itself: (size + size) / 2, or the larger of size and size; either way its size.
            auto size = g_meleeRange(character, character);

            return isfinite(size) && size > 0.0f ? size : 0.0f;
        }
        __except (EXCEPTION_EXECUTE_HANDLER) {
            return 0.0f;
        }
    }

    float meleeReach(float mySize, float theirSize) {
        // core::stdapi_GetMeleeAttackRange.
        if (mySize < 300.0f && theirSize < 300.0f) {
            return (mySize + theirSize) * 0.5f;
        }

        return mySize > theirSize ? mySize : theirSize;
    }

    bool isDead(void* character) {
        __try {
            auto parameter = *(void**)((uintptr_t)character + characterParameter);

            return parameter != nullptr && g_isStatusDead(parameter);
        }
        __except (EXCEPTION_EXECUTE_HANDLER) {
            return false;
        }
    }

    // pleione::CCharacter (700.2 x64) +0x268 -> CDemiGodComponent, +0x18: the id of the character
    // a Demigod afterimage copies (0 on real characters). Old x86: +0x168 / +0x10. See EntityHP.
    constexpr uintptr_t characterDemiGod = 0x268;
    constexpr uintptr_t demiGodCopies = 0x18;

    bool isClientOnly(uint64_t id, void* character) {
        // Characters from the server have ids with a high half (0x0010...); the client's own don't
        // (temporary ids from 0x10000001, or 0).
        if ((id >> 32) == 0) {
            return true;
        }

        __try {
            auto demiGod = *(uintptr_t*)((uintptr_t)character + characterDemiGod);

            return demiGod != 0 && *(uint64_t*)(demiGod + demiGodCopies) != 0;
        }
        __except (EXCEPTION_EXECUTE_HANDLER) {
            return true;
        }
    }

    bool canAttack(void* me, uint64_t id) {
        // (Unknown: yes, so nothing is hidden for want of the check.)
        if (g_isHittableEnemy == nullptr || me == nullptr) {
            return true;
        }

        __try {
            return g_isHittableEnemy(me, id);
        }
        __except (EXCEPTION_EXECUTE_HANDLER) {
            return true;
        }
    }

    void* findCharacter(uint64_t id) {
        if (!g_isReady || id == 0) {
            return nullptr;
        }

        __try {
            return g_findCharacter(id);
        }
        __except (EXCEPTION_EXECUTE_HANDLER) {
            return nullptr;
        }
    }

    // The character under the mouse, and when the cursor check last said so.
    static uint64_t g_hovered{ 0 };
    static DWORD g_hoveredTick{ 0 };

    void setHoveredCharacter(uint64_t id) {
        g_hovered = id;
        g_hoveredTick = GetTickCount();
    }

    uint64_t hoveredCharacter() {
        return g_hovered != 0 && GetTickCount() - g_hoveredTick <= hoverLifetime ? g_hovered : 0;
    }

    // The last time the loaded skill was used, and on what.
    static uint64_t g_usedTarget{ 0 };
    static DWORD g_usedTick{ 0 };

    void setSkillUse(uint64_t target) {
        g_usedTarget = target;
        g_usedTick = GetTickCount();

        if (g_usedTick == 0) {
            g_usedTick = 1;
        }
    }

    uint32_t lastSkillUse(uint64_t& target) {
        target = g_usedTarget;

        return g_usedTick;
    }

    bool spotOf(uint64_t target, float& x, float& z) {
        if ((uint32_t)(target >> 48) != spotKind) {
            return false;
        }

        x = (float)((uint32_t)(target >> 16) & 0xFFFF) * spotStep;
        z = (float)((uint32_t)target & 0xFFFF) * spotStep;

        return true;
    }

    uint64_t targetOf(void* character) {
        if (g_aimingTarget == nullptr || g_engagingTarget == nullptr || character == nullptr) {
            return 0;
        }

        __try {
            auto target = g_aimingTarget(character);

            return target != 0 ? target : g_engagingTarget(character);
        }
        __except (EXCEPTION_EXECUTE_HANDLER) {
            return 0;
        }
    }

    static int readCharacters(uintptr_t* manager, CharacterEntry* out, int max) {
        __try {
            auto mgr = *manager;

            if (mgr == 0) {
                return 0;
            }

            // Intrusive list of the character map: head is map+8 (CFactory+0x50); stops at null or
            // back at the head node.
            auto head = mgr + managerFirstCharacter;
            auto node = *(uintptr_t*)head;
            auto count = 0;

            // (A limit, in case the list is ever read mid-change.)
            for (int guard = 0; node != 0 && node != head && count < max && guard < 20000; ++guard) {
                auto character = *(void**)(node + nodeCharacter);

                if (character != nullptr) {
                    out[count].id = *(uint64_t*)(node + nodeId);
                    out[count].character = character;
                    ++count;
                }

                node = *(uintptr_t*)node;
            }

            return count;
        }
        __except (EXCEPTION_EXECUTE_HANDLER) {
            return 0;
        }
    }

    int listCharacters(CharacterEntry* out, int max) {
        if (!g_isReady) {
            return 0;
        }

        if (g_characterMgr == nullptr) {
            auto now = GetTickCount();

            // Looked for at most once a second until it's there.
            if (g_characterMgrTick != 0 && now - g_characterMgrTick < 1000) {
                return 0;
            }

            g_characterMgrTick = now;

            // TSingleton<CFactory> block: the game fills the pointer variable when the singleton is
            // first created (the map holds characters once the world is loaded).
            auto block = (uintptr_t*)(g_pleioneBase + characterFactoryBlock);
            g_characterMgr = *(uintptr_t*)block != 0 ? block : nullptr;

            log("[Ground] %s the character manager%s", g_characterMgr != nullptr ? "Found" : "Couldn't find",
                g_characterMgr != nullptr ? "" : " yet");

            if (g_characterMgr == nullptr) {
                return 0;
            }
        }

        return readCharacters(g_characterMgr, out, max);
    }

    // The terrain interface is only trusted when its vtable's RTTI says it is CGameTerrain's ITerrain
    // subobject at terrainInterface: the complete object locator before the vtable holds the
    // interface's offset in the complete object at +4 and the type descriptor (its name at +8) at
    // +0xC. If an update moves the interface again, this catches it and the log says so, instead of
    // calling the height virtual on whatever sits there now.
    static constexpr char terrainTypeName[] = ".?AVCGameTerrain@pleione@@";

    static bool terrainLooksValid(void* terrain) {
        __try {
            auto vtable = *(uintptr_t**)terrain;
            auto locator = vtable != nullptr ? vtable[-1] : 0;

            if (locator == 0 || *(uint32_t*)(locator + 4) != terrainInterface) {
                return false;
            }

            // x64 RTTI: the type descriptor is an RVA from the image base; its name is at td+0x10
            // (2 pointers before the name; x86 had it at td+8).
            auto type = g_pleioneBase + *(uint32_t*)(locator + 12);
            auto name = (const char*)(type + 0x10);

            return strncmp(name, terrainTypeName, sizeof(terrainTypeName) - 1) == 0;
        }
        __except (EXCEPTION_EXECUTE_HANDLER) {
            return false;
        }
    }

    static void* terrainOf() {
        __try {
            auto world = *(uintptr_t*)g_world;
            auto terrain = world != 0 ? *(uintptr_t*)(world + worldTerrain) : 0;
            auto iface = terrain != 0 ? (void*)(terrain + terrainInterface) : nullptr;

            if (iface != nullptr) {
                // Not set up yet (a map still loading): quietly nothing this time.
                if (*(uintptr_t**)iface == nullptr) {
                    return nullptr;
                }

                if (!terrainLooksValid(iface)) {
                    static uintptr_t s_badTerrain{ 0 };

                    if (s_badTerrain != terrain) {
                        s_badTerrain = terrain;
                        log("[Ground] The terrain at +0x%X isn't pleione::CGameTerrain's ITerrain (its vtable's "
                            "RTTI says otherwise); shapes stay flat until the terrain changes",
                            (uint32_t)terrainInterface);
                    }

                    return nullptr;
                }
            }

            return iface;
        }
        __except (EXCEPTION_EXECUTE_HANDLER) {
            return nullptr;
        }
    }

    // Every failed lookup throws and is caught, and that is slow: if the game's height call starts
    // failing (an update moved the interface again), thousands of exceptions a second would drop
    // the frame rate (and the cache never fills, so every lookup asks again). After a run of
    // failures the heights are given up on: shapes stay flat at the feet until the terrain changes.
    constexpr int maxHeightFailures = 32;
    static int g_heightFailures{ 0 };
    static bool g_heightGivenUp{ false };

    // The ground's height at x, z, from the terrain (as characters are put on the ground).
    static bool groundHeight(void* terrain, float x, float z, float& height) {
        if (g_heightGivenUp) {
            return false;
        }

        uint64_t cache1{};
        uint64_t cache2{};
        float cache3{};
        float cache4{};
        auto ok = false;

        __try {
            auto vtable = *(uintptr_t**)terrain;
            auto get = (TerrainHeightFn)vtable[1];

            height = get(terrain, &cache1, &cache2, &cache3, &cache4, x, z, 0);
            ok = isfinite(height) != 0;
        }
        __except (EXCEPTION_EXECUTE_HANDLER) {
            ok = false;
        }

        if (ok) {
            g_heightFailures = 0;
        }
        else if (++g_heightFailures >= maxHeightFailures && !g_heightGivenUp) {
            g_heightGivenUp = true;
            log("[Ground] The ground's height can't be read (%d tries failed); shapes stay flat until the "
                "terrain changes", g_heightFailures);
        }

        return ok;
    }

    void forgetHeights() {
        // Every slot is stale at once; nothing is freed or cleared. Generation 0 is never used (the
        // table starts as all zeroes).
        if (++g_heightGeneration == 0) {
            g_heightGeneration = 1;
        }

        // A new terrain is worth asking again.
        g_heightFailures = 0;
        g_heightGivenUp = false;
    }

    // The terrain heights are read from (the remembered ones are forgotten when it changes).
    static void* currentTerrain() {
        auto terrain = terrainOf();

        if (terrain != g_heightTerrain) {
            forgetHeights();
            g_heightTerrain = terrain;
        }

        return terrain;
    }

    // The ground's height at x, z; far off fallback (the middle's height), or with no ground, fallback.
    static float exactHeight(void* terrain, float x, float z, float fallback) {
        float height{};

        if (terrain == nullptr || !groundHeight(terrain, x, z, height) || fabsf(height - fallback) > 3000.0f) {
            return fallback;
        }

        return height;
    }

    // The ground is looked up at the corners of a fixed grid on the map, remembered, and blended
    // between them: when something moves, only the corners newly under it are looked up.
    static float cornerHeight(void* terrain, int32_t cx, int32_t cz, float fallback) {
        auto& slot = g_heightCache[(uint32_t)(cz & (heightSlots - 1)) * heightSlots + (uint32_t)(cx & (heightSlots - 1))];
        float height{};

        if (slot.generation == g_heightGeneration && slot.x == cx && slot.z == cz) {
            height = slot.height;
        }
        else if (terrain != nullptr && groundHeight(terrain, cx * heightCell, cz * heightCell, height)) {
            slot = CachedHeight{ cx, cz, g_heightGeneration, height };
        }
        else {
            return fallback;
        }

        return fabsf(height - fallback) > 3000.0f ? fallback : height;
    }

    static float gridHeight(void* terrain, float x, float z, float fallback) {
        auto gx = x / heightCell;
        auto gz = z / heightCell;
        auto cx = (int32_t)floorf(gx);
        auto cz = (int32_t)floorf(gz);
        auto fx = gx - cx;
        auto fz = gz - cz;
        auto h00 = cornerHeight(terrain, cx, cz, fallback);
        auto h10 = cornerHeight(terrain, cx + 1, cz, fallback);
        auto h01 = cornerHeight(terrain, cx, cz + 1, fallback);
        auto h11 = cornerHeight(terrain, cx + 1, cz + 1, fallback);
        auto near0 = h00 + (h10 - h00) * fx;
        auto near1 = h01 + (h11 - h01) * fx;

        return near0 + (near1 - near0) * fz;
    }

    // The height in the middle of a shape: the ground there, or the feet if the ground can't be had
    // (or is far off them: standing on something).
    static float middleHeight(void* terrain, float x, float y, float z) {
        auto start = exactHeight(terrain, x, z, y);

        return fabsf(start - y) > maxStep ? y : start;
    }

    float heightAt(float x, float z, float nearHeight) {
        return exactHeight(currentTerrain(), x, z, nearHeight);
    }

    void buildDisc(Disc& disc, float x, float y, float z, float radius, float width, int steps) {
        auto terrain = currentTerrain();
        auto gridHeightAt = [&](float px, float pz) { return gridHeight(terrain, px, pz, y); };

        disc.rim.clear();
        disc.fill.clear();
        disc.steps = steps;
        disc.x = x;
        disc.z = z;
        disc.radius = radius;
        disc.width = width;

        auto start = middleHeight(terrain, x, y, z);

        // Each line from the middle out to the rim is walked in steps. The height lookup also gives
        // the tops of walls and other objects you could stand on, so a rise steeper than a slope you
        // could walk up is ignored and the ground is taken to carry on at the last height: the disc
        // goes into the wall (which hides it) instead of climbing it.
        auto spokeSteps = (int)ceilf(radius / spokeLength);

        spokeSteps = std::clamp(spokeSteps, minSpokeSteps, maxSpokeSteps);

        float heights[maxSpokeSteps + 1]{};
        auto stepLength = radius / spokeSteps;

        // The fill's rings: at every point looked at, out to the rim's inner edge (with no thin
        // sliver just inside it).
        float fillRadii[maxSpokeSteps + 2]{};
        auto inner = radius - width;

        disc.fillRings = 0;

        for (int k = 0; k <= spokeSteps && stepLength * k < inner - stepLength * 0.25f; ++k) {
            fillRadii[disc.fillRings++] = stepLength * k;
        }

        fillRadii[disc.fillRings++] = inner;

        auto heightOnSpoke = [&](float r) {
            auto at = r / stepLength;
            auto k = (int)at;

            if (k >= spokeSteps) {
                return heights[spokeSteps];
            }

            return heights[k] + (heights[k + 1] - heights[k]) * (at - k);
        };

        disc.rim.reserve((size_t)steps * 6);
        disc.fill.reserve((size_t)steps * disc.fillRings * 3);

        for (int i = 0; i < steps; ++i) {
            auto angle = (float)i / steps * 6.2831853f;
            auto cx = cosf(angle);
            auto sz = sinf(angle);

            heights[0] = start;

            for (int k = 1; k <= spokeSteps; ++k) {
                auto r = stepLength * k;
                auto height = gridHeightAt(x + cx * r, z + sz * r);

                heights[k] = fabsf(height - heights[k - 1]) <= stepLength * maxSlope + maxStep ? height : heights[k - 1];
            }

            for (auto r : { radius, radius - width }) {
                disc.rim.insert(disc.rim.end(), { x + cx * r, heightOnSpoke(r) + lift, z + sz * r });
            }

            for (int ring = 0; ring < disc.fillRings; ++ring) {
                auto r = fillRadii[ring];

                disc.fill.insert(disc.fill.end(), { x + cx * r, heightOnSpoke(r) + lift, z + sz * r });
            }
        }
    }

    void buildCross(Quads& cross, float x, float y, float z, float size, float thickness) {
        auto terrain = currentTerrain();
        auto start = middleHeight(terrain, x, y, z);
        auto half = thickness * 0.5f;

        cross.corners.clear();
        cross.corners.reserve(2 * crossPieces * 12);
        cross.x = x;
        cross.z = z;
        cross.size = size;
        cross.thickness = thickness;

        // Two bars at right angles, turned 45 degrees (an X), each in pieces that follow the ground. A
        // rise much steeper than a walkable slope (an object's top) is ignored, as for discs.
        for (auto angle : { 0.7853982f, 2.3561945f }) {
            auto ux = cosf(angle);
            auto uz = sinf(angle);
            float heights[crossPieces + 1]{};

            for (int k = 0; k <= crossPieces; ++k) {
                auto t = -size + 2.0f * size * k / crossPieces;
                auto height = gridHeight(terrain, x + ux * t, z + uz * t, y);

                heights[k] = fabsf(height - start) <= fabsf(t) * maxSlope + maxStep ? height : start;
            }

            for (int k = 0; k < crossPieces; ++k) {
                auto t0 = -size + 2.0f * size * k / crossPieces;
                auto t1 = -size + 2.0f * size * (k + 1) / crossPieces;
                auto h0 = heights[k] + lift;
                auto h1 = heights[k + 1] + lift;

                // One edge across the bar at t0, the other at t1.
                cross.corners.insert(cross.corners.end(), {
                    x + ux * t0 - uz * half, h0, z + uz * t0 + ux * half,
                    x + ux * t0 + uz * half, h0, z + uz * t0 - ux * half,
                    x + ux * t1 - uz * half, h1, z + uz * t1 + ux * half,
                    x + ux * t1 + uz * half, h1, z + uz * t1 - ux * half,
                });
            }
        }
    }

    void buildStrip(Quads& strip, float x0, float y0, float z0, float x1, float z1, float halfWidth) {
        auto terrain = currentTerrain();
        auto dx = x1 - x0;
        auto dz = z1 - z0;
        auto length = sqrtf(dx * dx + dz * dz);

        strip.corners.clear();
        strip.x = x0;
        strip.z = z0;
        strip.size = length;
        strip.thickness = halfWidth * 2.0f;

        if (length < 1.0f || halfWidth <= 0.0f) {
            return;
        }

        auto ux = dx / length;
        auto uz = dz / length;
        auto pieces = max((int)ceilf(length / stripPiece), 1);
        auto previous = middleHeight(terrain, x0, y0, z0);

        strip.corners.reserve((size_t)pieces * 12);

        // Pieces along it that follow the ground, walking out from the start: a rise much steeper than
        // a walkable slope (an object's top) is ignored, as for discs.
        auto heightAlong = [&](float t) {
            auto height = gridHeight(terrain, x0 + ux * t, z0 + uz * t, previous);

            if (fabsf(height - previous) <= stripPiece * maxSlope + maxStep) {
                previous = height;
            }

            return previous + lift;
        };

        auto h0 = heightAlong(0.0f);

        for (int k = 0; k < pieces; ++k) {
            auto t0 = length * k / pieces;
            auto t1 = length * (k + 1) / pieces;
            auto h1 = heightAlong(t1);

            // One edge across it at t0, the other at t1.
            strip.corners.insert(strip.corners.end(), {
                x0 + ux * t0 - uz * halfWidth, h0, z0 + uz * t0 + ux * halfWidth,
                x0 + ux * t0 + uz * halfWidth, h0, z0 + uz * t0 - ux * halfWidth,
                x0 + ux * t1 - uz * halfWidth, h1, z0 + uz * t1 + ux * halfWidth,
                x0 + ux * t1 + uz * halfWidth, h1, z0 + uz * t1 - ux * halfWidth,
            });
            h0 = h1;
        }
    }

    // The game camera's view and projection, as Direct3D takes them.
    static bool viewProjection(float (&out)[16]) {
        __try {
            auto world = *(void**)g_world;
            auto scene = world != nullptr ? g_getScene(world) : nullptr;
            auto camera = scene != nullptr ? g_sceneCamera(scene) : nullptr;
            auto matrix = camera != nullptr ? g_viewProjection(camera) : nullptr;

            if (matrix == nullptr) {
                return false;
            }

            memcpy(out, matrix, sizeof(out));

            return true;
        }
        __except (EXCEPTION_EXECUTE_HANDLER) {
            return false;
        }
    }

    bool viewProjectionMatrix(float (&out)[16]) {
        if (!g_isReady && !init()) {
            return false;
        }

        return viewProjection(out);
    }

    void* mainCamera() {
        if (!g_isReady && !init()) {
            return nullptr;
        }

        __try {
            auto world = *(void**)g_world;
            auto scene = world != nullptr ? g_getScene(world) : nullptr;

            return scene != nullptr ? g_sceneCamera(scene) : nullptr;
        }
        __except (EXCEPTION_EXECUTE_HANDLER) {
            return nullptr;
        }
    }

    bool worldToScreen(float wx, float wy, float wz, float& sx, float& sy,
        float width, float height, float* outDepth)
    {
        float m[16]{};

        if (!viewProjectionMatrix(m)) {
            return false;
        }

        float originX = 0.0f;
        float originY = 0.0f;
        float vw = width;
        float vh = height;

        if (vw <= 0.0f || vh <= 0.0f) {
            auto d3d9 = g_kanan != nullptr ? g_kanan->getD3D9Hook() : nullptr;
            auto device = d3d9 != nullptr ? d3d9->getDevice() : nullptr;
            D3DVIEWPORT9 vp{};

            if (device == nullptr || FAILED(device->GetViewport(&vp)) || vp.Width == 0 || vp.Height == 0) {
                return false;
            }

            originX = (float)vp.X;
            originY = (float)vp.Y;
            vw = (float)vp.Width;
            vh = (float)vp.Height;
        }

        const float cx = wx * m[0] + wy * m[4] + wz * m[8] + m[12];
        const float cy = wx * m[1] + wy * m[5] + wz * m[9] + m[13];
        const float cz = wx * m[2] + wy * m[6] + wz * m[10] + m[14];
        const float cw = wx * m[3] + wy * m[7] + wz * m[11] + m[15];

        if (cw <= 0.001f) {
            return false;
        }

        const float invW = 1.0f / cw;
        sx = originX + (cx * invW * 0.5f + 0.5f) * vw;
        sy = originY + (0.5f - cy * invW * 0.5f) * vh;

        if (outDepth != nullptr) {
            *outDepth = cz * invW;
        }

        return true;
    }

    Painter::~Painter() {
        end();
    }

    bool Painter::begin() {
#ifdef _WIN64
        // 701.1 renders through SDL3's GPU API: the game has no D3D9 device any more (the one
        // D3D9Hook holds is the dummy Kanan made to read the vtable), so DrawPrimitiveUP goes to
        // a window nobody shows. Collect the screen-space triangles instead and paint them with
        // ImGui's background draw list in Kanan::onFrame (drawToImGui). That has no depth
        // buffer: the shapes are drawn over the 3D view, not cut by characters in front of them.
        m_isImGui = true;
        m_device = nullptr;
        m_viewport = D3DVIEWPORT9{ 0, 0, (DWORD)ImGui::GetIO().DisplaySize.x, (DWORD)ImGui::GetIO().DisplaySize.y };

        if (m_viewport.Width == 0 || m_viewport.Height == 0 || !viewProjection(m_matrix)) {
            m_isImGui = false;
            return false;
        }

        m_depthA = 0.0f;
        m_depthB = 0.0f;
        m_hasStencil = false;

        return true;
#else
        auto d3d9 = g_kanan->getD3D9Hook();
        auto device = d3d9 != nullptr ? d3d9->getDevice() : nullptr;

        if (device == nullptr) {
            return false;
        }

        // Only the main view: reflections and other smaller views are drawn with other cameras.
        IDirect3DSurface9* backBuffer{};
        D3DSURFACE_DESC backBufferDesc{};

        if (FAILED(device->GetViewport(&m_viewport)) ||
            FAILED(device->GetBackBuffer(0, 0, D3DBACKBUFFER_TYPE_MONO, &backBuffer))) {
            return false;
        }

        backBuffer->GetDesc(&backBufferDesc);
        backBuffer->Release();

        if (m_viewport.Width != backBufferDesc.Width || m_viewport.Height != backBufferDesc.Height ||
            !viewProjection(m_matrix)) {
            return false;
        }

        // The projection's depth before the divide is a straight function of the distance from the
        // camera (clip z = a * clip w + b). A disc's depth is taken from a point pulled toward the
        // camera, so bumps of the ground can't cut into it while a character or object in front of it
        // (much closer than that) still covers it.
        auto& m = m_matrix;
        auto largest = 0;

        for (int k = 1; k < 3; ++k) {
            if (fabsf(m[k * 4 + 3]) > fabsf(m[largest * 4 + 3])) {
                largest = k;
            }
        }

        m_depthA = m[largest * 4 + 3] != 0.0f ? m[largest * 4 + 2] / m[largest * 4 + 3] : 0.0f;
        m_depthB = m[14] - m_depthA * m[15];

        // Whether the depth buffer has a stencil, so each pixel can be coloured only once.
        IDirect3DSurface9* depthSurface{};

        m_hasStencil = false;

        if (SUCCEEDED(device->GetDepthStencilSurface(&depthSurface)) && depthSurface != nullptr) {
            D3DSURFACE_DESC depthDesc{};

            if (SUCCEEDED(depthSurface->GetDesc(&depthDesc))) {
                m_hasStencil = depthDesc.Format == D3DFMT_D24S8 || depthDesc.Format == D3DFMT_D24FS8;
            }

            depthSurface->Release();
        }

        // Everything the drawing changes is put back by end.
        if (FAILED(device->CreateStateBlock(D3DSBT_ALL, &m_saved))) {
            m_saved = nullptr;
            return false;
        }

        m_device = device;

        device->SetVertexShader(nullptr);
        device->SetPixelShader(nullptr);
        device->SetFVF(D3DFVF_XYZRHW | D3DFVF_DIFFUSE);
        device->SetTexture(0, nullptr);
        device->SetRenderState(D3DRS_ZFUNC, D3DCMP_LESSEQUAL);
        device->SetRenderState(D3DRS_ZWRITEENABLE, FALSE);
        device->SetRenderState(D3DRS_ALPHABLENDENABLE, TRUE);
        device->SetRenderState(D3DRS_SRCBLEND, D3DBLEND_SRCALPHA);
        device->SetRenderState(D3DRS_DESTBLEND, D3DBLEND_INVSRCALPHA);
        device->SetRenderState(D3DRS_BLENDOP, D3DBLENDOP_ADD);
        device->SetRenderState(D3DRS_SEPARATEALPHABLENDENABLE, FALSE);
        device->SetRenderState(D3DRS_ALPHATESTENABLE, FALSE);
        device->SetRenderState(D3DRS_CULLMODE, D3DCULL_NONE);
        device->SetRenderState(D3DRS_LIGHTING, FALSE);
        device->SetRenderState(D3DRS_FOGENABLE, FALSE);
        device->SetRenderState(D3DRS_SCISSORTESTENABLE, FALSE);
        device->SetRenderState(D3DRS_SRGBWRITEENABLE, FALSE);
        device->SetTextureStageState(0, D3DTSS_COLOROP, D3DTOP_SELECTARG1);
        device->SetTextureStageState(0, D3DTSS_COLORARG1, D3DTA_DIFFUSE);
        device->SetTextureStageState(0, D3DTSS_ALPHAOP, D3DTOP_SELECTARG1);
        device->SetTextureStageState(0, D3DTSS_ALPHAARG1, D3DTA_DIFFUSE);
        device->SetTextureStageState(1, D3DTSS_COLOROP, D3DTOP_DISABLE);
        device->SetTextureStageState(1, D3DTSS_ALPHAOP, D3DTOP_DISABLE);
        device->SetRenderState(D3DRS_STENCILENABLE, m_hasStencil);

        if (m_hasStencil) {
            device->SetRenderState(D3DRS_TWOSIDEDSTENCILMODE, FALSE);
            device->SetRenderState(D3DRS_STENCILREF, stencilBit);
            device->SetRenderState(D3DRS_STENCILMASK, stencilBit);
            device->SetRenderState(D3DRS_STENCILWRITEMASK, stencilBit);
            device->SetRenderState(D3DRS_STENCILFAIL, D3DSTENCILOP_KEEP);
            device->SetRenderState(D3DRS_STENCILZFAIL, D3DSTENCILOP_KEEP);
        }

        return true;
#endif
    }

    template <typename AddQuads>
    void Painter::drawShape(float dx, float dz, Depth depth, AddQuads&& addQuads) {
        if (m_device == nullptr && !m_isImGui) {
            return;
        }

        auto& m = m_matrix;
        // How much nearer the camera the shape counts as (see depthPull).
        auto pull = depth == Depth::Close ? closeDepthPull : depthPull;

        // A world point before the divide (Direct3D's row vector times the matrix), moved by dx, dz.
        struct Clip {
            float x, y, z, w;
        };

        auto toClip = [&](const float* p) {
            auto px = p[0] + dx;
            auto pz = p[2] + dz;

            return Clip{
                px * m[0] + p[1] * m[4] + pz * m[8] + m[12],
                px * m[1] + p[1] * m[5] + pz * m[9] + m[13],
                px * m[2] + p[1] * m[6] + pz * m[10] + m[14],
                px * m[3] + p[1] * m[7] + pz * m[11] + m[15],
            };
        };

        // On the screen, with the pulled depth.
        auto toScreen = [&](const Clip& c, DWORD color) {
            auto depth = c.z / c.w;

            if (m_depthA != 0.0f) {
                auto pulled = c.w - pull;

                depth = pulled > 1.0f ? m_depthA + m_depthB / pulled : 0.0f;
            }

            Vertex out{};

            out.x = m_viewport.X + (c.x / c.w * 0.5f + 0.5f) * m_viewport.Width;
            out.y = m_viewport.Y + (0.5f - c.y / c.w * 0.5f) * m_viewport.Height;
            out.z = fminf(fmaxf(depth, 0.0f), 1.0f);
            out.rhw = 1.0f / c.w;
            out.color = color;

            return out;
        };

        auto& triangles = g_triangles;
        triangles.clear();

        // A triangle, cut to what's in front of the camera's near plane and near the screen (the part
        // left can have up to 8 corners; it's drawn as a fan).
        auto addTriangle = [&](const Clip& a, const Clip& b, const Clip& c, DWORD color) {
            Clip polygon[10]{ a, b, c };
            Clip cut[10]{};
            auto count = 3;

            // How far inside each edge a point is: the near plane, then left, right, bottom and top.
            auto inside = [](const Clip& p, int plane) {
                switch (plane) {
                case 0: return p.z;
                case 1: return guardBand * p.w + p.x;
                case 2: return guardBand * p.w - p.x;
                case 3: return guardBand * p.w + p.y;
                default: return guardBand * p.w - p.y;
                }
            };

            for (int plane = 0; plane < 5 && count >= 3; ++plane) {
                auto cutCount = 0;

                for (int i = 0; i < count; ++i) {
                    auto& p = polygon[i];
                    auto& q = polygon[(i + 1) % count];
                    auto dp = inside(p, plane);
                    auto dq = inside(q, plane);

                    if (dp >= 0.0f) {
                        cut[cutCount++] = p;
                    }

                    if ((dp >= 0.0f) != (dq >= 0.0f)) {
                        auto t = dp / (dp - dq);

                        cut[cutCount++] = Clip{ p.x + (q.x - p.x) * t, p.y + (q.y - p.y) * t, p.z + (q.z - p.z) * t,
                            p.w + (q.w - p.w) * t };
                    }
                }

                memcpy(polygon, cut, sizeof(Clip) * cutCount);
                count = cutCount;
            }

            if (count < 3) {
                return;
            }

            for (int i = 0; i < count; ++i) {
                if (!(polygon[i].w > 0.0f)) {
                    return;
                }
            }

            auto first = toScreen(polygon[0], color);

            for (int i = 1; i + 1 < count; ++i) {
                triangles.insert(triangles.end(), { first, toScreen(polygon[i], color), toScreen(polygon[i + 1], color) });
            }
        };

        // The quad a, b (one edge) and c, d (the next).
        auto addQuad = [&](const float* a, const float* b, const float* c, const float* d, DWORD color) {
            auto ca = toClip(a);
            auto cb = toClip(b);
            auto cc = toClip(c);
            auto cd = toClip(d);

            addTriangle(ca, cb, cc, color);
            addTriangle(cb, cd, cc, color);
        };

        addQuads(addQuad);

        if (triangles.empty()) {
            return;
        }

        if (m_isImGui) {
            g_imguiTriangles.insert(g_imguiTriangles.end(), triangles.begin(), triangles.end());
            return;
        }

        // Checked against what's already drawn (its depth pulled toward the camera, above), so
        // characters and objects in front of it cover it; or, over everything, not checked. Each pixel
        // is coloured only by the first triangle that reaches it: the stencil bit is set where the
        // shape has been drawn, and nothing more is drawn there.
        m_device->SetRenderState(D3DRS_ZENABLE, depth == Depth::Over ? D3DZB_FALSE : D3DZB_TRUE);
        m_device->SetRenderState(D3DRS_COLORWRITEENABLE, 0xF);

        if (m_hasStencil) {
            m_device->SetRenderState(D3DRS_STENCILFUNC, D3DCMP_NOTEQUAL);
            m_device->SetRenderState(D3DRS_STENCILPASS, D3DSTENCILOP_REPLACE);
        }

        m_device->DrawPrimitiveUP(D3DPT_TRIANGLELIST, (UINT)triangles.size() / 3, triangles.data(), sizeof(Vertex));

        // The bit is cleared again everywhere the shape covers, drawing nothing.
        if (m_hasStencil) {
            m_device->SetRenderState(D3DRS_ZENABLE, D3DZB_FALSE);
            m_device->SetRenderState(D3DRS_COLORWRITEENABLE, 0);
            m_device->SetRenderState(D3DRS_STENCILFUNC, D3DCMP_ALWAYS);
            m_device->SetRenderState(D3DRS_STENCILPASS, D3DSTENCILOP_ZERO);
            m_device->DrawPrimitiveUP(D3DPT_TRIANGLELIST, (UINT)triangles.size() / 3, triangles.data(), sizeof(Vertex));
        }
    }

    void Painter::draw(const Disc& disc, float dx, float dz, DWORD rimColor, DWORD fillColor, Depth depth) {
        if (disc.rim.empty()) {
            return;
        }

        // With no edge, the inside reaches all the way out (the rim is drawn as inside).
        if ((rimColor >> 24) == 0) {
            rimColor = fillColor;
        }

        drawShape(dx, dz, depth, [&](auto& addQuad) {
            // The rim first, then the inside: with the stencil, what's drawn first wins where they meet.
            for (int i = 0; i < disc.steps && (rimColor >> 24) != 0; ++i) {
                auto next = (i + 1) % disc.steps;

                addQuad(&disc.rim[i * 6], &disc.rim[i * 6 + 3], &disc.rim[next * 6], &disc.rim[next * 6 + 3], rimColor);
            }

            if ((fillColor >> 24) != 0) {
                for (int i = 0; i < disc.steps; ++i) {
                    auto next = (i + 1) % disc.steps;
                    auto rings = &disc.fill[i * disc.fillRings * 3];
                    auto ringsNext = &disc.fill[next * disc.fillRings * 3];

                    for (int ring = 0; ring + 1 < disc.fillRings; ++ring) {
                        addQuad(rings + (ring + 1) * 3, rings + ring * 3, ringsNext + (ring + 1) * 3,
                            ringsNext + ring * 3, fillColor);
                    }
                }
            }
        });
    }

    void Painter::draw(const Quads& quads, float dx, float dz, DWORD color, Depth depth) {
        if (quads.corners.empty() || (color >> 24) == 0) {
            return;
        }

        drawShape(dx, dz, depth, [&](auto& addQuad) {
            for (size_t i = 0; i + 12 <= quads.corners.size(); i += 12) {
                auto q = &quads.corners[i];

                addQuad(q, q + 3, q + 6, q + 9, color);
            }
        });
    }

    void Painter::end() {
        m_isImGui = false;

        if (m_saved != nullptr) {
            m_saved->Apply();
            m_saved->Release();
            m_saved = nullptr;
        }

        m_device = nullptr;
    }

    static void __fastcall renderDecalsHook(void* self) {
        auto original = (RenderDecalsFn)g_drawHook->getOriginal();

        original(self);

        if (g_drawnFrame == g_frame) {
            return;
        }

        auto wanted = false;

        for (auto drawer : g_drawers) {
            wanted = wanted || drawer->wantsToDraw();
        }

        // Nothing to draw: the triangle buffer is given back until something draws again.
        if (!wanted) {
            releaseBuffers();
            return;
        }

        Painter painter{};

        if (!painter.begin()) {
            return;
        }

        g_drawnFrame = g_frame;

        for (auto drawer : g_drawers) {
            if (drawer->wantsToDraw()) {
                drawer->drawGround(painter);
            }
        }

        painter.end();
    }

    bool addDrawer(Drawer* drawer) {
        if (!init()) {
            return false;
        }

        // Drawn right after the game draws the marks on the ground: the terrain and its depth are
        // there, the interface isn't yet.
        if (g_drawHook == nullptr) {
            auto renderer = GetModuleHandleA("Renderer2.dll");
            auto renderDecals = renderer != nullptr ?
                (uintptr_t)GetProcAddress(renderer, "?_RenderTerrainDecal@CRendererContext@pleione@@AEAAXXZ") : 0;

            if (renderDecals == 0) {
                log("[Ground] Couldn't find the ground drawing");
                return false;
            }

            g_drawHook = make_unique<FunctionHook>(renderDecals, (uintptr_t)&renderDecalsHook);

            if (!g_drawHook->isValid()) {
                log("[Ground] Couldn't hook the ground drawing");
                g_drawHook.reset();
                return false;
            }
        }

        g_drawers.push_back(drawer);

        return true;
    }

    void removeDrawer(Drawer* drawer) {
        g_drawers.erase(std::remove(g_drawers.begin(), g_drawers.end(), drawer), g_drawers.end());

        if (g_drawers.empty() && g_drawHook != nullptr) {
            g_drawHook->remove();
            g_drawHook.reset();
        }
    }

    void onFrame() {
        ++g_frame;
    }

    void drawToImGui() {
        if (g_imguiTriangles.empty()) {
            return;
        }

        auto list = ImGui::GetBackgroundDrawList();

        for (size_t i = 0; i + 2 < g_imguiTriangles.size(); i += 3) {
            const auto& a = g_imguiTriangles[i];
            const auto& b = g_imguiTriangles[i + 1];
            const auto& c = g_imguiTriangles[i + 2];

            // D3DCOLOR is 0xAARRGGBB, IM_COL32 takes R, G, B, A.
            auto color = [](DWORD d3d) {
                return IM_COL32((int)((d3d >> 16) & 0xFF), (int)((d3d >> 8) & 0xFF), (int)(d3d & 0xFF), (int)((d3d >> 24) & 0xFF));
            };

            list->AddTriangleFilled(ImVec2(a.x, a.y), ImVec2(b.x, b.y), ImVec2(c.x, c.y), color(a.color));
        }

        g_imguiTriangles.clear();
    }

    DWORD color(const float (&rgba)[4], float alphaScale) {
        auto toByte = [](float value) { return (DWORD)(fminf(fmaxf(value, 0.0f), 1.0f) * 255.0f + 0.5f); };

        return D3DCOLOR_ARGB(toByte(rgba[3] * alphaScale), toByte(rgba[0]), toByte(rgba[1]), toByte(rgba[2]));
    }

    void releaseBuffers() {
        if (g_triangles.capacity() != 0) {
            std::vector<Vertex>{}.swap(g_triangles);
        }
    }
}
}

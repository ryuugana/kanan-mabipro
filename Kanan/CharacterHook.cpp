#include <array>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include <Windows.h>

#include <FunctionHook.hpp>
#include <Scan.hpp>

#include "GroundDrawing.hpp"
#include "Log.hpp"
#include "CharacterHook.hpp"

using namespace std;

namespace kanan {
    constexpr size_t maxCharacterUpdateCallbacks = 32;
    static unique_ptr<FunctionHook> g_updateHook{};
    static array<CharacterUpdateCallback, maxCharacterUpdateCallbacks> g_callbacks{};
    static atomic<size_t> g_callbackCount{ 0 };
    static mutex g_callbackRegisterMutex{};
    static bool g_triedHook{ false };

    // pleione::CCharacter::Update, 700.2 x64: Pleione.dll 0x1801c0d18 (FUN_1801c0d18, 285 bytes;
    // old 606.1 x86 FUN_63912b29, 226 bytes). Args: rcx = character, rdx/r8/r9 = a1..a3, a4 on the
    // stack (the old x86 __fastcall `edx` filler is gone; keep uintptr_t so pointer args in
    // rdx/r8/r9 are forwarded untruncated to the renderEntry update FUN_1803b3234).
    static void __fastcall hookedUpdate(uintptr_t character, uintptr_t a1, uintptr_t a2, uintptr_t a3, uintptr_t a4) {
        auto orig = (decltype(hookedUpdate)*)g_updateHook->getOriginal();

        orig(character, a1, a2, a3, a4);

        const size_t count = g_callbackCount.load(memory_order_acquire);
        for (size_t i = 0; i < count; ++i) {
            g_callbacks[i](character);
        }
    }

    bool addCharacterUpdateCallback(CharacterUpdateCallback callback) {
        scoped_lock<mutex> _{ g_callbackRegisterMutex };

        if (!g_triedHook) {
            g_triedHook = true;

            // 700.2 x64 CCharacter::Update pattern — verified 1 hit in Pleione.dll at 0x1801c0d18.
            // Matches the old x86 Update's shape: reads renderEntry at [rcx+0x2c8] (old 0x198) and
            // calls the renderEntry update when non-null, calls vtable +0x3c8 (old +0x1e4, twice),
            // checks CFeatureMatrix id 0x8c (old Ordinal_7725), [char+0x168] (old 0xe8),
            // [char+0x2d0] (old 0x19c), [char+0x2a8] (old 0x188), calls vtable +0x3a8 (old +0x1d4)
            // for the out-param and finishes with the world flag byte.
            constexpr auto updatePattern =
                "56 57 48 83 EC 48 48 89 CE 48 8B 05 ? ? ? ? 48 31 E0 48 89 44 24 ? 48 8B 89 C8 02 00 00 48 85 C9 74 ? "
                "48 8B 84 24 80 00 00 00 48 89 44 24 ? E8 ? ? ? ? 48 8B 06 48 89 F1 FF 90 C8 03 00 00 84 C0 74 ?";

            if (auto update = scan("Pleione.dll", updatePattern)) {
                g_updateHook = make_unique<FunctionHook>(*update, (uintptr_t)&hookedUpdate);
                if (g_updateHook->isValid()) {
                    log("[CharacterHook] Hooked CCharacter::Update at %p", (void*)*update);
                }
                else {
                    log("[CharacterHook] Failed to hook CCharacter::Update at %p", (void*)*update);
                    g_updateHook.reset();
                }
            }
            else {
                log("[CharacterHook] TODO(x64): character update function not located in 700.2; update callbacks disabled.");
            }
        }

        if (g_updateHook == nullptr || !g_updateHook->isValid()) {
            return false;
        }

        const size_t idx = g_callbackCount.load(memory_order_relaxed);
        if (idx >= maxCharacterUpdateCallbacks) {
            log("[CharacterHook] Too many character update callbacks");
            return false;
        }

        g_callbacks[idx] = move(callback);
        g_callbackCount.store(idx + 1, memory_order_release);

        return true;
    }

    // ======================================================================================
    // Shared custom overhead condition icon manager (IDs 161..191)
    // ======================================================================================
    namespace {
        namespace cond_offsets {
            // 700.2 x64 CCharacter (vtable 0x18089e538): byte offset of the getConditionMgr vtable
            // slot is 0x120 (slot index 36; x86 was 0x90) -> 0x1801274f8 = mov rax,[rcx+0xe0].
            constexpr uintptr_t getConditionMgr = 0x120;
            // 700.2 x64 CCharacter renderEntry (CAppearance_Human*) pointer at [CCharacter+0x2c8]
            // (was 0x198): read in CCharacter::Update 0x1801c0d18 (mov rcx,[rcx+0x2c8]) and in
            // FUN_18015a0ca (mov rbx,[rax+0x2c8]; old FUN_638d78d6 did [char+0x198]).
            constexpr uintptr_t renderEntry = 0x2C8;
            // 700.2 x64 renderEntry+0x18 = CCharacterSticker* (was renderEntry+0x0C): the
            // ShowConditions thunk 0x1803b5d2c loads [rcx+0x18], and the renderEntry ctor
            // FUN_1803b40da stores the CCharacterSticker (FUN_180045b10) at param_1[3] = +0x18.
            constexpr uintptr_t sticker = 0x18;
            // 700.2 x64 CCharacterSticker+0x90 = CConditionBalloon* (was 0x70): CCharacterSticker
            // ctor FUN_180045b10 stores the CConditionBalloon (ctor FUN_1805b4c10) at [this+0x90]
            // (local_30[0x12]); ShowConditions thunk 0x1803b5d2c loads [rax+0x90].
            constexpr uintptr_t conditionBalloon = 0x90;
            // 700.2 x64 CConditionBalloon vtable 0x18092cec8: slot index 6 = byte offset 0x30 ->
            // FUN_1805b4cec (Render). (x86 was 0x18.)
            constexpr uintptr_t balloonRenderSlot = 0x30;
            // 700.2 x64 CConditionBalloon fields (verified in Render 0x1805b4cec / its decompile):
            constexpr uintptr_t balloonOwnerId = 0x120;    // uint64_t owner entity ID (was 0xD8)
            constexpr uintptr_t balloonConditions = 0x138; // vector<uint32_t> of condition ids (was 0xE8)
        }

        constexpr uint64_t stoneConditionBit = 1ull << 5; // Stone (5) is the only vanilla condition Update shows on others

        constexpr uint32_t vanillaConditionLimit = 161; // Vanilla IDs are 0..160
        constexpr uint32_t maxCustomConditionId = 191;  // Fits inside flag word 2 (IDs 128..191)
        constexpr size_t customFlagWords = 3;

        // Condition icons are 16x16 cells in a 256x128 A1R5G5B5 DDS image; cell (1, 0) is used
        // because cell (0, 0) means "no icon" to the client.
        constexpr uint32_t condIconWidth = 256;
        constexpr uint32_t condIconHeight = 128;
        constexpr uint32_t condIconCellX = 1 * 16;

        struct EslString {
            void* data;
        };

        struct FlagVector {
            uint64_t* begin;
            uint64_t* end;
            uint64_t* capacity;
        };

        using GetPointerFn = uintptr_t(__thiscall*)(uintptr_t object);
        using StringConstructFn = EslString*(__thiscall*)(EslString* str, const wchar_t* text);
        using StringDestructFn = void(__thiscall*)(EslString* str);
        using ConditionDescFindFn = const void*(__thiscall*)(uintptr_t descMgr, uint32_t condition);
        using ConditionLoadXmlFn = bool(__thiscall*)(uintptr_t descMgr, const EslString* path);
        using ConditionGetFlagFn = uint64_t(__thiscall*)(uintptr_t conditionMgr, uint32_t index);
        using FileLoadFn = const uint8_t*(__thiscall*)(uintptr_t fileSystem, const EslString* path, uint32_t* size, void* desc);
        using FileFreeFn = void(__thiscall*)(uintptr_t fileSystem, const uint8_t* data);
        using ShowConditionsFn = void(__thiscall*)(uintptr_t renderEntry, const FlagVector* flags);

        struct CustomCondApi {
            bool initialized{ false };
            bool ready{ false };
            StringConstructFn stringConstruct{ nullptr };
            StringDestructFn stringDestruct{ nullptr };
            ConditionDescFindFn conditionFind{ nullptr };
            ConditionLoadXmlFn conditionLoadXml{ nullptr };
            ConditionGetFlagFn conditionGetFlag{ nullptr };
            ShowConditionsFn showConditions{ nullptr };
            uintptr_t conditionDescMgr{ 0 };
            FileLoadFn fileLoad{ nullptr };
            FileFreeFn fileFree{ nullptr };
            uintptr_t fileSystem{ 0 };
            uint8_t* loadXmlLimitByte{ nullptr };
        };

        CustomCondApi g_condApi{};
        mutex g_condMutex{};
        // Per-renderEntry bitmask of active custom condition IDs (bit (id - 128) in flag word 2).
        unordered_map<uintptr_t, uint64_t> g_customCondBits{};
        // Non-local renderEntries currently displaying a showOnOthers custom condition.
        unordered_set<uintptr_t> g_otherCustomEntries{};
        atomic<uint64_t> g_showOnOthersMask{ 0 };
        atomic<bool> g_hasAnyCustomConds{ false };
        atomic<bool> g_hasOtherCustomConds{ false };
        DWORD g_lastCustomCondPruneTick{ 0 };
        unique_ptr<FunctionHook> g_balloonRenderHook{};
        bool g_triedBalloonRenderHook{ false };

        static uintptr_t readRenderEntrySafe(void* character) {
            if (character == nullptr) {
                return 0;
            }
            __try {
                return *reinterpret_cast<const uintptr_t*>(reinterpret_cast<uintptr_t>(character) + cond_offsets::renderEntry);
            }
            __except (EXCEPTION_EXECUTE_HANDLER) {
                return 0;
            }
        }

        // Finds the immediate `161` (0xA1) byte in the LoadXML condition-limit compare.
        // 700.2 x64 (Standard.dll LoadXML 0x180009412): `81 F9 A1 00 00 00 7C 11` at 0x180009947
        // (cmp ecx, 0xA1; jl ...) — the limit immediate byte is at code[i+2].
        // (x86 was `81 7D ?? A1 00 00 00 7C` with the byte at i+3.)
        static uint8_t* findLoadXmlLimitByte(uintptr_t loadXmlAddr) {
            if (loadXmlAddr == 0) {
                return nullptr;
            }
            const auto* code = reinterpret_cast<const uint8_t*>(loadXmlAddr);
            for (size_t i = 0; i < 0xC00; ++i) {
                if (code[i] == 0x81 && code[i + 1] == 0xF9 &&
                    code[i + 2] == (uint8_t)vanillaConditionLimit &&
                    code[i + 3] == 0x00 && code[i + 4] == 0x00 && code[i + 5] == 0x00 &&
                    code[i + 6] == 0x7C)
                {
                    return const_cast<uint8_t*>(&code[i + 2]);
                }
            }
            return nullptr;
        }

        static bool ensureCustomCondApi() {
            if (g_condApi.initialized) {
                return g_condApi.ready;
            }
            g_condApi.initialized = true;

            if (auto standard = GetModuleHandleA("Standard.dll")) {
                g_condApi.conditionDescMgr = (uintptr_t)GetProcAddress(standard, "?g_cConditionMgrBlock@core@@3PAEA");
                g_condApi.conditionFind = (ConditionDescFindFn)GetProcAddress(standard,
                    "?Find@CConditionDescMgr@core@@QEAAPEBUSConditionDesc@2@W4ECharacterCondition@@@Z");
                g_condApi.conditionLoadXml = (ConditionLoadXmlFn)GetProcAddress(standard,
                    "?LoadXML@CConditionDescMgr@core@@AEAA_NAEBV?$CStringT@_WVunicode_string_trait@esl@@Vunicode_string_implement@2@@esl@@@Z");
                g_condApi.conditionGetFlag = (ConditionGetFlagFn)GetProcAddress(standard,
                    "?GetFlag@IConditionMgr@core@@QEBA_KK@Z");
            }

            if (auto esl = GetModuleHandleA("ESL.dll")) {
                g_condApi.stringConstruct = (StringConstructFn)GetProcAddress(esl,
                    "??0?$CStringT@_WVunicode_string_trait@esl@@Vunicode_string_implement@2@@esl@@QEAA@PEB_W@Z");
                g_condApi.stringDestruct = (StringDestructFn)GetProcAddress(esl,
                    "??1?$CStringT@_WVunicode_string_trait@esl@@Vunicode_string_implement@2@@esl@@QEAA@XZ");
                g_condApi.fileSystem = (uintptr_t)GetProcAddress(esl, "?g_cFileSystemBlock@esl@@3PAEA");
                g_condApi.fileLoad = (FileLoadFn)GetProcAddress(esl,
                    "?LoadImmediate@CFileSystem@esl@@QEAAPEBEAEBV?$CStringT@_WVunicode_string_trait@esl@@Vunicode_string_implement@2@@2@AEAKPEAUfile_desc@2@@Z");
                g_condApi.fileFree = (FileFreeFn)GetProcAddress(esl, "?FreeImmediate@CFileSystem@esl@@QEAAXPEBE@Z");
            }

            // 700.2 x64 ShowConditions wrapper (Pleione 0x1803b5d2c, 22 bytes; old x86 0x63a3a205):
            // renderEntry (CAppearance_Human*, rcx) -> +0x18 CCharacterSticker -> +0x90
            // CConditionBalloon, tail-jump to CConditionBalloon::ShowConditions 0x1805b5180 (rebuilds
            // balloon+0x138 conditions from the flag vector, filtering by ownerId == localId like the
            // old 0x63b61bf2). Called the same way by FUN_18015a0ca (old FUN_638d78d6).
            // Pattern verified: 1 hit in Pleione.dll at 0x1803b5d2c.
            if (auto showConditions = scan("Pleione.dll", "48 8B 41 18 48 85 C0 74 ? 48 8B 88 90 00 00 00 E9 ? ? ? ? C3")) {
                g_condApi.showConditions = (ShowConditionsFn)*showConditions;
            }

            if (g_condApi.conditionLoadXml != nullptr) {
                g_condApi.loadXmlLimitByte = findLoadXmlLimitByte((uintptr_t)g_condApi.conditionLoadXml);
            }

            g_condApi.ready =
                g_condApi.conditionDescMgr != 0 &&
                g_condApi.conditionFind != nullptr &&
                g_condApi.conditionLoadXml != nullptr &&
                g_condApi.conditionGetFlag != nullptr &&
                g_condApi.stringConstruct != nullptr &&
                g_condApi.stringDestruct != nullptr &&
                g_condApi.showConditions != nullptr &&
                g_condApi.fileSystem != 0 &&
                g_condApi.fileLoad != nullptr &&
                g_condApi.fileFree != nullptr &&
                g_condApi.loadXmlLimitByte != nullptr;

            if (!g_condApi.ready) {
                string missing;
                auto need = [&](const char* name, bool ok) {
                    if (!ok) {
                        if (!missing.empty()) {
                            missing += ", ";
                        }
                        missing += name;
                    }
                };
                need("condition manager", g_condApi.conditionDescMgr != 0);
                need("condition find", g_condApi.conditionFind != nullptr);
                need("condition LoadXML", g_condApi.conditionLoadXml != nullptr);
                need("condition GetFlag", g_condApi.conditionGetFlag != nullptr);
                need("ShowConditions", g_condApi.showConditions != nullptr);
                need("LoadXML limit byte", g_condApi.loadXmlLimitByte != nullptr);
                need("ESL strings", g_condApi.stringConstruct != nullptr && g_condApi.stringDestruct != nullptr);
                need("ESL files", g_condApi.fileSystem != 0 && g_condApi.fileLoad != nullptr && g_condApi.fileFree != nullptr);
                log("[CustomCondition] Not available (can't resolve: %s)", missing.c_str());
            }

            return g_condApi.ready;
        }

        static bool setLoadLimitByte(uint8_t* limit, uint8_t from, uint8_t to) {
            DWORD oldProtect{};
            if (limit == nullptr || *limit != from || !VirtualProtect(limit, 1, PAGE_EXECUTE_READWRITE, &oldProtect)) {
                return false;
            }
            *limit = to;
            VirtualProtect(limit, 1, oldProtect, &oldProtect);
            return true;
        }

        static bool readGameFile(const wchar_t* file, vector<uint8_t>& out) {
            EslString path{};
            uint32_t size{};
            const uint8_t* data{ nullptr };

            __try {
                g_condApi.stringConstruct(&path, file);
                data = g_condApi.fileLoad(g_condApi.fileSystem, &path, &size, nullptr);
                g_condApi.stringDestruct(&path);
            }
            __except (EXCEPTION_EXECUTE_HANDLER) {
                return false;
            }

            if (data == nullptr) {
                return false;
            }

            out.assign(data, data + size);

            __try {
                g_condApi.fileFree(g_condApi.fileSystem, data);
            }
            __except (EXCEPTION_EXECUTE_HANDLER) {}

            return true;
        }

        static bool makeConditionIconDds(const vector<uint8_t>& skillIcons, uint32_t cellX, uint32_t cellY, vector<uint8_t>& out) {
            constexpr size_t headerSize = 128;
            const uint32_t srcX = cellX * 32;
            const uint32_t srcY = cellY * 32;

            if (skillIcons.size() < headerSize || memcmp(skillIcons.data(), "DDS ", 4) != 0) {
                return false;
            }

            uint32_t height{}, width{}, bits{}, red{}, green{}, blue{}, alpha{};
            memcpy(&height, &skillIcons[12], 4);
            memcpy(&width, &skillIcons[16], 4);
            memcpy(&bits, &skillIcons[88], 4);
            memcpy(&red, &skillIcons[92], 4);
            memcpy(&green, &skillIcons[96], 4);
            memcpy(&blue, &skillIcons[100], 4);
            memcpy(&alpha, &skillIcons[104], 4);

            if (bits != 16 || red != 0x7C00 || green != 0x3E0 || blue != 0x1F || alpha != 0x8000 ||
                width < srcX + 32 || height < srcY + 32 || skillIcons.size() < headerSize + width * height * 2)
            {
                return false;
            }

            auto source = [&](uint32_t x, uint32_t y) {
                uint16_t pixel{};
                memcpy(&pixel, &skillIcons[headerSize + ((srcY + y) * width + srcX + x) * 2], 2);
                return pixel;
            };

            vector<uint16_t> pixels(condIconWidth * condIconHeight, 0);

            for (uint32_t y = 0; y < 16; ++y) {
                for (uint32_t x = 0; x < 16; ++x) {
                    uint32_t r{}, g{}, b{}, opaque{};
                    for (uint32_t dy = 0; dy < 2; ++dy) {
                        for (uint32_t dx = 0; dx < 2; ++dx) {
                            auto pixel = source(x * 2 + dx, y * 2 + dy);
                            if (pixel & 0x8000) {
                                r += (pixel >> 10) & 31;
                                g += (pixel >> 5) & 31;
                                b += pixel & 31;
                                ++opaque;
                            }
                        }
                    }
                    if (opaque >= 2) {
                        pixels[y * condIconWidth + condIconCellX + x] =
                            (uint16_t)(0x8000 | (r / opaque) << 10 | (g / opaque) << 5 | (b / opaque));
                    }
                }
            }

            out.assign(skillIcons.begin(), skillIcons.begin() + headerSize);
            uint32_t pitch = condIconWidth * 2, mipmaps = 0;
            memcpy(&out[12], &condIconHeight, 4);
            memcpy(&out[16], &condIconWidth, 4);
            memcpy(&out[20], &pitch, 4);
            memcpy(&out[28], &mipmaps, 4);
            out.insert(out.end(), (uint8_t*)pixels.data(), (uint8_t*)(pixels.data() + pixels.size()));
            return true;
        }

        static bool writeDataFileIfChanged(const filesystem::path& file, const void* data, size_t size) {
            error_code error{};
            if (filesystem::exists(file, error) && filesystem::file_size(file, error) == size) {
                ifstream in{ file, ios::binary };
                vector<char> existing(size);
                if (in.read(existing.data(), size) && memcmp(existing.data(), data, size) == 0) {
                    return true;
                }
            }
            filesystem::create_directories(file.parent_path(), error);
            ofstream out{ file, ios::binary | ios::trunc };
            return out.write((const char*)data, size).good();
        }

        static bool isConditionDefinedSafe(uint32_t conditionId) {
            __try {
                return g_condApi.conditionFind(g_condApi.conditionDescMgr, conditionId) != nullptr;
            }
            __except (EXCEPTION_EXECUTE_HANDLER) {
                return false;
            }
        }

        static bool loadConditionXmlSafe(const wchar_t* file) {
            __try {
                EslString path{};
                g_condApi.stringConstruct(&path, file);
                auto result = g_condApi.conditionLoadXml(g_condApi.conditionDescMgr, &path);
                g_condApi.stringDestruct(&path);
                return result;
            }
            __except (EXCEPTION_EXECUTE_HANDLER) {
                return false;
            }
        }

        static uintptr_t getConditionMgrSafe(uintptr_t character) {
            __try {
                auto get = (GetPointerFn)(*(uintptr_t**)character)[cond_offsets::getConditionMgr / sizeof(uintptr_t)];
                return get(character);
            }
            __except (EXCEPTION_EXECUTE_HANDLER) {
                return 0;
            }
        }

        static uintptr_t getBalloonSafe(uintptr_t renderEntry) {
            __try {
                auto sticker = *(uintptr_t*)(renderEntry + cond_offsets::sticker);
                return sticker != 0 ? *(uintptr_t*)(sticker + cond_offsets::conditionBalloon) : 0;
            }
            __except (EXCEPTION_EXECUTE_HANDLER) {
                return 0;
            }
        }

        static bool readBalloonOwnerIdSafe(uintptr_t balloon, uint64_t& outOwnerId) {
            outOwnerId = 0;
            if (balloon == 0) {
                return false;
            }
            __try {
                outOwnerId = *(uint64_t*)(balloon + cond_offsets::balloonOwnerId);
                return true;
            }
            __except (EXCEPTION_EXECUTE_HANDLER) {
                return false;
            }
        }

        static bool writeBalloonOwnerIdSafe(uintptr_t balloon, uint64_t ownerId) {
            if (balloon == 0) {
                return false;
            }
            __try {
                *(uint64_t*)(balloon + cond_offsets::balloonOwnerId) = ownerId;
                return true;
            }
            __except (EXCEPTION_EXECUTE_HANDLER) {
                return false;
            }
        }

        static uintptr_t readBalloonRenderFnSafe(uintptr_t balloon) {
            if (balloon == 0) {
                return 0;
            }
            __try {
                auto vtable = *(uintptr_t**)balloon;
                return vtable != nullptr ? vtable[cond_offsets::balloonRenderSlot / sizeof(uintptr_t)] : 0;
            }
            __except (EXCEPTION_EXECUTE_HANDLER) {
                return 0;
            }
        }

        // Checks whether `balloon`'s displayed condition vector contains any custom ID in `othersMask`.
        static bool balloonHasOtherCustomCondSafe(uintptr_t balloon, uint64_t othersMask, uint64_t& outOwnerId) {
            outOwnerId = 0;
            if (balloon == 0 || othersMask == 0) {
                return false;
            }
            __try {
                auto list = *(uint32_t***)(balloon + cond_offsets::balloonConditions);
                if (list == nullptr || list[0] == list[1]) {
                    return false;
                }
                for (auto it = list[0]; it != list[1]; ++it) {
                    uint32_t cid = *it;
                    if (cid >= vanillaConditionLimit && cid <= maxCustomConditionId &&
                        ((othersMask >> (cid % 64)) & 1ull) != 0)
                    {
                        outOwnerId = *(uint64_t*)(balloon + cond_offsets::balloonOwnerId);
                        return true;
                    }
                }
                return false;
            }
            __except (EXCEPTION_EXECUTE_HANDLER) {
                return false;
            }
        }

        // pleione::CConditionBalloon::Render filters out non-local characters' conditions except
        // Stone (5) and Mana Shield (59). When another character's balloon contains a showOnOthers
        // custom condition (e.g. Restoration 163), temporarily match its ownerId to localId so the
        // client renders the icon and tooltip natively, then restore ownerId immediately.
        // 700.2 x64 CConditionBalloon::Render decompiles as (balloon, param_2, param_3) -> 3 args
        // (the old x86 `edx` filler argument is gone).
        static uint32_t __fastcall hookedBalloonRender(uintptr_t balloon, uintptr_t param2, uintptr_t param3) {
            auto orig = (decltype(hookedBalloonRender)*)g_balloonRenderHook->getOriginal();

            if (!g_hasOtherCustomConds.load(memory_order_relaxed) || balloon == 0) {
                return orig(balloon, param2, param3);
            }

            const uint64_t othersMask = g_showOnOthersMask.load(memory_order_relaxed);
            uint64_t savedOwnerId = 0;
            bool spoofed = false;

            if (balloonHasOtherCustomCondSafe(balloon, othersMask, savedOwnerId)) {
                const uint64_t localId = ground::localId();
                if (localId != 0 && savedOwnerId != localId) {
                    spoofed = writeBalloonOwnerIdSafe(balloon, localId);
                }
            }

            const uint32_t result = orig(balloon, param2, param3);

            if (spoofed) {
                writeBalloonOwnerIdSafe(balloon, savedOwnerId);
            }

            return result;
        }

        static void ensureBalloonRenderHook(uintptr_t balloon) {
            if (g_triedBalloonRenderHook || balloon == 0) {
                return;
            }
            g_triedBalloonRenderHook = true;

            auto renderFn = readBalloonRenderFnSafe(balloon);
            if (renderFn == 0) {
                log("[CustomCondition] Failed to read CConditionBalloon::Render from vtable");
                return;
            }

            g_balloonRenderHook = make_unique<FunctionHook>(renderFn, (uintptr_t)&hookedBalloonRender);
            if (g_balloonRenderHook->isValid()) {
                log("[CustomCondition] Hooked CConditionBalloon::Render at %p", (void*)renderFn);
            }
            else {
                log("[CustomCondition] Failed to hook CConditionBalloon::Render at %p", (void*)renderFn);
            }
        }

        // Reads the bitmask of custom conditions (IDs 161..191) currently displayed in renderEntry's balloon.
        static bool readBalloonCustomBitsSafe(uintptr_t renderEntry, uint64_t& outBits) {
            outBits = 0;
            __try {
                auto sticker = *(uintptr_t*)(renderEntry + cond_offsets::sticker);
                if (sticker == 0) {
                    return false;
                }
                auto balloon = *(uintptr_t*)(sticker + cond_offsets::conditionBalloon);
                if (balloon == 0) {
                    return false;
                }
                auto list = *(uint32_t***)(balloon + cond_offsets::balloonConditions);
                if (list == nullptr) {
                    return false;
                }
                for (auto it = list[0]; it != list[1]; ++it) {
                    uint32_t cid = *it;
                    if (cid >= vanillaConditionLimit && cid <= maxCustomConditionId) {
                        outBits |= 1ull << (cid % 64);
                    }
                }
                return true;
            }
            __except (EXCEPTION_EXECUTE_HANDLER) {
                return false;
            }
        }

        static bool applyCustomConditionsSafe(uintptr_t conditionMgr, uintptr_t renderEntry, uint64_t customWord2Bits,
            bool isOtherChar, uintptr_t balloon, uint64_t savedOwnerId, uint64_t localId)
        {
            __try {
                uint64_t words[customFlagWords]{};
                for (uint32_t i = 0; i < customFlagWords; ++i) {
                    words[i] = g_condApi.conditionGetFlag(conditionMgr, i);
                }

                // For other characters, CConditionBalloon::Update only accepts conditions when ownerId == localId
                // (except Stone=5). Keep only Stone from their vanilla flags while temporarily matching ownerId
                // so our custom icon is added without exposing their hidden vanilla conditions.
                bool spoofed = false;
                if (isOtherChar && customWord2Bits != 0 && balloon != 0 && localId != 0) {
                    words[0] &= stoneConditionBit;
                    words[1] = 0;
                    words[2] = customWord2Bits;
                    *(uint64_t*)(balloon + cond_offsets::balloonOwnerId) = localId;
                    spoofed = true;
                }
                else {
                    words[2] |= customWord2Bits;
                }

                FlagVector flags{ words, words + customFlagWords, words + customFlagWords };
                g_condApi.showConditions(renderEntry, &flags);

                if (spoofed) {
                    *(uint64_t*)(balloon + cond_offsets::balloonOwnerId) = savedOwnerId;
                }
                return true;
            }
            __except (EXCEPTION_EXECUTE_HANDLER) {
                return false;
            }
        }
    }

    bool registerCustomCondition(const CustomConditionSpec& spec) {
        if (spec.conditionId < vanillaConditionLimit || spec.conditionId > maxCustomConditionId) {
            return false;
        }

        scoped_lock<mutex> _{ g_condMutex };
        if (!ensureCustomCondApi()) {
            return false;
        }

        wchar_t clientPath[MAX_PATH]{};
        GetModuleFileNameW(nullptr, clientPath, MAX_PATH);
        auto root = filesystem::path{ clientPath }.parent_path();

        vector<uint8_t> skillIcons{}, icon{};
        if (!readGameFile(spec.skillSheet, skillIcons) ||
            !makeConditionIconDds(skillIcons, spec.skillCellX, spec.skillCellY, icon))
        {
            log("[CustomCondition] Couldn't generate icon for %s (%u) from %ls",
                spec.engName, spec.conditionId, spec.skillSheet);
            return false;
        }

        char xmlBuf[1024]{};
        int xmlLen = snprintf(xmlBuf, sizeof(xmlBuf),
            "\xEF\xBB\xBF<?xml version=\"1.0\" encoding=\"utf-16\"?>\r\n"
            "<CharacterCondition>\r\n"
            "\t<CharacterConditionList>\r\n"
            "\t\t<CharacterCondition ConditionID=\"%u\" Type=\"0\" Priority=\"0\" ConditionEngName=\"%s\" "
            "ConditionLocalName=\"%s\" ImageFile=\"%s\" "
            "PositionX=\"1\" PositionY=\"0\" DurationType=\"1\" DefaultDurationTime=\"0\" Color=\"00000000\" />\r\n"
            "\t</CharacterConditionList>\r\n"
            "</CharacterCondition>",
            spec.conditionId, spec.engName, spec.localName, spec.iconPath);

        if (xmlLen <= 0 || xmlLen >= (int)sizeof(xmlBuf)) {
            return false;
        }

        if (!writeDataFileIfChanged(root / spec.iconPath, icon.data(), icon.size()) ||
            !writeDataFileIfChanged(root / spec.xmlPath, xmlBuf, (size_t)xmlLen))
        {
            log("[CustomCondition] Failed to write %s (%u) files to data folder", spec.engName, spec.conditionId);
            return false;
        }

        if (!isConditionDefinedSafe(spec.conditionId)) {
            const uint8_t targetLimit = (uint8_t)(spec.conditionId + 1);
            if (!setLoadLimitByte(g_condApi.loadXmlLimitByte, (uint8_t)vanillaConditionLimit, targetLimit)) {
                log("[CustomCondition] Unexpected LoadXML condition limit byte for %s (%u)", spec.engName, spec.conditionId);
                return false;
            }
            auto loaded = loadConditionXmlSafe(spec.xmlPath);
            // Always restore the original vanilla limit (161) so subsequent custom conditions load cleanly.
            setLoadLimitByte(g_condApi.loadXmlLimitByte, targetLimit, (uint8_t)vanillaConditionLimit);
            log("[CustomCondition] Loading %ls %s", spec.xmlPath, loaded ? "succeeded" : "failed");
        }

        bool defined = isConditionDefinedSafe(spec.conditionId);
        if (defined && spec.showOnOthers) {
            const uint64_t bit = 1ull << (spec.conditionId % 64);
            g_showOnOthersMask.fetch_or(bit, memory_order_release);
        }
        log("[CustomCondition] %s condition (%u) %s", spec.engName, spec.conditionId, defined ? "is loaded" : "isn't loaded");
        return defined;
    }

    void setCustomConditionVisible(uintptr_t character, uintptr_t renderEntry, uint32_t conditionId, bool visible) {
        if (character == 0 || renderEntry == 0 ||
            conditionId < vanillaConditionLimit || conditionId > maxCustomConditionId)
        {
            return;
        }

        scoped_lock<mutex> _{ g_condMutex };
        if (!g_condApi.ready) {
            return;
        }

        const uint64_t bit = 1ull << (conditionId % 64);
        const uintptr_t balloon = getBalloonSafe(renderEntry);
        uint64_t ownerId = 0;
        const uint64_t localId = ground::localId();
        const bool isOtherChar = readBalloonOwnerIdSafe(balloon, ownerId) && localId != 0 && ownerId != 0 && ownerId != localId;
        const uint64_t othersMask = g_showOnOthersMask.load(memory_order_relaxed);

        if (isOtherChar && ((othersMask & bit) == 0)) {
            return;
        }

        auto it = g_customCondBits.find(renderEntry);
        const uint64_t prevBits = (it != g_customCondBits.end()) ? it->second : 0ull;
        const uint64_t nextBits = visible ? (prevBits | bit) : (prevBits & ~bit);

        if (nextBits == 0 && prevBits == 0) {
            return;
        }

        if (nextBits == 0) {
            g_customCondBits.erase(renderEntry);
            g_hasAnyCustomConds.store(!g_customCondBits.empty(), memory_order_release);
            if (g_otherCustomEntries.erase(renderEntry) != 0) {
                g_hasOtherCustomConds.store(!g_otherCustomEntries.empty(), memory_order_release);
            }
        }
        else {
            g_customCondBits[renderEntry] = nextBits;
            g_hasAnyCustomConds.store(true, memory_order_release);
            if (isOtherChar) {
                ensureBalloonRenderHook(balloon);
                if (g_otherCustomEntries.insert(renderEntry).second) {
                    g_hasOtherCustomConds.store(true, memory_order_release);
                }
            }
        }

        // Only rebuild the balloon when the currently displayed custom bits differ from desired.
        uint64_t shownBits = 0;
        if (readBalloonCustomBitsSafe(renderEntry, shownBits) && shownBits == nextBits) {
            return;
        }

        auto conditionMgr = getConditionMgrSafe(character);
        if (conditionMgr == 0) {
            return;
        }

        applyCustomConditionsSafe(conditionMgr, renderEntry, nextBits, isOtherChar, balloon, ownerId, localId);
    }

    void pruneStaleCustomConditions() {
        if (!g_hasAnyCustomConds.load(memory_order_acquire)) {
            return;
        }

        const DWORD nowTick = GetTickCount();
        if (g_lastCustomCondPruneTick != 0 && (nowTick - g_lastCustomCondPruneTick) < 5000u) {
            return;
        }
        g_lastCustomCondPruneTick = nowTick;

        ground::CharacterEntry liveChars[256]{};
        const int liveCount = ground::listCharacters(liveChars, 256);

        unordered_set<uintptr_t> liveEntries;
        liveEntries.reserve(static_cast<size_t>(liveCount) + 1u);
        for (int i = 0; i < liveCount; ++i) {
            if (auto re = readRenderEntrySafe(liveChars[i].character); re != 0) {
                liveEntries.insert(re);
            }
        }
        if (auto local = ground::localCharacter(); local != nullptr) {
            if (auto re = readRenderEntrySafe(local); re != 0) {
                liveEntries.insert(re);
            }
        }

        scoped_lock<mutex> _{ g_condMutex };
        for (auto it = g_customCondBits.begin(); it != g_customCondBits.end(); ) {
            if (liveEntries.count(it->first) == 0) {
                g_otherCustomEntries.erase(it->first);
                it = g_customCondBits.erase(it);
            }
            else {
                ++it;
            }
        }
        g_hasAnyCustomConds.store(!g_customCondBits.empty(), memory_order_release);
        g_hasOtherCustomConds.store(!g_otherCustomEntries.empty(), memory_order_release);
    }
}

#include <Windows.h>
#include <cstring>

#include <FunctionHook.hpp>
#include <Patch.hpp>
#include <Scan.hpp>
#include <imgui.h>

#include "GroundDrawing.hpp"
#include "Log.hpp"
#include "SelectiveNakedMode.hpp"

using namespace std;

namespace kanan {

    namespace {
        // Pleione pocket rendering & refresh functions (found by AOB so client rebuilds don't break them).
        // 700.2 x64: FUN_1802181c8 (body render), FUN_180211c9e (clothing render),
        // FUN_180213348 (clear pocket), FUN_180218c76 (rebuild pockets). Each pattern hits its
        // function once in Test\Pleione.dll (700.2).
        constexpr const char* kBodyRenderPattern =
            "55 41 57 41 56 41 54 56 57 53 48 83 EC 40 48 8D 6C 24 40 48 C7 45 F8 FE FF FF FF 4C 89 CE 44 88 C3 41 89 D4 49 89 CF E8 ? ? ? ? 41 83 FC 0D";
        constexpr const char* kClothingRenderPattern =
            "55 41 57 41 56 56 57 53 48 83 EC 68 48 8D 6C 24 60 48 C7 45 00 FE FF FF FF 4C 89 4D E0 4C 89 C3 89 D6 48 89 CF E8 ? ? ? ? 84 C0 75 12";
        // "this pocket is now empty": detaches the pocket's part and clears its built flag.
        constexpr const char* kClearPocketPattern =
            "41 57 41 56 56 57 55 53 48 83 EC 48 89 D7 48 89 CE 48 8B 05 ? ? ? ? 48 31 E0 48 89 44 24 40 E8 ? ? ? ? 48 85 C0 0F 84 ? ? ? ?";
        // Rebuilds pockets 0x0-0x10 from the equipment info the client already has.
        constexpr const char* kRebuildPocketsPattern =
            "55 41 57 41 56 56 57 53 48 83 EC 48 48 8D 6C 24 40 48 C7 45 00 FE FF FF FF 48 89 CE 31 FF 4C 8B 3D ? ? ? ? 48 8D 5D F8 4C 8D 75 F0 48 89 D9 41 FF D7";

        uintptr_t g_bodyRenderAddr{ 0 };
        uintptr_t g_clothingRenderAddr{ 0 };
        uintptr_t g_clearPocketAddr{ 0 };
        uintptr_t g_rebuildPocketsAddr{ 0 };
        bool g_addrsScanned{ false };

        void ensureSelectiveNakedAddrs() {
            if (g_addrsScanned) return;
            g_addrsScanned = true;
            g_bodyRenderAddr = scan("Pleione.dll", kBodyRenderPattern).value_or(0);
            g_clothingRenderAddr = scan("Pleione.dll", kClothingRenderPattern).value_or(0);
            g_clearPocketAddr = scan("Pleione.dll", kClearPocketPattern).value_or(0);
            g_rebuildPocketsAddr = scan("Pleione.dll", kRebuildPocketsPattern).value_or(0);
        }

        // pleione::CCharacter::equipment - the appearance object the pocket functions
        // take as `this`. 700.2 x64: CCharacter+0x2D0 (was 0x19C; e.g. `mov rcx,[rsi+0x2d0];
        // call FUN_180218c76` at 0x1801c8091), so spell the offset out rather than going through
        // the header.
        constexpr uintptr_t kAppearanceOffset = 0x2D0;

        // Pocket indices, as FUN_638e9b58's switch knows them.
        constexpr int kFirstPocket = 0;
        constexpr int kLastPocket  = 0x10;

        // Face and hair, the two the mod keeps. Both are re-applied through
        // renderEntry->vtable[3] by FUN_638e6f2e, so they survive the strip anyway.
        constexpr int kFacePocket  = 6;
        constexpr int kHairPocket  = 7;

        // Pocket 0 is not equipment. Its part is the base body/skin mesh (part 0 of the
        // character's part manager), and the client only shows or hides it through
        // renderEntry->vtable[5]: FUN_638f2116(1) creates part 0, FUN_638f2116(0)
        // removes it. Nobody calls that for us once the hooks are in, so the body has
        // to be shown explicitly (see the end of onCharacterUpdate). Its "empty" path
        // in FUN_638e99dc is vtable[5](0), i.e. hiding it, so it is never passed to the
        // clear routine.
        constexpr int kBodyPocket  = 0;

        // pleione::CCharacter's render entry (700.2 x64: +0x2C8, was 0x198).
        constexpr uintptr_t kRenderEntryOffset = 0x2C8;
        // renderEntry->owner (+8, was +4) and renderEntry->partManager (+0x10, was +8) - the two
        // fields the render entry's part manager getter (FUN_180127784) reads before use.
        constexpr uintptr_t kRenderEntryOwnerOffset = 8;
        constexpr uintptr_t kRenderEntryPartManagerOffset = 0x10;

        // pleione::CCharacter's 64-bit object id is exposed by mint::CObject::GetObjectId
        // (?GetObjectId@CObject@mint@@QEBA_KXZ, Mint.dll 0x18000c606). The client calls that
        // same export on CCharacter* itself (Pleione FUN_1801badce IsLocalCharacter:
        // `mint::CObject::GetObjectId(character)`), and its body is
        // `return **(uint64_t**)(this + 8)` — the old x86 code read entityID at CCharacter+0x04,
        // which is now a pointer at +0x08. Resolve the export instead of hard-coding the offset;
        // kObjectIdPointerOffset is only the SEH-guarded fallback if Mint.dll cannot be resolved.
        using GetObjectIdFn = uint64_t(__fastcall*)(const void* self);
        constexpr uintptr_t kObjectIdPointerOffset = 0x08;

        GetObjectIdFn resolveGetObjectId() {
            static GetObjectIdFn fn = []() -> GetObjectIdFn {
                auto mint = GetModuleHandleA("Mint.dll");
                return mint != nullptr
                    ? (GetObjectIdFn)GetProcAddress(mint, "?GetObjectId@CObject@mint@@QEBA_KXZ")
                    : nullptr;
            }();
            return fn;
        }

        // Monsters can have issues reloading, but this also affects NPCs
        // constexpr uint64_t kMonsterMask     = 0x0010F00000000000;
        // Pets tend to turn out wrong regardless, even pets with pockets
        constexpr uint64_t kPetMask         = 0x0010010000000000;

        // The refresh is a single pass over the characters that already exist when the
        // mod is toggled. Every character on screen is updated every frame, so this is
        // plenty, and characters created later are built correctly by the client anyway
        // (naked while the hooks are in place, normal once they are gone).
        constexpr uint32_t kRefreshWindowMs = 2000;

        // The pocket routines below are the player appearance pipeline. Pets, monsters
        // and NPCs get their look from their race model, and running the pocket rebuild
        // or the body rebuild on them hands them part names and colours that are not
        // theirs, which leaves them white - and it sticks. So they are left alone.
        bool isPlayerCharacter(uintptr_t character) {
            if (character == 0) {
                return false;
            }

            uint64_t id = 0;
            __try {
                auto getObjectId = resolveGetObjectId();
                if (getObjectId != nullptr) {
                    id = getObjectId(reinterpret_cast<const void*>(character));
                }
                else {
                    id = **reinterpret_cast<uint64_t* const*>(character + kObjectIdPointerOffset);
                }
            }
            __except (EXCEPTION_EXECUTE_HANDLER) {
                return false;
            }

            return /*(id & kMonsterMask) != kMonsterMask &&*/ (id & kPetMask) != kPetMask;
        }

        // 700.2 x64 calling conventions (MS x64: rcx, rdx, r8, r9, then stack):
        //  - body render (FUN_1802181c8): (appearance, pocket, partType, partBuilder, hasCustom, nameCString)
        //  - clothing render (FUN_180211c9e): (appearance, pocket, partBuilder, nameCString, extraCString)
        //  - clear pocket (FUN_180213348), rebuild (FUN_180218c76): (appearance[, pocket])
        using ClearPocket = void(__fastcall*)(void* appearance, int pocket);
        using RebuildPockets = void(__fastcall*)(void* appearance);
        using ShowBodyFn = void(__fastcall*)(void* renderEntry, int show);
        using BodyRenderFn = void(__fastcall*)(void* appearance, unsigned pocket, uint8_t partType, void* partBuilder,
            uint8_t hasCustom, void* nameCString);
        using ClothingRenderFn = void(__fastcall*)(void* appearance, unsigned pocket, void* partBuilder,
            void* nameCString, void* extraCString);

        SelectiveNakedMode* g_mod{ nullptr };
    }

    // 700.2 x64: the pocket index is the second argument (RDX) and both pocket functions are plain
    // __fastcall - the old naked stubs read [esp+4] and returned with `ret 0x14` / `ret 0x10`.
    // Skipping a pocket is just not calling the original.
    void __fastcall SelectiveNakedMode::hookedPocketRender(void* appearance, unsigned pocket, uint8_t partType,
        void* partBuilder, uint8_t hasCustom, void* nameCString)
    {
        auto self = g_mod;

        if (self == nullptr || self->m_bodyHook == nullptr) {
            return;
        }

        if (pocket != kFacePocket && pocket != kHairPocket) {
            return;
        }

        auto original = (BodyRenderFn)self->m_bodyHook->getOriginal();
        original(appearance, pocket, partType, partBuilder, hasCustom, nameCString);
    }

    void __fastcall SelectiveNakedMode::hookedClothingRender(void* appearance, unsigned pocket, void* partBuilder,
        void* nameCString, void* extraCString)
    {
        auto self = g_mod;

        if (self == nullptr || self->m_clothingHook == nullptr) {
            return;
        }

        if (pocket != kFacePocket && pocket != kHairPocket) {
            return;
        }

        auto original = (ClothingRenderFn)self->m_clothingHook->getOriginal();
        original(appearance, pocket, partBuilder, nameCString, extraCString);
    }

    SelectiveNakedMode::SelectiveNakedMode()
        : PatchMod{ "Naked Mode",
            "Keeps Face and Hair and removes all clothing.\nMay cause some entities to appear white when toggling, this can be fixed by changing maps." }
        , m_bodyHook{}
        , m_clothingHook{}
        , m_hooked{ false }
        , m_refreshMutex{}
        , m_refresh{ Refresh::None }
        , m_refreshStart{}
        , m_refreshed{}
    {
        g_mod = this;

        // 700.2: the shared CCharacter update hook is disabled (CharacterHook.cpp), so the refresh
        // is driven from onFrame with ground::listCharacters instead.
        log("[SelectiveNakedMode] Refresh runs from the frame update (character update hook unavailable in 700.2)");
    }

    // The refresh walks the characters that already exist when the mod is toggled. It used to run
    // from the shared per-character update callback; that hook is disabled in 700.2, so do the
    // same work here each frame until the refresh window closes.
    void SelectiveNakedMode::onFrame()
    {
        if (m_refresh.load(memory_order_acquire) == Refresh::None) {
            return;
        }

        ground::CharacterEntry chars[256];
        const int count = ground::listCharacters(chars, 256);

        for (int i = 0; i < count; ++i) {
            onCharacterUpdate((uintptr_t)chars[i].character);
        }

        if (auto local = ground::localCharacter(); local != nullptr) {
            onCharacterUpdate((uintptr_t)local);
        }

        // Let the refresh window expire even when no characters are around.
        onCharacterUpdate(0);
    }

    SelectiveNakedMode::~SelectiveNakedMode()
    {
        if (m_bodyHook != nullptr) {
            m_bodyHook->remove();
            m_bodyHook.reset();
        }

        if (m_clothingHook != nullptr) {
            m_clothingHook->remove();
            m_clothingHook.reset();
        }

        g_mod = nullptr;
    }

    void SelectiveNakedMode::installHook()
    {
        if (m_hooked) return;

        HMODULE hPleione = GetModuleHandleA("Pleione.dll");
        if (hPleione == nullptr) {
            log("[SelectiveNakedMode] Pleione.dll not found");
            return;
        }

        ensureSelectiveNakedAddrs();

        uintptr_t bodyRenderAddr = g_bodyRenderAddr;
        uintptr_t clothingRenderAddr = g_clothingRenderAddr;
        if (bodyRenderAddr == 0 || clothingRenderAddr == 0) {
            log("[SelectiveNakedMode] Failed to find pocket render functions (body=%p clothing=%p)",
                (void*)bodyRenderAddr, (void*)clothingRenderAddr);
            return;
        }

        // The pocket hooks are plain MinHook detours now: skipping a pocket is just not calling
        // the original (the old x86 code built its own trampolines and returned with `ret imm`).
        m_bodyHook = std::make_unique<FunctionHook>(bodyRenderAddr, (uintptr_t)&SelectiveNakedMode::hookedPocketRender);
        m_clothingHook = std::make_unique<FunctionHook>(clothingRenderAddr, (uintptr_t)&SelectiveNakedMode::hookedClothingRender);

        if (!m_bodyHook->isValid() || !m_clothingHook->isValid()) {
            log("[SelectiveNakedMode] Failed to hook the pocket render functions (body %d at %p, clothing %d at %p)",
                m_bodyHook->isValid() ? 1 : 0, (void*)bodyRenderAddr,
                m_clothingHook->isValid() ? 1 : 0, (void*)clothingRenderAddr);

            if (m_bodyHook != nullptr) {
                m_bodyHook->remove();
            }

            if (m_clothingHook != nullptr) {
                m_clothingHook->remove();
            }

            m_bodyHook.reset();
            m_clothingHook.reset();
            return;
        }

        m_hooked = true;
    }

    void SelectiveNakedMode::removeHook()
    {
        if (!m_hooked) return;

        if (m_bodyHook != nullptr) {
            m_bodyHook->remove();
            m_bodyHook.reset();
        }

        if (m_clothingHook != nullptr) {
            m_clothingHook->remove();
            m_clothingHook.reset();
        }

        m_hooked = false;
    }

    void SelectiveNakedMode::apply()
    {
        if (m_isEnabled) {
            installHook();
        }
        else {
            removeHook();
        }
    }

    // Queues the player characters that are already loaded for a strip or a rebuild,
    // once. The work is done by onCharacterUpdate, within kRefreshWindowMs.
    void SelectiveNakedMode::requestRefresh(Refresh refresh)
    {
        scoped_lock<mutex> lock{ m_refreshMutex };

        log("[SelectiveNakedMode] Refreshing loaded characters (%s)",
            refresh == Refresh::Strip ? "strip" : "rebuild");

        m_refresh.store(refresh, memory_order_release);
        m_refreshStart = static_cast<uint32_t>(GetTickCount());
        m_refreshed.clear();
    }

    // Runs once per character per frame, right after the client updated that
    // character, so the character (and its appearance object) is guaranteed to be
    // alive here. Each character is only handled once per request.
    void SelectiveNakedMode::onCharacterUpdate(uintptr_t character)
    {
        if (m_refresh.load(memory_order_acquire) == Refresh::None) {
            return;
        }

        scoped_lock<mutex> lock{ m_refreshMutex };

        const auto currentRefresh = m_refresh.load(memory_order_relaxed);
        if (currentRefresh == Refresh::None) {
            return;
        }

        // One pass only. Keeping the request pending forever meant every character that
        // ever appeared was refreshed again - including after the mod was turned off -
        // which is what let the damage accumulate the more the mod was toggled.
        if (static_cast<uint32_t>(GetTickCount()) - m_refreshStart > kRefreshWindowMs) {
            log("[SelectiveNakedMode] Refresh finished (%u character(s))",
                static_cast<unsigned>(m_refreshed.size()));

            m_refresh.store(Refresh::None, memory_order_release);
            m_refreshed.clear();
            return;
        }

        if (character == 0 || !isPlayerCharacter(character)) {
            return;
        }

        auto base = reinterpret_cast<uintptr_t>(GetModuleHandleA("Pleione.dll"));

        if (base == 0) {
            return;
        }

        if (!m_refreshed.insert(character).second) {
            return;
        }

        auto appearance = *reinterpret_cast<void**>(character + kAppearanceOffset);

        if (appearance == nullptr) {
            // The character exists but its appearance object has not been created
            // yet; put it back in the queue and try again on a later frame.
            m_refreshed.erase(character);
            return;
        }

        ensureSelectiveNakedAddrs();

        if (currentRefresh == Refresh::Strip) {
            if (g_clearPocketAddr == 0) return;
            auto clearPocket = reinterpret_cast<ClearPocket>(g_clearPocketAddr);

            for (auto pocket = kFirstPocket; pocket <= kLastPocket; ++pocket) {
                if (pocket == kBodyPocket || pocket == kFacePocket || pocket == kHairPocket) {
                    continue;
                }

                clearPocket(appearance, pocket);
            }

            // Taking the armor off is supposed to re-evaluate the body: FUN_638e99dc(1)
            // ends in FUN_638e5ad9(1), which calls FUN_638e9b58(appearance, 0) so the
            // body appears from behind the armor. That call is hooked and therefore
            // skipped, which leaves the character with no body. Do what the render
            // entry's own initialisation does (FUN_638f353c) and show part 0:
            // renderEntry->vtable[5](1) == FUN_638f2116(1).
            auto renderEntry = *reinterpret_cast<void**>(character + kRenderEntryOffset);

            if (renderEntry != nullptr) {
                // The body-show routine dereferences the render entry's owner (+8 in 700.2, was
                // +4) and its part manager (+0x10 in 700.2, was +8) without checking them.
                auto owner = *reinterpret_cast<void**>(reinterpret_cast<uintptr_t>(renderEntry) + kRenderEntryOwnerOffset);
                auto partManager = *reinterpret_cast<void**>(reinterpret_cast<uintptr_t>(renderEntry) + kRenderEntryPartManagerOffset);

                if (owner != nullptr && partManager != nullptr) {
                    auto vtable = *reinterpret_cast<uintptr_t**>(renderEntry);
                    auto showBody = reinterpret_cast<ShowBodyFn>(vtable[5]);

                    showBody(renderEntry, 1);
                }
            }
        }
        else {
            if (g_rebuildPocketsAddr == 0) return;
            auto rebuildPockets = reinterpret_cast<RebuildPockets>(g_rebuildPocketsAddr);

            rebuildPockets(appearance);
        }
    }

    void SelectiveNakedMode::onPatchUI()
    {
        if (ImGui::Checkbox(m_patchName.c_str(), &m_isEnabled)) {
            apply();

            // Strip the characters that are already built (the hooks only stop new
            // builds). When turning the mod off the hooks are gone by now, so the
            // rebuild goes through.
            requestRefresh(m_isEnabled ? Refresh::Strip : Refresh::Rebuild);
        }

        if (!m_tooltip.empty() && ImGui::IsItemHovered()) {
            ImGui::SetTooltip(m_tooltip.c_str());
        }
    }

    void SelectiveNakedMode::onConfigLoad(const Config& cfg)
    {
        m_isEnabled = cfg.get<bool>(m_configName).value_or(false);

        if (m_isEnabled) {
            apply();
            requestRefresh(Refresh::Strip);
        }
    }

    void SelectiveNakedMode::onConfigSave(Config& cfg)
    {
        cfg.set<bool>(m_configName, m_isEnabled);
    }

}

#include <Windows.h>
#include <cstring>

#include <FunctionHook.hpp>
#include <Patch.hpp>
#include <Scan.hpp>
#include <imgui.h>

#include "CharacterHook.hpp"
#include "Log.hpp"
#include "SelectiveNakedMode.hpp"

using namespace std;

namespace kanan {

    static uintptr_t g_trampolineAddr{ 0 };
    static uintptr_t g_clothingTrampolineAddr{ 0 };

    namespace {
        // Pleione pocket rendering & refresh functions (found by AOB so client rebuilds don't break them).
        // 605.0: EH frame 60h, ecx spilled to [ebp-10h] instead of ebx, pocket record is [eax+ecx].
        constexpr const char* kBodyRenderPattern =
            "6A ? B8 ? ? ? ? E8 ? ? ? ? 89 4D ? 8B 45 08 FF 75 08 6B C0 2C 33 DB 89 5D ? 8D 3C 08 E8";
        constexpr const char* kClothingRenderPattern =
            "6A ? B8 ? ? ? ? E8 ? ? ? ? 8B D9 89 5D ? 83 65 ? 00 FF 75 08 C7 45 ? 01 00 00 00";
        // "this pocket is now empty": detaches the pocket's part and clears its built flag.
        constexpr const char* kClearPocketPattern =
            "55 8B EC 51 53 56 57 8B D9 E8 ? ? ? ? 8B F0 85 F6 0F 84 ? ? ? ? 8B 7D ? 83 FF 07";
        // Rebuilds pockets 0x0-0x10 from the equipment info the client already has.
        constexpr const char* kRebuildPocketsPattern =
            "6A ? B8 ? ? ? ? E8 ? ? ? ? 8B D9 8B 35 ? ? ? ? 33 FF 51 8B CC 89 65 ? FF D6 83 65 ? 00 51 8B CC 89 65 ? FF D6";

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
        // take as `this`. CCharacter.hpp labels this 0x19c, but the header's padding
        // actually puts the member at 0x1a0, and the client code uses 0x19c (see
        // FUN_63928664, which passes [this+0x19c] to FUN_638e5f70), so spell the
        // offset out rather than going through the header.
        constexpr uintptr_t kAppearanceOffset = 0x19C;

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

        // pleione::CCharacter's render entry, see FUN_63928664 which reads it as well.
        constexpr uintptr_t kRenderEntryOffset = 0x198;

        // CCharacter::entityID (a pointer to the id), used to keep the refresh away from
        // anything that is not a player character.
        constexpr uintptr_t kEntityIdOffset = 0x4;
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
            return true;
            __try {
                auto entityId = *reinterpret_cast<uintptr_t*>(character + kEntityIdOffset);

                if (entityId == 0) {
                    return false;
                }

                auto id = *reinterpret_cast<uint64_t*>(entityId);

                return /*(id & kMonsterMask) != kMonsterMask &&*/ (id & kPetMask) != kPetMask;
            }
            __except (EXCEPTION_EXECUTE_HANDLER) {
                return false;
            }
        }

        using ClearPocket = void(__thiscall*)(void* appearance, int pocket);
        using RebuildPockets = void(__thiscall*)(void* appearance);
    }

    static __declspec(naked) void hookedPocketRender()
    {
        __asm
        {
            mov     eax, [esp + 4]
            cmp     eax, 6
            je      call_original
            cmp     eax, 7
            je      call_original
            ret 0x14

        call_original:
            mov     eax, g_trampolineAddr
            jmp     eax
        }
    }

    static __declspec(naked) void hookedClothingRender()
    {
        __asm
        {
            mov     eax, [esp + 4]
            cmp     eax, 6
            je      call_original
            cmp     eax, 7
            je      call_original
            ret 0x10

        call_original:
            mov     eax, g_clothingTrampolineAddr
            jmp     eax
        }
    }

    SelectiveNakedMode::SelectiveNakedMode()
        : PatchMod{ "Naked Mode",
            "Keeps Face and Hair and removes all clothing.\nMay cause some entities to appear white when toggling, this can be fixed by changing maps." }
        , m_hookPatch{}
        , m_clothingHookPatch{}
        , m_hooked{ false }
        , m_refreshMutex{}
        , m_refresh{ Refresh::None }
        , m_refreshStart{}
        , m_refreshed{}
    {
        // The refresh below needs a character pointer that is known to be valid, which
        // is exactly what this hook gives every frame. Without it, enabling the mod
        // needs a map change to take effect.
        if (!addCharacterUpdateCallback([this](uintptr_t character) { onCharacterUpdate(character); })) {
            log("[SelectiveNakedMode] Failed to hook the character update - toggling will need a map change");
        }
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

        const size_t trampolineSize = 32;

        void* trampoline = VirtualAlloc(nullptr, trampolineSize,
            MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE);

        if (!trampoline) {
            log("[SelectiveNakedMode] Failed to allocate body trampoline memory");
            return;
        }

        uint8_t* t = reinterpret_cast<uint8_t*>(trampoline);
        memcpy(t, reinterpret_cast<void*>(bodyRenderAddr), 7);

        intptr_t relJump = (intptr_t)(bodyRenderAddr + 7) - ((intptr_t)trampoline + 12);
        t[7] = 0xE9;
        *(int32_t*)(t + 8) = (int32_t)relJump;

        g_trampolineAddr = reinterpret_cast<uintptr_t>(trampoline);

        m_hookPatch.address = bodyRenderAddr;
        m_hookPatch.bytes = {
            0xE9,
            (uint8_t)(((uintptr_t)&hookedPocketRender - (bodyRenderAddr + 5)) & 0xFF),
            (uint8_t)(((uintptr_t)&hookedPocketRender - (bodyRenderAddr + 5)) >> 8) & 0xFF,
            (uint8_t)(((uintptr_t)&hookedPocketRender - (bodyRenderAddr + 5)) >> 16) & 0xFF,
            (uint8_t)(((uintptr_t)&hookedPocketRender - (bodyRenderAddr + 5)) >> 24) & 0xFF,
            0x90, 0x90
        };

        if (!patch(m_hookPatch)) {
            log("[SelectiveNakedMode] patch() FAILED at %p — hook NOT installed", (void*)bodyRenderAddr);
            VirtualFree(trampoline, 0, MEM_RELEASE);
            g_trampolineAddr = 0;
            return;
        }

        void* clothingTrampoline = VirtualAlloc(nullptr, trampolineSize,
            MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE);

        if (!clothingTrampoline) {
            log("[SelectiveNakedMode] Failed to allocate clothing trampoline memory");
            undoPatch(m_hookPatch);
            VirtualFree(trampoline, 0, MEM_RELEASE);
            g_trampolineAddr = 0;
            return;
        }

        uint8_t* ct = reinterpret_cast<uint8_t*>(clothingTrampoline);
        memcpy(ct, reinterpret_cast<void*>(clothingRenderAddr), 7);

        intptr_t clothingRelJump = (intptr_t)(clothingRenderAddr + 7) - ((intptr_t)clothingTrampoline + 12);
        ct[7] = 0xE9;
        *(int32_t*)(ct + 8) = (int32_t)clothingRelJump;

        g_clothingTrampolineAddr = reinterpret_cast<uintptr_t>(clothingTrampoline);

        m_clothingHookPatch.address = clothingRenderAddr;
        m_clothingHookPatch.bytes = {
            0xE9,
            (uint8_t)(((uintptr_t)&hookedClothingRender - (clothingRenderAddr + 5)) & 0xFF),
            (uint8_t)(((uintptr_t)&hookedClothingRender - (clothingRenderAddr + 5)) >> 8) & 0xFF,
            (uint8_t)(((uintptr_t)&hookedClothingRender - (clothingRenderAddr + 5)) >> 16) & 0xFF,
            (uint8_t)(((uintptr_t)&hookedClothingRender - (clothingRenderAddr + 5)) >> 24) & 0xFF,
            0x90, 0x90
        };

        if (!patch(m_clothingHookPatch)) {
            log("[SelectiveNakedMode] patch() FAILED at %p — clothing hook NOT installed", (void*)clothingRenderAddr);
            undoPatch(m_hookPatch);
            VirtualFree(trampoline, 0, MEM_RELEASE);
            VirtualFree(clothingTrampoline, 0, MEM_RELEASE);
            g_trampolineAddr = 0;
            g_clothingTrampolineAddr = 0;
            return;
        }

        m_hooked = true;
    }

    void SelectiveNakedMode::removeHook()
    {
        if (!m_hooked) return;

        undoPatch(m_hookPatch);
        undoPatch(m_clothingHookPatch);

        if (g_trampolineAddr) {
            VirtualFree(reinterpret_cast<LPVOID>(g_trampolineAddr), 0, MEM_RELEASE);
            g_trampolineAddr = 0;
        }

        if (g_clothingTrampolineAddr) {
            VirtualFree(reinterpret_cast<LPVOID>(g_clothingTrampolineAddr), 0, MEM_RELEASE);
            g_clothingTrampolineAddr = 0;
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
                // FUN_638f2116 dereferences the render entry's owner (+0x4) and its part
                // manager (+0x8) without checking them, which is what FUN_638bbf25 does
                // before every other caller.
                auto owner = *reinterpret_cast<void**>(reinterpret_cast<uintptr_t>(renderEntry) + 4);
                auto partManager = *reinterpret_cast<void**>(reinterpret_cast<uintptr_t>(renderEntry) + 8);

                if (owner != nullptr && partManager != nullptr) {
                    auto vtable = *reinterpret_cast<uintptr_t**>(renderEntry);
                    auto showBody = reinterpret_cast<void(__thiscall*)(void*, char)>(vtable[5]);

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

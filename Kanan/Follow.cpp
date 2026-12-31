#include <cmath>
#include <cstdint>
#include <memory>

#include <Windows.h>
#include <imgui.h>

#include <FunctionHook.hpp>
#include <Scan.hpp>

#include "CharacterHook.hpp"
#include "CharacterMenu.hpp"
#include "MenuLocalization.hpp"
#include "Follow.hpp"
#include "Log.hpp"

using namespace std;

namespace kanan {
    namespace {
        // Character menu item ids. The Follow entry goes right before Add Friend: the standing
        // menu emits Exchange (0x69) and Add Friend (0x6a) back to back, so that is right below
        // Exchange. While riding, Pleione's riding filter (CCharacter::GetAvailableActionTo ->
        // its per-id whitelist) drops Exchange, Attack with Pet, Duel and Pet Battle but keeps
        // Add Friend and Copy Name, so the entry still lands between the same neighbours.
        constexpr uint32_t addFriendId = 0x6a;
        constexpr uint32_t copyNameId = 0x6d;
        // PLI item id that Pleione never emits, labels or dispatches (free in all three switches;
        // 0x83/0x84 are still empty cases in the 700.2 dispatcher and label filler).
        constexpr uint32_t followId = 0x83;

        // CCharacterPopUp: the object id of the character that was right-clicked. 700.2 x64: one
        // uint64 at +0x1D8 (old x86: lo dword +0x158, hi dword +0x15C).
        constexpr uintptr_t popupTargetId = 0x1D8;

        // CCharacter vtable slots (700.2 x64, vtable 0x18089E538; indices unchanged from 606.1,
        // slots are 8 bytes now):
        //   115 = 0x398 -> GetRegion (FUN_1801BAD18)
        //   117 = 0x3A8 -> GetPosition (FUN_1801BAD5C)
        //   120 = 0x3C0 -> IsLocalCharacter (FUN_1801BADC2, "has a controlling id")
        //   121 = 0x3C8 -> true IsLocalCharacter (FUN_1801BADCE)
        constexpr size_t vtblGetRegion = 0x398 / 8;
        constexpr size_t vtblGetPosition = 0x3A8 / 8;
        constexpr size_t vtblIsLocalCharacter = 0x3C0 / 8;

        // How close to the target to stop, and how often to re-check the follow (the game's own
        // Exchange approach loop ticks every ~200 ms).
        constexpr float stopDistance = 150.0f;
        // After arriving, the measured distance hovers around stopDistance: don't start walking
        // again until the target is clearly farther than that (otherwise every tick restarts the
        // walk animation, which other players see as the follower twitching in place).
        constexpr float stopHysteresis = 25.0f;
        // Re-issue only when the spot we aim for moved this far (the target moved) or this long
        // has passed since the last issue.
        constexpr float goalDrift = 20.0f;
        constexpr uint64_t sameGoalIntervalMs = 800;
        constexpr uint64_t stepIntervalMs = 200;

        // Cursor click handler (x, z, mode, flag): every user click-to-move goes through it
        // (Pleione FUN_18009CB38, size 269; __fastcall: self RCX, x XMM1, z XMM2, mode R9D, flag
        // [rsp+0x20]). The walk-to-click function below it is detoured by the game itself at
        // runtime, so this is the one to hook.
        constexpr auto clickHandlerPattern =
            "56 57 53 48 83 EC 50 0F 29 7C 24 40 0F 29 74 24 30 44 89 CF 0F 28 F2 0F 28 F9 "
            "48 89 CE 66 C7 81 D1 00 00 00 00 00 C7 81 DC 00 00 00 00 00 00 00 E8 ? ? ? ? "
            "48 85 C0 74 ? 48 89 C3 48 8B 88 E0 00 00 00 BA 53 00 00 00 FF 15 ? ? ? ? 84 C0 "
            "0F 85 ? ? ? ?";

        // The body of the walk-to-click function (Pleione FUN_18009BA54, size 813): its first 5
        // bytes may be a jmp installed by the game at runtime, so anchor to the body at +0x47 and
        // step back.
        constexpr auto clickBodyPattern =
            "0F 28 F2 0F 28 F9 48 89 CF E8 ? ? ? ? 48 85 C0 0F 84 ? ? ? ? 48 8B 88 B0 00 00 00 "
            "48 89 C6 FF 15 ? ? ? ? 84 C0";
        // Within that function, the call to the walk command (CCharacter -> move to x, z): the
        // match is at funcStart + 0x47, the call (`E8 rel32` to FUN_180203B44) at funcStart + 0x89,
        // i.e. match + 0x42.
        constexpr uintptr_t clickBodyMatchOffset = 0x47;
        constexpr uintptr_t clickBodyMoveCallOffset = 0x42;

        // Object id (uint64) -> CCharacter*: FUN_1801B64E4 (Pleione, size 89; __fastcall(world in
        // RCX, id in RDX), hash map at world+0x48). 518 callers.
        constexpr auto resolvePattern =
            "56 48 83 EC 40 48 8B 05 ? ? ? ? 48 31 E0 48 89 44 24 38 4C 8D 44 24 30 49 89 10 "
            "48 83 C1 48 48 8D 74 24 28 48 89 F2 E8 ? ? ? ? 48 8B 06 48 85 C0 74 ? 48 8B 40 10 "
            "EB ? 31 C0 48 8B 4C 24 38";

        // Local player getter (Pleione FUN_18009471E, size 16): mov rdx,[rcx+0x18]; mov rcx,
        // [rip+disp]; jmp 0x1801B64E4. The global it loads (0x180D300F0 = CFactory singleton block)
        // is at hit + 11 + *(int32_t*)(hit + 7). The trailing `55 41 57 ...` is the next function's
        // prologue, kept in the pattern because the bare 16 bytes also match 0x18009440E.
        constexpr auto localCharPattern =
            "48 8B 51 18 48 8B 0D ? ? ? ? E9 ? ? ? ? 55 41 57 41 56 56 57 53 48 81 EC A8 00 00 00";

        using ResolveFn = void* (__fastcall*)(void* world, uint64_t id);
        using MoveFn = void (__fastcall*)(void* character, float x, float z, int run, int a5, int a6);
        using GetPosFn = void (__fastcall*)(void* character, float* out);
        using CatchBoolFn = bool (__fastcall*)(void* character);
        using CatchIntFn = int (__fastcall*)(void* character);

        // x64: self RCX, x XMM1, z XMM2, mode R9D, flag [rsp+0x20].
        using ClickHandlerFn = void (__fastcall*)(void* self, float x, float z, int mode, int flag);

        Follow* g_mod = nullptr;

        ResolveFn g_resolve = nullptr;
        MoveFn g_move = nullptr;
        // Address of the global that holds the CWorld singleton pointer.
        uintptr_t g_worldSlot = 0;

        bool isLocalCharacter(void* character) {
            auto vtbl = *(void***)character;
            return ((CatchBoolFn)vtbl[vtblIsLocalCharacter])(character);
        }

        bool isLocalCharacterSafe(void* character) {
            __try {
                return isLocalCharacter(character);
            }
            __except (EXCEPTION_EXECUTE_HANDLER) {
                return false;
            }
        }

        void getPosition(void* character, float* out4) {
            auto vtbl = *(void***)character;
            ((GetPosFn)vtbl[vtblGetPosition])(character, out4);
        }

        int getRegion(void* character) {
            auto vtbl = *(void***)character;
            return ((CatchIntFn)vtbl[vtblGetRegion])(character);
        }

        enum StepResult {
            stepNone,   // close enough, nothing to do
            stepMoved,  // issued a walk towards the target
            stepLost,   // target gone or unreachable
        };

        // Where we last asked the game to walk to (game thread only).
        float g_lastGoalX = 0.0f;
        float g_lastGoalZ = 0.0f;
        bool g_hasGoal = false;
        uint64_t g_lastIssueTick = 0;

        StepResult stepFollow(void* character, uint32_t idLow, uint32_t idHigh, uint64_t now) {
            __try {
                if (g_resolve == nullptr || g_move == nullptr || g_worldSlot == 0) {
                    return stepLost;
                }

                void* world = *(void**)g_worldSlot;

                if (world == nullptr) {
                    return stepLost;
                }

                const uint64_t targetId = ((uint64_t)idHigh << 32) | (uint64_t)idLow;
                void* target = g_resolve(world, targetId);

                if (target == nullptr || target == character) {
                    return stepLost;
                }

                if (getRegion(character) != getRegion(target)) {
                    return stepLost;
                }

                float me[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
                float them[4] = { 0.0f, 0.0f, 0.0f, 0.0f };

                getPosition(character, me);
                getPosition(target, them);

                const float dx = them[0] - me[0];
                const float dz = them[2] - me[2];
                const float dist = sqrtf(dx * dx + dz * dz);

                if (!(dist > stopDistance + stopHysteresis) || dist <= 0.0f) {
                    g_hasGoal = false;
                    return stepNone;
                }

                // Walk to the point stopDistance short of the target, on the line from us to them.
                const float k = (dist - stopDistance) / dist;
                const float goalX = me[0] + dx * k;
                const float goalZ = me[2] + dz * k;

                // Already walking to (about) that spot and the target hasn't moved since: leave the
                // walk alone. Re-issuing the move restarts the walk animation and tells the other
                // clients the character started moving again.
                if (g_hasGoal &&
                    fabsf(goalX - g_lastGoalX) < goalDrift &&
                    fabsf(goalZ - g_lastGoalZ) < goalDrift &&
                    now - g_lastIssueTick < sameGoalIntervalMs) {
                    return stepNone;
                }

                g_move(character, goalX, goalZ, 1, 0, 1);
                g_lastGoalX = goalX;
                g_lastGoalZ = goalZ;
                g_hasGoal = true;
                g_lastIssueTick = now;
                return stepMoved;
            }
            __except (EXCEPTION_EXECUTE_HANDLER) {
                return stepLost;
            }
        }
    }

    Follow::Follow() {
        g_mod = this;

        if (auto addr = scan("Pleione.dll", localCharPattern)) {
            // mov rcx, [rip+disp32] at hit+4; disp at hit+7; next instruction at hit+11.
            g_worldSlot = *addr + 11 + *(int32_t*)(*addr + 7);
        }

        if (auto addr = scan("Pleione.dll", resolvePattern)) {
            g_resolve = (ResolveFn)*addr;
        }

        if (auto addr = scan("Pleione.dll", clickHandlerPattern)) {
            m_clickHook = make_unique<FunctionHook>(*addr, (uintptr_t)&Follow::clickMove);
        }

        if (auto body = scan("Pleione.dll", clickBodyPattern)) {
            // The match is at funcStart + 0x47; the move call (`E8 rel32`) is at funcStart + 0x89,
            // i.e. match + 0x42.
            auto call = *body + clickBodyMoveCallOffset;

            if (*(uint8_t*)call == 0xE8) {
                g_move = (MoveFn)(call + 5 + *(int32_t*)(call + 1));
            }
        }

        // The Follow entry goes in through the shared character-menu hooks (CharacterMenu).
        addCharacterMenuBuildCallback(&Follow::menuBuildCallback);
        addCharacterMenuDispatchCallback(&Follow::dispatchCallback);

        if (isAvailable()) {
            addCharacterUpdateCallback([](uintptr_t character) {
                if (g_mod != nullptr) {
                    g_mod->onCharacterUpdate(character);
                }
            });
        }

        log("[Follow] menu %s, click %s, move %s, resolve %s, world %s",
            characterMenuAvailable() ? "hooked" : "missing",
            m_clickHook && m_clickHook->isValid() ? "hooked" : "missing",
            g_move != nullptr ? "found" : "missing",
            g_resolve != nullptr ? "found" : "missing",
            g_worldSlot != 0 ? "found" : "missing");
    }

    Follow::~Follow() {
        m_following.store(false, std::memory_order_relaxed);

        if (m_clickHook != nullptr) {
            m_clickHook->remove();
        }

        g_mod = nullptr;
    }

    bool Follow::isAvailable() const {
        return characterMenuAvailable() &&
            m_clickHook != nullptr && m_clickHook->isValid() &&
            g_move != nullptr && g_resolve != nullptr && g_worldSlot != 0;
    }

    void Follow::startFollowing(uint32_t idLow, uint32_t idHigh) {
        m_targetLow.store(idLow, std::memory_order_relaxed);
        m_targetHigh.store(idHigh, std::memory_order_relaxed);
        m_lastStepTick.store(0, std::memory_order_relaxed);
        g_hasGoal = false;
        g_lastIssueTick = 0;
        m_following.store(true, std::memory_order_relaxed);

        log("[Follow] Following %08X%08X", idHigh, idLow);
    }

    void Follow::stopFollowing(const char* reason) {
        if (m_following.exchange(false)) {
            log("[Follow] Follow stopped (%s)", reason != nullptr ? reason : "");
        }
    }

    void Follow::onCharacterUpdate(uintptr_t character) {
        if (!m_following.load(std::memory_order_acquire)) {
            return;
        }

        auto ch = (void*)character;

        if (!isLocalCharacterSafe(ch)) {
            return;
        }

        const auto now = GetTickCount64();

        if (now - m_lastStepTick.load(std::memory_order_relaxed) < stepIntervalMs) {
            return;
        }

        m_lastStepTick.store(now, std::memory_order_relaxed);

        const auto result = stepFollow(ch, m_targetLow.load(std::memory_order_relaxed),
            m_targetHigh.load(std::memory_order_relaxed), now);

        if (result == stepLost) {
            stopFollowing("target gone");
        }
    }

    void Follow::addMenuItem(void* list) {
        if (list == nullptr) {
            return;
        }

        auto* head = (CharacterMenuItem*)list;
        CharacterMenuItem* addFriend = nullptr;
        CharacterMenuItem* copyName = nullptr;

        for (auto* n = head->next; n != head; n = n->next) {
            if (n->id == followId) {
                return;
            }

            if (n->id == addFriendId) {
                addFriend = n;
            }
            else if (n->id == copyNameId) {
                copyName = n;
            }
        }

        // Only the character menu has Add Friend (or, failing that, Copy Name) in it. Add Friend
        // is emitted for every player target and survives the riding filter; Copy Name is the
        // fallback for the variants that lack it (e.g. the local character is on a pet).
        CharacterMenuItem* anchor = addFriend != nullptr ? addFriend : copyName;

        if (anchor == nullptr) {
            return;
        }

        characterMenuInsertItem(list, followId, L"Follow", anchor);
    }

    void Follow::menuBuildCallback(void* list) {
        if (g_mod != nullptr && g_mod->m_enabled.load(std::memory_order_relaxed)) {
            __try {
                g_mod->addMenuItem(list);
            }
            __except (EXCEPTION_EXECUTE_HANDLER) {
            }
        }
    }

    bool Follow::dispatchCallback(void* popup, uint32_t id) {
        if (g_mod == nullptr || id != followId || !g_mod->m_enabled.load(std::memory_order_relaxed)) {
            return false;
        }

        __try {
            const auto targetId = *(uint64_t*)((uint8_t*)popup + popupTargetId);
            const auto low = (uint32_t)targetId;
            const auto high = (uint32_t)(targetId >> 32);
            g_mod->startFollowing(low, high);
        }
        __except (EXCEPTION_EXECUTE_HANDLER) {
        }

        return true;
    }

    // x64 hook: self RCX, x XMM1, z XMM2, mode R9D, flag [rsp+0x20].
    void __fastcall Follow::clickMove(void* self, float x, float z, int mode, int flag) {
        if (g_mod == nullptr || g_mod->m_clickHook == nullptr) {
            return;
        }

        g_mod->stopFollowing("moved");

        auto original = (ClickHandlerFn)g_mod->m_clickHook->getOriginal();
        original(self, x, z, mode, flag);
    }

    void Follow::onPatchUI() {
        if (!isAvailable()) {
            return;
        }

        bool enabled = m_enabled.load(std::memory_order_relaxed);

        if (drawModToggleCheckbox("Follow Player", enabled)) {
            m_enabled.store(enabled, std::memory_order_relaxed);

            if (!enabled) {
                stopFollowing("disabled");
            }
        }
    }

    void Follow::onConfigLoad(const Config& cfg) {
        m_enabled.store(cfg.get<bool>("FollowPlayer.Enabled").value_or(true), std::memory_order_relaxed);
    }

    void Follow::onConfigSave(Config& cfg) {
        cfg.set<bool>("FollowPlayer.Enabled", m_enabled.load(std::memory_order_relaxed));
    }
}

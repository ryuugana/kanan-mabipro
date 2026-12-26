#include <cmath>
#include <cstdint>
#include <memory>

#include <Windows.h>
#include <imgui.h>

#include <FunctionHook.hpp>
#include <Scan.hpp>

#include "CharacterHook.hpp"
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
        // PLI item id that Pleione never emits, labels or dispatches (free in all three switches).
        constexpr uint32_t followId = 0x83;

        // CCharacterPopUp fields: the object id of the character that was right-clicked (uint64).
        constexpr uintptr_t popupTargetLow = 0x158;
        constexpr uintptr_t popupTargetHigh = 0x15C;

        // CCharacter vtable slots.
        constexpr size_t vtblGetPosition = 0x1FC / 4;
        constexpr size_t vtblIsLocalCharacter = 0x208 / 4;
        constexpr size_t vtblGetRegion = 500 / 4;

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

        // One node of the popup's menu list: a std::list node (0x14 bytes) holding the shared
        // menu description { flags(4), label(4), id(4) }. The label is an esl::CStringT<wchar_t>.
        struct MenuNode {
            MenuNode* next;
            MenuNode* prev;
            uint32_t flags;
            uint32_t label;
            uint32_t id;
        };

        struct MenuDesc {
            uint32_t flags;
            uint32_t label;
            uint32_t id;
        };

        // Pleione 603.1 signatures (byte patched against the 603.1 Pleione.dll).
        // pleione::CCharacterPopUp window build -> the list item -> button builder: takes the
        // menu description list (arg 4) and turns it into the popup's buttons.
        constexpr auto menuBuildPattern =
            "6A 38 B8 ? ? ? ? E8 ? ? ? ? 8B F1 8D 4D BC FF 15 ? ? ? ? 8B 0D ? ? ? ? 68 10 00 00 80 "
            "E8 ? ? ? ? 85 C0 74 07 8B 10 8B C8 FF 52 04 8B 55 14 8B 0A 33 C0";
        // pleione::CCharacterPopUp command dispatcher (this, item id): switch on the id.
        constexpr auto dispatchPattern =
            "8B 44 24 04 83 F8 7E 0F 87 ? ? ? ? 0F 84 ? ? ? ? 83 F8 71 0F 87 ? ? ? ? 0F 84 ? ? ? ? "
            "83 F8 6A 0F 87 ? ? ? ? 0F 84 ? ? ? ? 48 74 7A 83 E8 63";
        // Cursor click handler (x, z, mode, flag): every user click-to-move goes through it. The
        // function below it (6386e604) is detoured by the game itself at runtime, so this is the
        // one to hook.
        constexpr auto clickHandlerPattern =
            "56 57 8B F9 E8 ? ? ? ? 8B F0 85 F6 74 36 8B 8E A4 00 00 00 6A 53 FF 15 ? ? ? ? 84 C0 "
            "0F 85 ? ? ? ? 8B 8E 90 00 00 00 68 03 5A 00 00 FF 15 ? ? ? ? 84 C0 74 0B 6A 00 6A 00 8B "
            "CE E8 ? ? ? ? 6A 01 8B CF E8 ? ? ? ?";
        // The body (from +0xC) of the walk-to-click function 6386e604: its first 5 bytes are a jmp
        // installed by the game, so anchor to the body and step back 0xC.
        constexpr auto clickBodyPattern =
            "89 4D E8 E8 ? ? ? ? 8B F0 89 75 E4 85 F6 0F 84 ? ? ? ? 8B 8E 8C 00 00 00 FF 15 ? ? ? ? "
            "84 C0 74 22";
        // Within that function, the call to the walk command (CCharacter -> move to x, z).
        constexpr uintptr_t clickBodyMoveCallOffset = 0x49 - 0xC;
        // Object id (lo, hi) -> CCharacter* (this = CWorld singleton).
        constexpr auto resolvePattern =
            "55 8B EC 51 8D 45 08 50 8D 45 FC 50 83 C1 24 E8 ? ? ? ? 8B 45 FC 85 C0 74 05 8B 40 10 EB "
            "02 33 C0 C9 C2 08 00";
        // Copies a menu description into a fresh 0x14-byte list node. (The E8 displacement picks
        // this copy over an identical-looking one that copies a different description type.)
        constexpr auto allocNodePattern =
            "6A 08 B8 ? ? ? ? E8 ? ? ? ? 6A 14 E8 ? ? ? ? FF 75 08 83 65 FC 00 8B F0 8D 46 08 50 89 75 "
            "EC E8 C0 FF FF FF";
        // Local player getter; it loads the world singleton from a global at +8 (relocated imm32).
        constexpr auto localCharPattern =
            "FF 71 14 8B 41 10 8B 0D ? ? ? ? 50 E8 ? ? ? ? C3";

        using StringCtorFn = void* (__thiscall*)(void* self, const wchar_t* text);
        using StringDtorFn = void (__thiscall*)(void* self);
        using AllocNodeFn = void* (__stdcall*)(void* desc);
        using ResolveFn = void* (__thiscall*)(void* world, uint32_t lo, uint32_t hi);
        using MoveFn = void (__thiscall*)(void* character, float x, float z, int run, int a5, int a6);
        using GetPosFn = void (__thiscall*)(void* character, float* out);
        using CatchBoolFn = bool (__thiscall*)(void* character);
        using CatchIntFn = int (__thiscall*)(void* character);

        using MenuBuildFn = bool (__fastcall*)(void* view, void* edx, void* window, int x, int w,
                                               void* list, int a5, int a6, int a7);
        using DispatchFn = void (__fastcall*)(void* popup, void* edx, uint32_t id);
        using ClickHandlerFn = void (__fastcall*)(void* self, void* edx, float x, float z, int mode, int flag);

        Follow* g_mod = nullptr;

        StringCtorFn g_stringCtor = nullptr;
        StringDtorFn g_stringDtor = nullptr;
        AllocNodeFn g_allocNode = nullptr;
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

                void* target = g_resolve(world, idLow, idHigh);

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

        if (auto esl = GetModuleHandleA("ESL.dll")) {
            g_stringCtor = (StringCtorFn)GetProcAddress(esl,
                "??0?$CStringT@_WVunicode_string_trait@esl@@Vunicode_string_implement@2@@esl@@QAE@PB_W@Z");
            g_stringDtor = (StringDtorFn)GetProcAddress(esl,
                "??1?$CStringT@_WVunicode_string_trait@esl@@Vunicode_string_implement@2@@esl@@QAE@XZ");
        }

        if (auto addr = scan("Pleione.dll", localCharPattern)) {
            g_worldSlot = *(uint32_t*)(*addr + 8);
        }

        if (auto addr = scan("Pleione.dll", resolvePattern)) {
            g_resolve = (ResolveFn)*addr;
        }

        if (auto addr = scan("Pleione.dll", allocNodePattern)) {
            g_allocNode = (AllocNodeFn)*addr;
        }

        if (auto addr = scan("Pleione.dll", clickHandlerPattern)) {
            m_clickHook = make_unique<FunctionHook>(*addr, (uintptr_t)&Follow::clickMove);
        }

        if (auto body = scan("Pleione.dll", clickBodyPattern)) {
            auto call = (*body - 0xC) + (clickBodyMoveCallOffset + 0xC);

            if (*(uint8_t*)call == 0xE8) {
                g_move = (MoveFn)(call + 5 + *(int32_t*)(call + 1));
            }
        }

        if (auto addr = scan("Pleione.dll", menuBuildPattern)) {
            m_menuHook = make_unique<FunctionHook>(*addr, (uintptr_t)&Follow::menuBuild);
        }

        if (auto addr = scan("Pleione.dll", dispatchPattern)) {
            m_dispatchHook = make_unique<FunctionHook>(*addr, (uintptr_t)&Follow::dispatch);
        }

        if (isAvailable()) {
            addCharacterUpdateCallback([](uintptr_t character) {
                if (g_mod != nullptr) {
                    g_mod->onCharacterUpdate(character);
                }
            });
        }

        log("[Follow] menu %s, dispatch %s, click %s, move %s, alloc %s, resolve %s, world %s, text %s",
            m_menuHook && m_menuHook->isValid() ? "hooked" : "missing",
            m_dispatchHook && m_dispatchHook->isValid() ? "hooked" : "missing",
            m_clickHook && m_clickHook->isValid() ? "hooked" : "missing",
            g_move != nullptr ? "found" : "missing",
            g_allocNode != nullptr ? "found" : "missing",
            g_resolve != nullptr ? "found" : "missing",
            g_worldSlot != 0 ? "found" : "missing",
            g_stringCtor != nullptr ? "found" : "missing");
    }

    Follow::~Follow() {
        m_following.store(false, std::memory_order_relaxed);

        for (auto hook : { &m_clickHook, &m_dispatchHook, &m_menuHook }) {
            if (*hook != nullptr) {
                (*hook)->remove();
            }
        }

        g_mod = nullptr;
    }

    bool Follow::isAvailable() const {
        return m_menuHook != nullptr && m_menuHook->isValid() &&
            m_dispatchHook != nullptr && m_dispatchHook->isValid() &&
            m_clickHook != nullptr && m_clickHook->isValid() &&
            g_move != nullptr && g_allocNode != nullptr && g_resolve != nullptr &&
            g_stringCtor != nullptr && g_worldSlot != 0;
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
        if (list == nullptr || g_stringCtor == nullptr || g_allocNode == nullptr) {
            return;
        }

        auto* head = (MenuNode*)list;
        MenuNode* addFriend = nullptr;
        MenuNode* copyName = nullptr;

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
        MenuNode* anchor = addFriend != nullptr ? addFriend : copyName;

        if (anchor == nullptr) {
            return;
        }

        uint32_t labelStorage[2] = { 0, 0 };
        g_stringCtor(labelStorage, L"Follow");

        MenuDesc desc;
        desc.flags = 0;
        desc.label = labelStorage[0];
        desc.id = followId;

        void* node = g_allocNode(&desc);

        if (g_stringDtor != nullptr) {
            g_stringDtor(labelStorage);
        }

        if (node == nullptr) {
            return;
        }

        // Link it in right before the anchor.
        auto* added = (MenuNode*)node;
        MenuNode* before = anchor;
        MenuNode* prev = before->prev;

        added->next = before;
        added->prev = prev;
        before->prev = added;
        prev->next = added;
    }

    bool __fastcall Follow::menuBuild(void* view, void* edx, void* window, int x, int w, void* list,
        int a5, int a6, int a7) {
        if (g_mod == nullptr || g_mod->m_menuHook == nullptr) {
            return false;
        }

        if (g_mod->m_enabled.load(std::memory_order_relaxed)) {
            __try {
                g_mod->addMenuItem(list);
            }
            __except (EXCEPTION_EXECUTE_HANDLER) {
            }
        }

        auto original = (MenuBuildFn)g_mod->m_menuHook->getOriginal();
        return original(view, edx, window, x, w, list, a5, a6, a7);
    }

    void __fastcall Follow::dispatch(void* popup, void* edx, uint32_t id) {
        if (g_mod == nullptr || g_mod->m_dispatchHook == nullptr) {
            return;
        }

        if (id == followId && g_mod->m_enabled.load(std::memory_order_relaxed)) {
            __try {
                const auto low = *(uint32_t*)((uint8_t*)popup + popupTargetLow);
                const auto high = *(uint32_t*)((uint8_t*)popup + popupTargetHigh);
                g_mod->startFollowing(low, high);
            }
            __except (EXCEPTION_EXECUTE_HANDLER) {
            }

            return;
        }

        auto original = (DispatchFn)g_mod->m_dispatchHook->getOriginal();
        original(popup, edx, id);
    }

    void __fastcall Follow::clickMove(void* self, void* edx, float x, float z, int mode, int flag) {
        if (g_mod == nullptr || g_mod->m_clickHook == nullptr) {
            return;
        }

        g_mod->stopFollowing("moved");

        auto original = (ClickHandlerFn)g_mod->m_clickHook->getOriginal();
        original(self, edx, x, z, mode, flag);
    }

    void Follow::onUI() {
        if (!isAvailable()) {
            return;
        }

        if (ImGui::TreeNode("Follow Player")) {
            ImGui::PushTextWrapPos(0.0f);
            ImGui::TextWrapped("Right-click a player and choose Follow to walk after them. "
                "Click the ground to stop.");
            ImGui::Spacing();

            bool enabled = m_enabled.load(std::memory_order_relaxed);

            if (ImGui::Checkbox("Enabled##FollowPlayer", &enabled)) {
                m_enabled.store(enabled, std::memory_order_relaxed);

                if (!enabled) {
                    stopFollowing("disabled");
                }
            }

            ImGui::PopTextWrapPos();
            ImGui::TreePop();
        }
    }

    void Follow::onConfigLoad(const Config& cfg) {
        m_enabled.store(cfg.get<bool>("FollowPlayer.Enabled").value_or(true), std::memory_order_relaxed);
    }

    void Follow::onConfigSave(Config& cfg) {
        cfg.set<bool>("FollowPlayer.Enabled", m_enabled.load(std::memory_order_relaxed));
    }
}

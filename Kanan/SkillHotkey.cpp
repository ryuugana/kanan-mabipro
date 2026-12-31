#include <cwchar>
#include <cwctype>
#include <memory>

#include <imgui.h>

#include <FunctionHook.hpp>
#include <Scan.hpp>

#include "CharacterHook.hpp"
#include "Log.hpp"
#include "SkillHotkey.hpp"

using namespace std;

namespace kanan {
    // Use the loaded skill on an entity: CMessage(455h, my character id) + u64 entity id, sent to the
    // client's own object 1000000000000001h. The character controller walks into the skill's range,
    // then uses it, as on a left click.
    constexpr uint32_t OP_ATTACK_TARGET = 0x455;
    constexpr uint64_t CLIENT_OBJECT = 0x1000000000000001ull;

    // Skills that aren't used by attacking with them answer yes to the skill query 21h (Flame Burst):
    // the controller's attack (455h) walks into range and then does nothing with them. Those go
    // through its use-skill-on-target command instead, CMessage(45Ah) + u64 entity id, which walks
    // into range the same way, then uses the loaded skill on the target (CMessage(4CDh) to
    // CCharacter::CommandProcessSkill).
    constexpr uint32_t OP_USE_SKILL_ON_TARGET = 0x45A;
    constexpr uint16_t QUERY_NOT_USED_BY_ATTACKING = 0x21;

    // core::ESkillProcessType 1 from a skill's range check: can't use it here. With a distance, the
    // target is too far (Frozen Blast). The attack falls back to a normal attack then, never walking
    // in, where the use-skill-on-target command walks to the distance and uses the skill there.
    // (Melee skills' normal attack walks in itself: Final Hit's 1 is "too far to warp".)
    constexpr uint32_t USABLE_CANT_USE_HERE = 1;

    // core::ESkillProgress: the skill is loading, or loaded and waiting to be used.
    constexpr uint32_t PROGRESS_PREPARING = 1;
    constexpr uint32_t PROGRESS_WAITING = 2;

    // What a press does with a skill, decided from the game's own skill data (skillinfo, loaded
    // at startup): attacks aimed at enemies go at your current target; melee skills that go off in
    // place go off where you stand; everything else loads as usual.
    enum CastKind {
        CAST_NONE,
        CAST_TARGET,
        CAST_SELF,
    };

    // core::SSkillDesc lock bits (WaitLock: while loaded; ProcessLock: while going off).
    constexpr uint32_t LOCK_WALK = 0x8;
    constexpr uint32_t LOCK_HIT = 0x20;

    // core::ESkillType of attack skills: melee, ranged, magic, and alchemy (the rebalanced type
    // alchemy attacks like Water Cannon get: skillinfo's SkillTypeRebalance).
    constexpr uint32_t SKILL_MELEE = 1;
    constexpr uint32_t SKILL_RANGED = 2;
    constexpr uint32_t SKILL_MAGIC = 3;
    constexpr uint32_t SKILL_ALCHEMY = 11;

    // Standard.dll's core::CSkillDescMgr and core::SSkillDesc, and ESL.dll's string.
    using SkillDescMgrFn = void*(__cdecl*)();
    using SkillDescReadyFn = bool(__fastcall*)(void* mgr, void* edx);
    using FindSkillDescFn = const void*(__fastcall*)(void* mgr, void* edx, uint32_t skill, uint32_t race);
    using DescStringFn = const void*(__fastcall*)(const void* desc, void* edx);
    using DescValueFn = uint32_t(__fastcall*)(const void* desc, void* edx);
    using DescFlagFn = bool(__fastcall*)(const void* desc, void* edx);
    using StringContentFn = const wchar_t*(__fastcall*)(const void* str, void* edx);

    static SkillDescMgrFn g_skillDescMgr{ nullptr };
    static SkillDescReadyFn g_skillDescReady{ nullptr };
    static FindSkillDescFn g_findSkillDesc{ nullptr };
    static DescStringFn g_targetPreference{ nullptr };
    static DescValueFn g_skillType{ nullptr };
    static DescValueFn g_useType{ nullptr };
    static DescValueFn g_waitLock{ nullptr };
    static DescValueFn g_processLock{ nullptr };
    static DescFlagFn g_isHidden{ nullptr };
    static DescValueFn g_maxStackNum{ nullptr };
    static StringContentFn g_stringContent{ nullptr };

    struct SkillDescInfo {
        wchar_t preference[64];     // TargetPreference, lowercase: "enemy", "enemy|prop(...)", "me & friend"...
        uint32_t type;
        uint32_t useType;
        uint32_t waitLock;
        uint32_t processLock;
        uint32_t maxStacks;         // MaxStackNum: how many charges it can hold (bolts: 5)
        bool hidden;
    };

    // SKILL's data, from the game. False if it isn't loaded or there's no such skill. SEH-guarded.
    static bool readSkillDesc(uint16_t skill, SkillDescInfo& info) {
        __try {
            auto mgr = g_skillDescMgr();

            // 605.0 dropped the ?IsInitialized@CSkillDescMgr@@QBE_NXZ export (it was just
            // `mov al,[ecx]; ret`); the flag is still byte 0 (StartUp sets it, CleanUp checks it).
            if (mgr == nullptr || !(g_skillDescReady ? g_skillDescReady(mgr, nullptr) : *(uint8_t*)mgr != 0)) {
                return false;
            }

            // Race 0: the human table; every race's copy has the same targeting.
            auto desc = g_findSkillDesc(mgr, nullptr, skill, 0);

            if (desc == nullptr) {
                return false;
            }

            auto preference = g_stringContent(g_targetPreference(desc, nullptr), nullptr);
            size_t n = 0;

            for (; preference != nullptr && preference[n] != 0 && n + 1 < _countof(info.preference); ++n) {
                info.preference[n] = towlower(preference[n]);
            }

            info.preference[n] = 0;
            info.type = g_skillType(desc, nullptr);
            info.useType = g_useType(desc, nullptr);
            info.waitLock = g_waitLock(desc, nullptr);
            info.processLock = g_processLock(desc, nullptr);
            info.maxStacks = g_maxStackNum != nullptr ? g_maxStackNum(desc, nullptr) : 1;
            info.hidden = g_isHidden(desc, nullptr);

            return true;
        }
        __except (EXCEPTION_EXECUTE_HANDLER) {
            return false;
        }
    }

    // Whether TEXT has WORD as a whole word.
    static bool hasWord(const wchar_t* text, const wchar_t* word) {
        auto length = wcslen(word);

        for (auto p = text; *p != 0;) {
            if (!iswalpha(*p)) {
                ++p;
                continue;
            }

            auto start = p;

            while (iswalpha(*p)) {
                ++p;
            }

            if ((size_t)(p - start) == length && wcsncmp(start, word, length) == 0) {
                return true;
            }
        }

        return false;
    }

    static CastKind castKind(uint16_t skill) {
        SkillDescInfo info{};

        // Only active attack skills (not hidden, passive, or toggled).
        if (!readSkillDesc(skill, info) || info.hidden || info.useType != 0) {
            return CAST_NONE;
        }

        if (info.type != SKILL_MELEE && info.type != SKILL_RANGED && info.type != SKILL_MAGIC &&
            info.type != SKILL_ALCHEMY)
        {
            return CAST_NONE;
        }

        // Aimed at enemies only; skills that can also take you or friends (healing...) load as usual.
        if (wcsncmp(info.preference, L"enemy", 5) != 0 || hasWord(info.preference, L"me") ||
            hasWord(info.preference, L"friend"))
        {
            return CAST_NONE;
        }

        // Melee skills that can't walk once loaded can't head for a target. The ones that also can't
        // be hit while they go off spin in place (Windmill); the rest (Stomp...) load as usual.
        if (info.type == SKILL_MELEE && (info.waitLock & LOCK_WALK) != 0) {
            return (info.processLock & LOCK_HIT) != 0 ? CAST_SELF : CAST_NONE;
        }

        return CAST_TARGET;
    }

    // Whether SKILL charges up: a magic or alchemy attack that holds more than one charge (the bolts,
    // Thunder, Fireball, Ice Spear, Water Cannon, Flamer, Sand Burst...). Its maximum, or 0.
    static uint32_t chargeLimit(uint16_t skill) {
        SkillDescInfo info{};

        if (!readSkillDesc(skill, info) || info.hidden || info.useType != 0 ||
            (info.type != SKILL_MAGIC && info.type != SKILL_ALCHEMY) || info.maxStacks < 2)
        {
            return 0;
        }

        return info.maxStacks;
    }

    // mint::CMessage passed by value: vtable, reading offset, shared data.
    struct RawMessage {
        uint32_t words[3];
    };

    using CtorFn = void(__fastcall*)(void* msg, void* edx, uint32_t op, uint64_t id);
    using CtorOpFn = void(__fastcall*)(void* msg, void* edx, uint32_t op);
    using WriteU16Fn = void*(__fastcall*)(void* msg, void* edx, uint16_t value);
    using WriteU64Fn = void*(__fastcall*)(void* msg, void* edx, uint64_t value);
    using CopyFn = void(__fastcall*)(void* dst, void* edx, const void* src);
    using DtorFn = void(__fastcall*)(void* msg, void* edx);
    using SendFn = bool(__fastcall*)(void* vm, void* edx, uint64_t receiver, RawMessage msg);
    using InstanceFn = void*(__cdecl*)();
    using GetProgressFn = uint32_t(__fastcall*)(void* skillMgr, void* edx, uint32_t skill);
    // core::ISkillMgr::GetSkillAlternativeType(SKILL): the slot SKILL loads in (0 main, 1 alternate);
    // GetCurrentStackCount(slot): the charges loaded there.
    using AlternativeTypeFn = uint32_t(__fastcall*)(void* skillMgr, void* edx, uint32_t skill);
    using StackCountFn = uint8_t(__fastcall*)(void* skillMgr, void* edx, uint32_t slot);

    // pleione::CUISkillMgr::UseSkill(u16 skill, u32, CMetaData*, bool): what the skill bar and
    // hotkeys call. __thiscall, returns bool, pops 10h.
    using UseSkillFn = bool(__fastcall*)(void* uiSkillMgr, void* edx, uint32_t skill, uint32_t a2, void* meta, uint32_t a4);

    // pleione::CCharacter::CommandProcessSkill(CMessage): uses the loaded skill now. __thiscall,
    // takes the message by value and destroys it.
    using CommandProcessSkillFn = bool(__fastcall*)(void* character, void* edx, RawMessage msg);

    using CtorEmptyFn = void(__fastcall*)(void* msg, void* edx);
    // core::ISkillMgr::QueryMessage(u16 skill, CMessage&): asks the skill's handler. __thiscall,
    // pops 8.
    using QueryMessageFn = bool(__fastcall*)(void* skillMgr, void* edx, uint32_t skill, void* msg);

    static CtorFn g_ctor{ nullptr };
    static CtorOpFn g_ctorOp{ nullptr };
    static CtorEmptyFn g_ctorEmpty{ nullptr };
    static QueryMessageFn g_queryMessage{ nullptr };

    // core::ISkillMgr::GetSkillUsable(u16 skill, u64 target, float* range, bool): the skill's range
    // check, as the controller's commands ask it (range starts at -1). __thiscall, pops 14h.
    using SkillUsableFn = uint32_t(__fastcall*)(void* skillMgr, void* edx, uint32_t skill, uint64_t target,
        float* range, uint32_t flag);
    static SkillUsableFn g_skillUsable{ nullptr };
    static WriteU16Fn g_writeU16{ nullptr };
    static CommandProcessSkillFn g_commandProcessSkill{ nullptr };
    static WriteU64Fn g_writeU64{ nullptr };
    static CopyFn g_copy{ nullptr };
    static DtorFn g_dtor{ nullptr };
    static SendFn g_send{ nullptr };
    static InstanceFn g_instance{ nullptr };
    static GetProgressFn g_getProgress{ nullptr };
    static AlternativeTypeFn g_alternativeType{ nullptr };
    static StackCountFn g_stackCount{ nullptr };

    // Pleione.dll's TSingleton<CInterfaceMgr>::s_pInstanceBlock: points at the interface manager.
    static uintptr_t* g_interfaceMgr{ nullptr };

    static unique_ptr<FunctionHook> g_useSkillHook{};

    // The game's object lookup by id (through TSingleton<CFactory>), as CUISkillMgr::UseSkill finds
    // your character: __stdcall(u64 id) -> object.
    using FindObjectFn = uintptr_t(__stdcall*)(uint64_t id);
    static FindObjectFn g_findObject{ nullptr };

    static uintptr_t findObject(uint64_t id) {
        __try {
            return g_findObject(id);
        }
        __except (EXCEPTION_EXECUTE_HANDLER) {
            return 0;
        }
    }

    // CHARACTER's current target id (pleione::CCharacter::GetTargetId reads +0x220, u64), or 0.
    // SEH-guarded.
    static uint64_t currentTarget(uintptr_t character) {
        __try {
            return *(uint64_t*)(character + 0x220);
        }
        __except (EXCEPTION_EXECUTE_HANDLER) {
            return 0;
        }
    }

    // Your character's id, as CUISkillMgr::UseSkill gets it: CInterfaceMgr +0xC0 (u64), or 0.
    // SEH-guarded.
    static uint64_t playerID() {
        __try {
            auto mgr = *g_interfaceMgr;

            return mgr != 0 ? *(uint64_t*)(mgr + 0xC0) : 0;
        }
        __except (EXCEPTION_EXECUTE_HANDLER) {
            return 0;
        }
    }
    static bool g_isEnabled{ false };
    static bool g_isHoldToCharge{ false };

    // core::ISkillMgr::GetProgress(SKILL): its progress if it's the loaded skill, else 0. SEH-guarded.
    static uint32_t skillProgress(void* skillMgr, uint16_t skill) {
        __try {
            return g_getProgress(skillMgr, nullptr, skill);
        }
        __except (EXCEPTION_EXECUTE_HANDLER) {
            return 0;
        }
    }

    // The charges of SKILL loaded now. SEH-guarded.
    static uint32_t skillStacks(void* skillMgr, uint16_t skill) {
        __try {
            return g_stackCount(skillMgr, nullptr, g_alternativeType(skillMgr, nullptr, skill));
        }
        __except (EXCEPTION_EXECUTE_HANDLER) {
            return 0;
        }
    }

    // Whether SKILL answers yes to the skill query 21h, as the controller's attack asks before using
    // a skill: it isn't used by attacking. SEH-guarded.
    static bool isNotUsedByAttacking(void* skillMgr, uint16_t skill) {
        if (g_queryMessage == nullptr) {
            return false;
        }

        __try {
            alignas(8) uint8_t msg[16]{};

            g_ctorEmpty(msg, nullptr);
            g_writeU16(msg, nullptr, QUERY_NOT_USED_BY_ATTACKING);

            auto answer = g_queryMessage(skillMgr, nullptr, skill, msg);

            g_dtor(msg, nullptr);

            return answer;
        }
        __except (EXCEPTION_EXECUTE_HANDLER) {
            return false;
        }
    }

    // Whether SKILL (not a melee skill) is too far from TARGETID to use, with a distance to walk to,
    // which the attack ignores. SEH-guarded.
    static bool isOutOfRangeForAttack(void* skillMgr, uint16_t skill, uint64_t targetID) {
        SkillDescInfo info{};

        if (g_skillUsable == nullptr || !readSkillDesc(skill, info) || info.type == SKILL_MELEE) {
            return false;
        }

        __try {
            auto range = -1.0f;

            return g_skillUsable(skillMgr, nullptr, skill, targetID, &range, 0) == USABLE_CANT_USE_HERE && range > 0.0f;
        }
        __except (EXCEPTION_EXECUTE_HANDLER) {
            return false;
        }
    }

    // Has your character head for TARGETID and use the loaded SKILL on it once in range: by attacking
    // with it, or with the use-skill-on-target command for skills the attack doesn't use (Flame
    // Burst) or doesn't walk into range for (Frozen Blast).
    static void sendAttackTarget(uint64_t ownID, uint64_t targetID, void* skillMgr, uint16_t skill) {
        auto op = isNotUsedByAttacking(skillMgr, skill) || isOutOfRangeForAttack(skillMgr, skill, targetID)
            ? OP_USE_SKILL_ON_TARGET : OP_ATTACK_TARGET;

        __try {
            alignas(8) uint8_t msg[16]{};

            g_ctor(msg, nullptr, op, ownID);
            g_writeU64(msg, nullptr, targetID);

            // Send takes the message by value and destroys its copy.
            RawMessage copy{};

            g_copy(&copy, nullptr, msg);
            g_send(g_instance(), nullptr, CLIENT_OBJECT, copy);
            g_dtor(msg, nullptr);
        }
        __except (EXCEPTION_EXECUTE_HANDLER) {
        }
    }

    // Uses CHARACTER's loaded SKILL now on TARGET, as the character controller does once in range:
    // CMessage(4CDh) + u16 skill + u64 target, to CCharacter::CommandProcessSkill.
    static void processSkillNow(uintptr_t character, uint16_t skill, uint64_t targetID) {
        __try {
            alignas(8) uint8_t msg[16]{};

            g_ctorOp(msg, nullptr, 0x4CD);
            g_writeU16(msg, nullptr, skill);
            g_writeU64(msg, nullptr, targetID);

            RawMessage copy{};

            g_copy(&copy, nullptr, msg);
            g_commandProcessSkill((void*)character, nullptr, copy);
            g_dtor(msg, nullptr);
        }
        __except (EXCEPTION_EXECUTE_HANDLER) {
        }
    }

    // CHARACTER's skill manager (pleione::CCharacter +0x90, core::ISkillMgr*), or 0. SEH-guarded.
    static uintptr_t skillMgrOf(uintptr_t character) {
        __try {
            return *(uintptr_t*)(character + 0x90);
        }
        __except (EXCEPTION_EXECUTE_HANDLER) {
            return 0;
        }
    }

    // A skill a press just started loading, to head for its target once it's preparing.
    struct Pending {
        uintptr_t character;
        uint16_t skill;
        uint64_t ownID;
        uint64_t targetID;
        DWORD tick;
    };

    static Pending g_pending{};

    // A press of SKILL. Once it's loading or loaded, heads for your current target (walking into
    // range) and uses it there when it's ready; skills used on yourself go off once loaded. False to
    // let the press load it as usual, in which case a targeted skill heads for the target as soon as
    // it starts preparing.
    static bool castOnTarget(uint16_t skill) {
        g_pending = {};

        auto kind = castKind(skill);
        auto ownID = playerID();
        auto local = ownID != 0 ? findObject(ownID) : 0;
        auto skillMgr = local != 0 ? skillMgrOf(local) : 0;

        if (kind == CAST_NONE || skillMgr == 0) {
            return false;
        }

        auto progress = skillProgress((void*)skillMgr, skill);
        auto targetID = kind == CAST_SELF ? ownID : currentTarget(local);
        auto target = targetID != 0 ? findObject(targetID) : 0;

        if (target == 0) {
            return false;
        }

        // Skills used on yourself (Windmill...) need no target: they go off on whatever's in range.
        if (kind == CAST_SELF) {
            if (progress != PROGRESS_WAITING) {
                return false;
            }

            processSkillNow(local, skill, ownID);

            return true;
        }

        if (progress == PROGRESS_WAITING || progress == PROGRESS_PREPARING) {
            sendAttackTarget(ownID, targetID, (void*)skillMgr, skill);

            return true;
        }

        if (progress == 0) {
            g_pending = Pending{ local, skill, ownID, targetID, GetTickCount() };
        }

        return false;
    }

    // Hold to Charge: a charging skill whose hotkey is still held after the press that
    // loaded it. Each time a charge is loaded, the next one is loaded, as pressing the key again does,
    // until the skill holds all it can or the key is let go.
    struct Hold {
        uintptr_t character;
        void* uiSkillMgr;
        uint16_t skill;
        uint32_t a2, a4;            // the press's own UseSkill arguments
        uint32_t limit;             // the most charges it holds
        uint8_t keys[8];            // the keys that went down for the press
        int keyCount;
        bool sawLoaded;             // a charge has been loaded since the press
        uint32_t askedAt;           // the charges when the next one was asked for
        DWORD asked;                // when (0: not asked)
        DWORD started;
    };

    static Hold g_hold{};

    // When each key or mouse button was first seen down (0: up), checked each frame, so a press can
    // tell which keys just went down for it.
    static DWORD g_keyDownSince[256]{};

    // The key that used the skill: the one held that went down last, if within this long (the game can
    // act on a press well after it, as while the last skill is still going off).
    constexpr DWORD PRESS_WINDOW = 3000;

    static bool isKeyDown(int key) {
        return (GetAsyncKeyState(key) & 0x8000) != 0;
    }

    // The game has the keyboard (its window, or one of its own, is in front).
    static bool gameHasFocus() {
        DWORD process{ 0 };

        GetWindowThreadProcessId(GetForegroundWindow(), &process);

        return process == GetCurrentProcessId();
    }

    // A press of SKILL that isn't used right away: if it charges up, remembers the keys that just went
    // down for it, to keep charging while they're held.
    static void startHold(void* uiSkillMgr, uint16_t skill, uint32_t a2, uint32_t a4) {
        g_hold = {};

        auto limit = chargeLimit(skill);
        auto ownID = limit != 0 ? playerID() : 0;
        auto local = ownID != 0 ? findObject(ownID) : 0;

        if (local == 0) {
            return;
        }

        Hold hold{ local, uiSkillMgr, skill, a2, a4, limit };
        auto now = GetTickCount();

        // The held key that went down last (one not seen yet this frame counts as just now): not one
        // held all along, like a movement key.
        int pressed = 0;
        DWORD pressedAt = 0;

        for (int key = 1; key < 256; ++key) {
            if (!isKeyDown(key)) {
                continue;
            }

            // (Never later than now: a time seen this very millisecond is "just now".)
            auto since = g_keyDownSince[key] != 0 && (int32_t)(now - g_keyDownSince[key]) >= 0 ? g_keyDownSince[key] : now;

            if (now - since <= PRESS_WINDOW && (pressed == 0 || since - pressedAt < 0x80000000u)) {
                pressed = key;
                pressedAt = since;
            }
        }

        if (pressed != 0) {
            hold.keys[hold.keyCount++] = (uint8_t)pressed;
        }

        if (hold.keyCount == 0) {
            return;
        }

        hold.started = GetTickCount();
        g_hold = hold;
    }

    static bool isHeld() {
        if (!gameHasFocus()) {
            return false;
        }

        for (int i = 0; i < g_hold.keyCount; ++i) {
            if (isKeyDown(g_hold.keys[i])) {
                return true;
            }
        }

        return false;
    }

    // Hold to Charge with Use Skills from Hotkey: a press of a charging skill that's loaded but not full
    // adds charges (held: keeps adding) rather than using it on the target; once full, a press uses it.
    static bool keepsCharging(uint16_t skill) {
        auto limit = chargeLimit(skill);
        auto ownID = limit != 0 ? playerID() : 0;
        auto local = ownID != 0 ? findObject(ownID) : 0;
        auto skillMgr = local != 0 ? (void*)skillMgrOf(local) : nullptr;

        return skillMgr != nullptr && skillProgress(skillMgr, skill) == PROGRESS_WAITING &&
            skillStacks(skillMgr, skill) < limit;
    }

    // Each update of the held skill's character: loads the next charge once one is loaded.
    static void updateHold(uintptr_t character) {
        if (g_hold.skill == 0 || character != g_hold.character) {
            return;
        }

        if (!isHeld()) {
            g_hold = {};
            return;
        }

        auto skillMgr = (void*)skillMgrOf(character);
        auto progress = skillMgr != nullptr ? skillProgress(skillMgr, g_hold.skill) : 0;
        auto now = GetTickCount();

        if (progress != PROGRESS_WAITING) {
            // Used, cancelled, or never loaded: done.
            if (progress != PROGRESS_PREPARING && (g_hold.sawLoaded || now - g_hold.started > 3000)) {
                g_hold = {};
            }

            return;
        }

        g_hold.sawLoaded = true;

        auto stacks = skillStacks(skillMgr, g_hold.skill);

        // Full, or the last charge asked for hasn't come yet (the game refused it: give up after a while).
        if (stacks >= g_hold.limit || (g_hold.asked != 0 && stacks <= g_hold.askedAt && now - g_hold.asked < 2500)) {
            return;
        }

        // Held to charge, not tapped: Use Skills from Hotkey doesn't head for the target afterwards.
        if (g_pending.skill == g_hold.skill) {
            g_pending = {};
        }

        g_hold.asked = now;
        g_hold.askedAt = stacks;

        // As pressing the skill again does (the game's own UseSkill, not Use Skills from Hotkey's).
        __try {
            auto orig = (UseSkillFn)g_useSkillHook->getOriginal();

            orig(g_hold.uiSkillMgr, nullptr, g_hold.skill, g_hold.a2, nullptr, g_hold.a4);
        }
        __except (EXCEPTION_EXECUTE_HANDLER) {
            g_hold = {};
        }
    }

    // Each character update (the game thread): keeps charging a held skill, and sends your character
    // toward the target of the skill a press just started loading, once it's preparing (once it's let
    // go, while it's being held to charge).
    static void onCharacterUpdate(uintptr_t character) {
        updateHold(character);

        if (g_pending.skill == 0 || character != g_pending.character) {
            return;
        }

        if (g_hold.skill == g_pending.skill) {
            g_pending.tick = GetTickCount();
            return;
        }

        // The skill never started loading (refused, or cancelled).
        if (GetTickCount() - g_pending.tick > 3000) {
            g_pending = {};
            return;
        }

        auto skillMgr = skillMgrOf(character);
        auto progress = skillMgr != 0 ? skillProgress((void*)skillMgr, g_pending.skill) : 0;

        if (progress != PROGRESS_PREPARING && progress != PROGRESS_WAITING) {
            return;
        }

        // Only toward the target the press was aimed at.
        if (currentTarget(character) == g_pending.targetID && findObject(g_pending.targetID) != 0) {
            sendAttackTarget(g_pending.ownID, g_pending.targetID, (void*)skillMgr, g_pending.skill);
        }

        g_pending = {};
    }

    static bool __fastcall hookedUseSkill(void* uiSkillMgr, void* edx, uint32_t skill, uint32_t a2, void* meta, uint32_t a4) {
        auto orig = (UseSkillFn)g_useSkillHook->getOriginal();
        auto charging = g_isHoldToCharge && g_stackCount != nullptr && keepsCharging((uint16_t)skill);

        if (g_isEnabled && !charging && castOnTarget((uint16_t)skill)) {
            g_hold = {};
            return true;
        }

        if (g_isHoldToCharge && g_stackCount != nullptr) {
            startHold(uiSkillMgr, (uint16_t)skill, a2, a4);
        }

        return orig(uiSkillMgr, edx, skill, a2, meta, a4);
    }

    void SkillHotkey::onFrame() {
        // When each key went down, for the next press to tell which keys went down for it.
        auto now = GetTickCount();

        for (int key = 1; key < 256; ++key) {
            if (!isKeyDown(key)) {
                g_keyDownSince[key] = 0;
            }
            else if (g_keyDownSince[key] == 0) {
                g_keyDownSince[key] = now != 0 ? now : 1;  // never 0 while down
            }
        }
    }

    SkillHotkey::SkillHotkey()
        : m_isReady{ false }
    {
        log("[SkillHotkey] Entering constructor...");

        auto mint = GetModuleHandleA("Mint.dll");
        auto standard = GetModuleHandleA("Standard.dll");
        auto pleione = GetModuleHandleA("Pleione.dll");

        if (pleione != nullptr) {
            g_interfaceMgr = (uintptr_t*)GetProcAddress(pleione,
                "?s_pInstanceBlock@?$TSingleton@VCInterfaceMgr@pleione@@@esl@@0PAEA");
        }

        if (mint != nullptr) {
            g_ctor = (CtorFn)GetProcAddress(mint, "??0CMessage@mint@@QAE@K_K@Z");
            g_ctorOp = (CtorOpFn)GetProcAddress(mint, "??0CMessage@mint@@QAE@K@Z");
            g_writeU16 = (WriteU16Fn)GetProcAddress(mint, "?WriteU16@CMessage@mint@@QAEAAV12@G@Z");
            g_writeU64 = (WriteU64Fn)GetProcAddress(mint, "?WriteU64@CMessage@mint@@QAEAAV12@_K@Z");
            g_copy = (CopyFn)GetProcAddress(mint, "??0CMessage@mint@@QAE@ABV01@@Z");
            g_dtor = (DtorFn)GetProcAddress(mint, "??1CMessage@mint@@UAE@XZ");
            g_send = (SendFn)GetProcAddress(mint, "?Send@CVirtualMachine@mint@@QAE_N_KVCMessage@2@@Z");
            g_instance = (InstanceFn)GetProcAddress(mint,
                "?GetInstance@?$TSingleton@VCVirtualMachine@mint@@@esl@@SAAAVCVirtualMachine@mint@@XZ");
        }

        if (standard != nullptr) {
            g_getProgress = (GetProgressFn)GetProcAddress(standard, "?GetProgress@ISkillMgr@core@@QBE?AW4ESkillProgress@2@G@Z");
            g_skillDescMgr = (SkillDescMgrFn)GetProcAddress(standard, "?Instance@CSkillDescMgr@core@@SAAAV12@XZ");
            g_skillDescReady = (SkillDescReadyFn)GetProcAddress(standard, "?IsInitialized@CSkillDescMgr@core@@QBE_NXZ");
            g_findSkillDesc = (FindSkillDescFn)GetProcAddress(standard,
                "?Find@CSkillDescMgr@core@@QBEPBUSSkillDesc@2@GW4ERaceType@@@Z");
            g_targetPreference = (DescStringFn)GetProcAddress(standard,
                "?GetTargetPreference@SSkillDesc@core@@QBEABV?$CStringT@_WVunicode_string_trait@esl@@Vunicode_string_implement@2@@esl@@XZ");
            g_skillType = (DescValueFn)GetProcAddress(standard, "?GetSkillType@SSkillDesc@core@@QBE?AW4ESkillType@2@XZ");
            g_useType = (DescValueFn)GetProcAddress(standard, "?GetUseType@SSkillDesc@core@@QBE?AW4ESkillUseType@2@XZ");
            g_waitLock = (DescValueFn)GetProcAddress(standard, "?GetWaitLock@SSkillDesc@core@@QBE?BKXZ");
            g_processLock = (DescValueFn)GetProcAddress(standard, "?GetProcessLock@SSkillDesc@core@@QBE?BKXZ");
            g_isHidden = (DescFlagFn)GetProcAddress(standard, "?IsHidden@SSkillDesc@core@@QBE_NXZ");
            g_maxStackNum = (DescValueFn)GetProcAddress(standard, "?GetMaxStackNum@SSkillDesc@core@@QBEKXZ");
            g_alternativeType = (AlternativeTypeFn)GetProcAddress(standard,
                "?GetSkillAlternativeType@ISkillMgr@core@@QBE?BW4ESkillAlternativeType@2@G@Z");
            g_stackCount = (StackCountFn)GetProcAddress(standard,
                "?GetCurrentStackCount@ISkillMgr@core@@QBEEW4ESkillAlternativeType@2@@Z");
        }

        // Hold to Charge needs the charge counts; without them it's unavailable.
        if (!g_maxStackNum || !g_alternativeType || !g_stackCount) {
            g_maxStackNum = nullptr;
            g_stackCount = nullptr;
            log("[SkillHotkey] Hold to Charge unavailable: the charge counts weren't found");
        }

        if (auto esl = GetModuleHandleA("ESL.dll"); esl != nullptr) {
            g_stringContent = (StringContentFn)GetProcAddress(esl,
                "?GetSafeContent@?$CStringT@_WVunicode_string_trait@esl@@Vunicode_string_implement@2@@esl@@QBEPB_WXZ");
        }

        // CUISkillMgr::UseSkill (605.0/606.1: plain frame + /GS cookie, no _EH_prolog3):
        // push ebp; mov ebp,esp; sub esp,44h; mov eax,[cookie]; xor eax,ebp; mov [ebp-4],eax;
        // cmp word [ebp+8],0; ... ; mov [ebp-44h],ecx; mov [ebp-40h],eax; jne; ...
        auto useSkill = scan("Pleione.dll", "55 8B EC 83 EC ? A1 ? ? ? ? 33 C5 89 45 ? 66 83 7D ? 00 8B 45 10 89 4D ? 89 45 ? 75 ? 32 C0 E9 ? ? ? ? 8B 0D ? ? ? ? 8B 81 C0 00 00 00 56 FF B1 C4 00 00 00 50 E8");

        // CCharacter::CommandProcessSkill: push 10h; mov eax, <handler>; call _EH_prolog3; mov edi, ecx;
        // mov eax, [edi]; and [ebp-4], 0; call [eax+208h] (606.1: 1E0h); test al, al; jz ...
        auto processSkill = scan("Pleione.dll",
            "6A ? B8 ? ? ? ? E8 ? ? ? ? 8B F9 8B 07 83 65 ? 00 FF 90 ? ? 00 00 84 C0 0F 84 ? ? ? ?");

        if (processSkill) {
            g_commandProcessSkill = (CommandProcessSkillFn)*processSkill;
        }

        auto messages = g_ctor && g_ctorOp && g_writeU16 && g_writeU64 && g_copy && g_dtor && g_send && g_instance;
        auto skillData = g_skillDescMgr && g_findSkillDesc && g_targetPreference && g_skillType &&
            g_useType && g_waitLock && g_processLock && g_isHidden && g_stringContent;

        if (!messages || !skillData || !g_getProgress || !g_interfaceMgr || !useSkill || !g_commandProcessSkill) {
            log("[SkillHotkey] Failed to find everything needed (messages %d, skill data %d, progress %d, interface %d, "
                "use skill %d, process skill %d)", messages, skillData, g_getProgress != nullptr, g_interfaceMgr != nullptr,
                (bool)useSkill, g_commandProcessSkill != nullptr);
            log("[SkillHotkey] Leaving constructor");
            return;
        }

        // UseSkill +3Bh (605.0: was +34h; 606.1: unchanged): call <find object> (E8 rel32), right after pushing your character's id.
        auto findCall = *useSkill + 0x3B;

        if (*(uint8_t*)findCall != 0xE8) {
            log("[SkillHotkey] UseSkill doesn't look as expected");
            log("[SkillHotkey] Leaving constructor");
            return;
        }

        g_findObject = (FindObjectFn)(findCall + 5 + *(int32_t*)(findCall + 1));

        log("[SkillHotkey] Found UseSkill %p, find object %p", *useSkill, g_findObject);

        g_useSkillHook = make_unique<FunctionHook>(*useSkill, (uintptr_t)&hookedUseSkill);
        m_isReady = g_useSkillHook->isValid() && addCharacterUpdateCallback(&onCharacterUpdate);

        if (!m_isReady) {
            log("[SkillHotkey] Failed to hook UseSkill or character updates");
        }

        // Skills that aren't used by attacking (Flame Burst) need the skill query; without it they're
        // sent as attacks, which don't use them.
        g_ctorEmpty = (CtorEmptyFn)GetProcAddress(mint, "??0CMessage@mint@@QAE@XZ");  // (mint was found above)

        // ISkillMgr::QueryMessage(u16 skill, CMessage&) (its name isn't exported in MabiPro's
        // Standard.dll): push ebp; mov ebp, esp; sub esp, 0Ch; push esi; mov esi, ecx; lea ecx, [ebp-0Ch];
        // call SSkillContext::SSkillContext; ... call [eax+0C0h] (606.1: 0B4h; the skill's handler); ... call [edx+2Ch]
        // (the handler's QueryMessage)
        auto queryMessage = scan("Standard.dll", "55 8B EC 83 EC ? 56 8B F1 8D 4D ? E8 ? ? ? ? 8B 06 8D 4D ? 51 "
            "FF 75 08 8B CE FF 90 ? 00 00 00 5E 85 C0 74 ? FF 75 0C 8B 10 8D 4D ? 51 8B C8 FF 52 2C");

        if (queryMessage) {
            g_queryMessage = (QueryMessageFn)*queryMessage;
        }

        g_skillUsable = standard != nullptr ? (SkillUsableFn)GetProcAddress(standard,
            "?GetSkillUsable@ISkillMgr@core@@QAE?AW4ESkillProcessType@2@G_KPAM_N@Z") : nullptr;

        if (g_skillUsable == nullptr) {
            log("[SkillHotkey] The skill range check wasn't found: skills like Frozen Blast won't walk into range");
        }

        if (g_ctorEmpty == nullptr || g_queryMessage == nullptr) {
            g_queryMessage = nullptr;
            log("[SkillHotkey] The skill query wasn't found: skills like Flame Burst won't go off at the target");
        }

        log("[SkillHotkey] Leaving constructor");
    }

    void SkillHotkey::onUI() {
        if (ImGui::CollapsingHeader(getName().c_str())) {
            if (!m_isReady) {
                ImGui::TextColored(ImVec4{ 1.0f, 0.4f, 0.4f, 1.0f }, "Unavailable: the skill functions weren't found.");
                return;
            }

            ImGui::Checkbox("Enabled##SkillHotkey", &g_isEnabled);
            ImGui::TextWrapped(
                "Use a skill with a target to load it and head for the target while it loads; use it again "
                "to keep heading there and use it once it's loaded and in range. Skills used on yourself, "
                "like Windmill, go off in place when used again once loaded. Skills without a target "
                "(Defense, Counter, Healing...) just load as usual.");

            ImGui::Dummy(ImVec2{ 10.0f, 10.0f });

            if (g_stackCount == nullptr) {
                ImGui::TextDisabled("Hold to Charge is unavailable: the skill charge counts weren't found.");
            }
            else {
                ImGui::Checkbox("Hold to Charge##SkillHotkey", &g_isHoldToCharge);
                ImGui::TextWrapped(
                    "Hold a charging skill's hotkey to keep loading charges, up to as many as it holds: the bolts, "
                    "Thunder, Fireball, Ice Spear, Water Cannon, Flamer, Sand Burst... Works on its own or with the "
                    "option above; with it, pressing a loaded skill adds charges until it's full, and pressing it "
                    "once it's full uses it on your target.");
            }
        }
    }

    void SkillHotkey::onConfigLoad(const Config& cfg) {
        // Off unless turned on; a saved setting (on or off) is kept as it is.
        g_isEnabled = cfg.get<bool>("SkillHotkey.Enabled").value_or(false);
        g_isHoldToCharge = cfg.get<bool>("SkillHotkey.HoldToCharge").value_or(false);
    }

    void SkillHotkey::onConfigSave(Config& cfg) {
        cfg.set<bool>("SkillHotkey.Enabled", g_isEnabled);
        cfg.set<bool>("SkillHotkey.HoldToCharge", g_isHoldToCharge);
    }
}

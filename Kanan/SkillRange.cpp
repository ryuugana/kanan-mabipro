#include <cmath>
#include <cstdint>
#include <cstring>
#include <string>
#include <unordered_map>
#include <vector>

#include <Windows.h>

#include <imgui.h>

#include "Log.hpp"
#include "SkillRange.hpp"

using namespace std;

namespace kanan {
    // Skills whose area is around you, not around a target: Windmill, Super Windmill, Stomp,
    // Nuadha's Stomp and Giant Full Swing (which swings in an arc toward your target, as wide as your
    // weapon allows). Their ring is the game's own area radius for them.
    constexpr uint16_t areaAroundYou[] = { 22001, 42002, 65002, 22002, 22007, 23047, 44002 };
    // Skill classes (Skill.dll) whose reach against a target is melee reach plus the skill's own
    // (CSkillWindMill::get_attack_range): the target's size counts.
    constexpr const char* windmillClasses[] = { "CSkillWindMill", "CSkillRaceWindMill" };
    // The attack size the game uses when there's no target (what Windmill's area radius is worked out
    // against).
    constexpr float defaultAttackSize = 156.0f;
    // Skill classes (Skill.dll) whose use check (GetSkillUsable, what the targeting cursor goes by)
    // adds your ranged bonus range (items like a Tower Cylinder, and conditions) to the skill's range.
    // Every class whose use check calls core::stdapi_GetRangedBonusAttackRange.
    constexpr const char* rangedBonusClasses[] = {
        "CSkillEgoBowSpecialAttack", "CGiantThrowAttack", "CSkillCrossBowShot", "CSkillEgoSwordSpecialAttack",
        "CSkillEgoBluntSpecialAttack", "CSkillMuralDecorationFirebolt", "CSkillMuralDecorationIcebolt",
        "CSkillMuralDecorationLightning", "CSkillMuralDecorationArrow", "CSkillMuralDecorationPoisonGas",
        "CSkillNuadhaSpearOfGod", "CSkillBunshin", "CSkillLightning", "CSkillThunder", "CSkillMagicStoneThunder",
        "CSkillFirebolt", "CSkillFireball", "CSkillMagicStoneFireball", "CSkillIcebolt", "CSkillIceSpear",
        "CSkillMagicStoneIceSpear", "CSkillBlizzardStrike", "CSkillWandEgoSpecialAttack", "CSkillLifeDrainAlchemy",
        "CSkillWaterCannon", "CSkillWindPressure", "CSkillFlameAlchemy", "CSkillSandStorm", "CSkillSnowStorm",
        "CSkillDischarge", "CSkillCylinderExplosion", "CSkillDemigodSpearOfGod", "CSkillDemigodSpearOfGodDisposable",
        "CSkillDemigodSpiritOfShadow", "CSkillDemigodRavenAttack", "CSkillStoneThrowing2",
        "CSkillWaterBalloonThrowing", "CSkillDragonPetBreathFire",
    };
    // Skill classes whose use check adds wandRange while you're using a wand of the matching kind
    // (the item's tag): Icebolt with an ice wand, Firebolt with a fire wand...
    struct WandBonus {
        const char* className;
        const wchar_t* wandTag;
    };

    constexpr WandBonus wandBonuses[] = {
        { "CSkillLightning", L"/lightning_wand/" },
        { "CSkillFirebolt", L"/fire_wand/" },
        { "CSkillIcebolt", L"/ice_wand/" },
        { "CSkillIceSpear", L"/ice_wand/" },
        { "CSkillSuperIcebolt", L"/ice_wand/" },
        { "CSkillMagicStoneIceSpear", L"/ice_wand/" },
        { "CSkillIceLightning", L"/lightning_wand/" },
        { "CSkillIceFire", L"/lightning_wand/" },
        { "CSkillFireLightning", L"/lightning_wand/" },
    };
    constexpr float wandRange = 200.0f;
    // Skill classes whose use check takes the skill's splash radius (its GetSplashRadius) as its range
    // to the target: the spirit weapon awakenings.
    constexpr const char* splashRangeClasses[] = {
        "CSkillEgoBowSpecialAttack", "CSkillEgoSwordSpecialAttack", "CSkillEgoBluntSpecialAttack",
        "CSkillWandEgoSpecialAttack",
    };
    // Where the character's state manager comes from (a virtual), and the weapon kind asked for.
    // 700.2 x64: vtable slots are 8 bytes; slot index 26 is byte offset 0xD0 (old x86 byte 0x68).
    constexpr uintptr_t characterStateMgrSlot = 0xD0;  // byte offset into CCharacter vtable
    constexpr uint32_t mainWeapon = 1;
    // Range functions a skill class can have (Skill.dll exports), in the order they're tried. The
    // warp range is how far Final Hit and Final Shot teleport you; the others are per-rank ranges
    // (Water Cannon, Wind Blast, Sand Burst, Flame Burst, Discharge...).
    constexpr const char* rangeFunctions[] = {
        "get_warp_enable_range", "GetDistanceMax", "get_skill_range", "get_range", "_GetSkillRange",
        "_GetAttackRange", "_GetRange", "GetSkillRange", "GetMaxRange", "GetMaxAttackRange", "get_attack_range",
        "_GetRadius", "GetTotalAttackRange",
    };
    // The range functions that are an area around you (Fury of Light: everything it reaches, the main
    // attack's area inside it).
    constexpr const char* areaFunctions[] = { "GetTotalAttackRange" };
    // What a class's use check takes off its range before comparing (Flamer: 100 less than its range
    // and your ranged bonus).
    struct RangeAdjustment {
        const char* className;
        float amount;
    };

    constexpr RangeAdjustment rangeAdjustments[] = {
        { "CSkillFlameAlchemy", -100.0f },
    };
    // Charge (skill 20011, "Assault" in the data) reaches melee reach plus the longest dash for your
    // rank (core::SSkillLevelDesc: 700.2 +0x124 is the longest, +0x120 the shortest; old x86
    // +0xE0/+0xDC; evidence CSkillRush::GetSkillUsable 0x180042D20).
    constexpr auto assaultClass = "CSkillRush";
    constexpr uintptr_t levelAssaultMaxDash = 0x124;
    // Skills Skill Range draws no ring for: over in a moment, so a ring isn't much help. Assault Slash
    // (skill 20012, "Down Attack" in the data, CSkillCruelSlash) and the Emergency Escape Bomb items
    // (skills 50015 and 50046). By class too, so every race's copy. Their reach still counts for what
    // they aim at (see loadedSkillTarget).
    constexpr const char* noRingClasses[] = { "CSkillCruelSlash", "CSkillUseItemBomb" };
    constexpr uint16_t noRingSkills[] = { 50015, 50046 };
    // The range functions that are how far the skill moves you (Final Hit, Final Shot, Infinite Slash,
    // Warp).
    constexpr const char* warpFunctions[] = { "get_warp_enable_range", "GetDistanceMax" };
    // Mana forming crystals (one skill for all of them) cast one of these spells: Thunder, Fireball, Ice
    // Spear (CSkillUseItemManaForming::_IsValidSkillId). Their use check and splash are the spell's.
    constexpr auto manaFormingClass = "CSkillUseItemManaForming";
    constexpr uint16_t manaFormingSpells[] = { 30102, 30202, 30302 };
    // Wand Slash reaches melee reach plus this (CSkillWandSlash::_GetMeleeRange).
    constexpr auto wandSlashClass = "CSkillWandSlash";
    constexpr float wandSlashRange = 50.0f;

    // core::ESkillType of skills that hit with your weapon: melee and ranged.
    constexpr uint32_t skillMelee = 1;
    constexpr uint32_t skillRanged = 2;
    // core::EAttackType of what you're holding: melee, or a ranged weapon that can shoot.
    constexpr uint32_t attackMelee = 1;
    constexpr uint32_t attackRanged = 2;

    // Where the character keeps its skill manager, and the virtual giving its parameters
    // (core::IParameter). 700.2 x64: skillMgr field +0xB8 (old 0x90); parameter vtable slot 0x70
    // (index 14, old x86 byte 0x38; evidence CSkillRush::GetSkillUsable calls [char+0x70]).
    constexpr uintptr_t characterSkillMgr = 0xB8;
    constexpr uintptr_t characterParameterSlot = 0x70;  // byte offset into CCharacter vtable

    // The ring: how many steps around, and how far you move before the ground under it is looked
    // at again (it moves with you in between).
    constexpr int ringSteps = 72;
    constexpr float rebuildDistance = 16.0f;

    // How a range is measured against a target: not by its size, by melee reach (your weapon), or
    // by melee reach plus Windmill's own.
    enum class Reach {
        Plain,
        Melee,
        Windmill,
    };

    // A skill context as core::SSkillContext lays it out: the character, whether the skill state
    // is set, and the character's state (rank) for the skill.
    struct SkillContext {
        void* me;
        bool hasState;
        void* state;
    };

    // A skill class's range function: where it is, whether it gives a float (or an unsigned
    // whole number), and whether it also takes the target (whose size it adds).
    struct RangeFunction {
        uintptr_t address;
        bool isFloat;
        bool takesTarget;
        bool isWarp;
        // Whether it's an area around you (see areaFunctions).
        bool isArea;
        bool addsBonus;
        // The wand kind that adds wandRange (null for none).
        const wchar_t* wandTag;
        // Whether the range is the skill's splash radius.
        bool isSplash;
        // Added to the range (see rangeAdjustments).
        float adjustment;
    };

    using FindHandlerFn = void*(__thiscall*)(void* skillMgr, uint16_t skill);
    using FindSkillFn = void*(__thiscall*)(void* skillMgr, uint16_t skill);
    using GetCurrentSkillFn = uint16_t(__thiscall*)(void* skillMgr, int alternative);
    using SplashRadiusFn = uint32_t(__thiscall*)(void* skillMgr, uint16_t skill);
    using AttackTypeFn = uint32_t(__thiscall*)(void* character, float* range);
    using MeleeRangeFn = float(__cdecl*)(void* me, void* target);
    using RangedBonusFn = float(__cdecl*)(uint64_t me, uint64_t target, float range);
    using SkillDescMgrFn = void*(__cdecl*)();
    using SkillDescReadyFn = bool(__thiscall*)(void* mgr);
    using FindSkillDescFn = const void*(__thiscall*)(void* mgr, uint32_t skill, uint32_t race);
    using DescFloatFn = float(__thiscall*)(const void* desc);
    using DescValueFn = uint32_t(__thiscall*)(const void* desc);
    using ParameterFn = void*(__thiscall*)(void* character);
    using RaceTypeFn = uint32_t(__thiscall*)(void* parameter);
    using StateMgrFn = void*(__thiscall*)(void* character);
    using IsUsingWandFn = bool(__thiscall*)(void* stateMgr);
    using ValidWeaponFn = void*(__thiscall*)(void* character, uint32_t kind);
    using ItemHasTagFn = bool(__thiscall*)(void* item, const wchar_t* tag);
    using LevelDescFn = const uint8_t*(__thiscall*)(void* handler, SkillContext* context);

    static GetCurrentSkillFn g_getCurrentSkill{ nullptr };
    static FindHandlerFn g_findHandler{ nullptr };
    static FindSkillFn g_findSkill{ nullptr };
    // Skill.dll's range functions by "function@class", read from its export table.
    static std::unordered_map<std::string, RangeFunction> g_rangeExports{};
    // Each skill's class range function (address 0 when it has none), looked up once.
    static std::unordered_map<uint16_t, RangeFunction> g_skillRanges{};
    static SplashRadiusFn g_splashRadius{ nullptr };
    static AttackTypeFn g_attackType{ nullptr };
    static MeleeRangeFn g_meleeRange{ nullptr };
    static RangedBonusFn g_rangedBonus{ nullptr };
    static SkillDescMgrFn g_skillDescMgr{ nullptr };
    static SkillDescReadyFn g_skillDescReady{ nullptr };
    static FindSkillDescFn g_findSkillDesc{ nullptr };
    static DescFloatFn g_targetRange{ nullptr };
    static DescValueFn g_skillType{ nullptr };
    static RaceTypeFn g_raceType{ nullptr };
    static IsUsingWandFn g_isUsingWand{ nullptr };
    static ValidWeaponFn g_validWeapon{ nullptr };
    static ItemHasTagFn g_itemHasTag{ nullptr };
    static LevelDescFn g_levelDesc{ nullptr };
    // CSkillUseItemManaForming::_GetCurrentSkillId and _GetCurrentSkillHandler (Skill.dll): the spell a
    // loaded crystal casts, and its handler with a context at the crystal's level.
    static uintptr_t g_manaFormingSpell{ 0 };
    static uintptr_t g_manaFormingHandler{ 0 };
    // Where a skill class's splash radius is in its virtual table (ISkillHandler::GetSplashRadius).
    // 700.2 x64: index 121 = byte offset 0x3C8 (old x86 byte 0x1E4; verified in Standard.dll's
    // ISkillHandler vtable: 0x1802F7418 + 121*8 = 0x1802F77E0 -> 0x1801C02E8).
    constexpr uintptr_t splashRadiusSlot = 0x3C8;

    static bool isReady() {
        return g_getCurrentSkill != nullptr && g_findHandler != nullptr && g_findSkill != nullptr &&
            g_splashRadius != nullptr && g_attackType != nullptr && g_meleeRange != nullptr &&
            g_rangedBonus != nullptr && g_skillDescMgr != nullptr &&
            g_findSkillDesc != nullptr && g_targetRange != nullptr && g_skillType != nullptr;
    }

    static uint64_t localId() {
        return ground::localId();
    }

    static void* skillMgrOf(void* character) {
        return *(void**)((uintptr_t)character + characterSkillMgr);
    }

    // The skill the character has loaded, or 0.
    static uint16_t currentSkill(void* character) {
        __try {
            auto skillMgr = skillMgrOf(character);

            return skillMgr != nullptr ? g_getCurrentSkill(skillMgr, -1) : 0;
        }
        __except (EXCEPTION_EXECUTE_HANDLER) {
            return 0;
        }
    }

    // The skill's cast range (skillinfo's TargetRange) and type, from the game's skill data.
    static bool readSkill(void* character, uint16_t skill, float& targetRange, uint32_t& type) {
        __try {
            auto mgr = g_skillDescMgr();

            // 605.0 dropped the ?IsInitialized@CSkillDescMgr@@QBE_NXZ export (it was just
            // `mov al,[ecx]; ret`); the flag is still byte 0 (StartUp sets it, CleanUp checks it).
            if (mgr == nullptr || !(g_skillDescReady ? g_skillDescReady(mgr) : *(uint8_t*)mgr != 0)) {
                return false;
            }

            // The game keeps a table per race (human, elf, giant): race-only skills (Elven Missile,
            // Giant Full Swing...) are only in theirs. Your race's, then the human one.
            auto race = 0u;

            if (g_raceType != nullptr) {
                auto vtable = *(uintptr_t**)character;
                auto parameter = ((ParameterFn)vtable[characterParameterSlot / sizeof(uintptr_t)])(character);

                race = parameter != nullptr ? g_raceType(parameter) : 0;
            }

            auto desc = g_findSkillDesc(mgr, skill, race);

            if (desc == nullptr && race != 0) {
                desc = g_findSkillDesc(mgr, skill, 0);
            }

            if (desc == nullptr) {
                return false;
            }

            targetRange = g_targetRange(desc);
            type = g_skillType(desc);

            return true;
        }
        __except (EXCEPTION_EXECUTE_HANDLER) {
            return false;
        }
    }

    // The game's area radius for a skill whose area is around you (ISkillMgr::GetSplashRadius).
    static float areaRadius(void* character, uint16_t skill) {
        __try {
            auto skillMgr = skillMgrOf(character);

            return skillMgr != nullptr ? (float)g_splashRadius(skillMgr, skill) : 0.0f;
        }
        __except (EXCEPTION_EXECUTE_HANDLER) {
            return 0.0f;
        }
    }

    // How far your weapon reaches, as the game's attack cursor works it out: a ranged weapon's
    // effective range plus your ranged bonus, or melee reach against someone your size.
    static float weaponReach(void* character, const char*& kind, Reach& reach) {
        __try {
            float range{};
            auto type = g_attackType(character, &range);

            if (type == attackRanged) {
                kind = "ranged weapon reach";

                return range + g_rangedBonus(localId(), 0, 0.0f);
            }

            if (type == attackMelee) {
                kind = "melee reach";
                reach = Reach::Melee;

                return g_meleeRange(character, character);
            }
        }
        __except (EXCEPTION_EXECUTE_HANDLER) {
        }

        return 0.0f;
    }

    // Reads Skill.dll's export table for the range functions (there are more names than some tools
    // list, so it's read directly).
    static void readRangeExports(HMODULE module) {
        auto base = (uintptr_t)module;
        auto dos = (IMAGE_DOS_HEADER*)base;
        auto nt = (IMAGE_NT_HEADERS*)(base + dos->e_lfanew);
        auto& dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXPORT];

        if (dir.VirtualAddress == 0) {
            return;
        }

        auto exports = (IMAGE_EXPORT_DIRECTORY*)(base + dir.VirtualAddress);
        auto names = (uint32_t*)(base + exports->AddressOfNames);
        auto ordinals = (uint16_t*)(base + exports->AddressOfNameOrdinals);
        auto functions = (uint32_t*)(base + exports->AddressOfFunctions);

        for (DWORD i = 0; i < exports->NumberOfNames; ++i) {
            std::string name = (const char*)(base + names[i]);

            for (auto function : rangeFunctions) {
                auto prefix = std::string{ "?" } + function + "@";

                if (name.compare(0, prefix.size(), prefix) != 0) {
                    continue;
                }

                // ?function@class@core@@ then access, const and calling letters, then the return
                // type: M is float, K unsigned long (?B is const). 700.2 x64 names have four
                // access/calling letters after @@ (QAE -> QEAA, QBE -> QEBA; old x86 had three).
                auto classEnd = name.find("@core@@", prefix.size());

                if (classEnd == std::string::npos || name.size() < classEnd + 7 + 5) {
                    break;
                }

                std::string type{};
                bool matchedType = false;

                for (size_t skip : { size_t{ 4 }, size_t{ 3 } }) {
                    auto candidate = name.substr(classEnd + 7 + skip);

                    if (candidate.compare(0, 2, "?B") == 0) {
                        candidate = candidate.substr(2);
                    }

                    if (!candidate.empty() && (candidate[0] == 'M' || candidate[0] == 'K')) {
                        type = candidate;
                        matchedType = true;
                        break;
                    }
                }

                if (!matchedType) {
                    break;
                }

                RangeFunction range{};

                range.address = base + functions[ordinals[i]];
                range.isFloat = type[0] == 'M';
                // 700.2 x64 pointer mangling: PAV -> PEAV (and PEBV for const pointers).
                range.takesTarget = name.find("PEAVICharacter@") != std::string::npos ||
                    name.find("PEBVICharacter@") != std::string::npos ||
                    name.find("PAVICharacter@") != std::string::npos;
                for (auto warp : warpFunctions) {
                    range.isWarp = range.isWarp || strcmp(function, warp) == 0;
                }

                for (auto area : areaFunctions) {
                    range.isArea = range.isArea || strcmp(function, area) == 0;
                }

                g_rangeExports[std::string{ function } + "@" + name.substr(prefix.size(), classEnd - prefix.size())] = range;
                break;
            }
        }
    }

    // The class name of a skill handler (CSkillWaterCannon...), from its type information.
    // 700.2 x64 RTTI: the COL pointer sits 8 bytes before the vtable's first entry; COL holds
    // 32-bit RVAs (+12 = TypeDescriptor), and the TypeDescriptor's name is inline at +0x10.
    // (Old x86 read vtable[-1], +12 absolute pointer, name at +8.)
    static bool handlerClass(void* handler, char* out, size_t size) {
        __try {
            auto vtable = *(uintptr_t**)handler;

            if (vtable == nullptr) {
                return false;
            }

            auto locator = *(uintptr_t*)((uintptr_t)vtable - sizeof(uintptr_t));

            if (locator == 0) {
                return false;
            }

            auto typeRva = *(uint32_t*)(locator + 12);

            if (typeRva == 0) {
                return false;
            }

            HMODULE module{};

            if (!GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCSTR)handler, &module) || module == nullptr) {
                return false;
            }

            auto name = (const char*)((uintptr_t)module + typeRva + 0x10);

            // ".?AVCSkillWaterCannon@core@@"
            if (strncmp(name, ".?AV", 4) != 0) {
                return false;
            }

            auto start = name + 4;
            auto end = strchr(start, '@');

            if (end == nullptr || (size_t)(end - start) + 1 > size) {
                return false;
            }

            memcpy(out, start, end - start);
            out[end - start] = 0;

            return true;
        }
        __except (EXCEPTION_EXECUTE_HANDLER) {
            return false;
        }
    }

    static void* handlerOf(void* character, uint16_t skill) {
        __try {
            auto skillMgr = skillMgrOf(character);

            return skillMgr != nullptr ? g_findHandler(skillMgr, skill) : nullptr;
        }
        __except (EXCEPTION_EXECUTE_HANDLER) {
            return nullptr;
        }
    }

    // The skill's class range function, if it has one, and whether its range gets the ranged bonus.
    static RangeFunction rangeFunctionOf(void* character, uint16_t skill) {
        auto found = g_skillRanges.find(skill);

        if (found != g_skillRanges.end()) {
            return found->second;
        }

        RangeFunction range{};
        char name[96]{};
        auto handler = handlerOf(character, skill);

        if (handler != nullptr && handlerClass(handler, name, sizeof(name))) {
            for (auto function : rangeFunctions) {
                auto it = g_rangeExports.find(std::string{ function } + "@" + name);

                if (it != g_rangeExports.end()) {
                    range = it->second;
                    break;
                }
            }

            for (auto bonusClass : rangedBonusClasses) {
                if (strcmp(name, bonusClass) == 0) {
                    range.addsBonus = true;
                }
            }

            for (auto& wand : wandBonuses) {
                if (strcmp(name, wand.className) == 0) {
                    range.wandTag = wand.wandTag;
                }
            }

            for (auto splashClass : splashRangeClasses) {
                if (strcmp(name, splashClass) == 0) {
                    range.isSplash = true;
                }
            }

            for (auto& adjustment : rangeAdjustments) {
                if (strcmp(name, adjustment.className) == 0) {
                    range.adjustment = adjustment.amount;
                }
            }
        }

        g_skillRanges[skill] = range;

        return range;
    }

    // Calls a class range function for your character (and you as the target, when it takes one).
    static float callRangeFunction(void* character, uint16_t skill, const RangeFunction& range) {
        using FloatFn = float(__thiscall*)(void* handler, SkillContext* context);
        using FloatTargetFn = float(__thiscall*)(void* handler, SkillContext* context, void* target);
        using WholeFn = uint32_t(__thiscall*)(void* handler, SkillContext* context);
        using WholeTargetFn = uint32_t(__thiscall*)(void* handler, SkillContext* context, void* target);

        __try {
            auto skillMgr = skillMgrOf(character);
            auto handler = skillMgr != nullptr ? g_findHandler(skillMgr, skill) : nullptr;
            auto state = skillMgr != nullptr ? g_findSkill(skillMgr, skill) : nullptr;

            if (handler == nullptr || state == nullptr) {
                return 0.0f;
            }

            SkillContext context{ character, true, state };

            if (range.isFloat) {
                return range.takesTarget ? ((FloatTargetFn)range.address)(handler, &context, character)
                    : ((FloatFn)range.address)(handler, &context);
            }

            return (float)(range.takesTarget ? ((WholeTargetFn)range.address)(handler, &context, character)
                : ((WholeFn)range.address)(handler, &context));
        }
        __except (EXCEPTION_EXECUTE_HANDLER) {
            return 0.0f;
        }
    }

    // Your ranged bonus range (items like a Tower Cylinder, and conditions), as the skills add it.
    static float rangedBonus() {
        __try {
            return g_rangedBonus(localId(), 0, 0.0f);
        }
        __except (EXCEPTION_EXECUTE_HANDLER) {
            return 0.0f;
        }
    }

    // Whether the skill's class (Skill.dll) is the one named.
    static bool isClass(void* character, uint16_t skill, const char* className) {
        char name[96]{};
        auto handler = handlerOf(character, skill);

        return handler != nullptr && handlerClass(handler, name, sizeof(name)) && strcmp(name, className) == 0;
    }

    // Whether the skill's class is Windmill's (its reach counts the target's size).
    static bool isWindmill(void* character, uint16_t skill) {
        for (auto windmill : windmillClasses) {
            if (isClass(character, skill, windmill)) {
                return true;
            }
        }

        return false;
    }

    // Melee reach against someone your size.
    static float meleeReachOf(void* character) {
        __try {
            return g_meleeRange(character, character);
        }
        __except (EXCEPTION_EXECUTE_HANDLER) {
            return 0.0f;
        }
    }

    // A number from the skill's data for your rank (core::SSkillLevelDesc), at the offset; 0 if none.
    static float levelValue(void* character, uint16_t skill, uintptr_t offset) {
        if (g_levelDesc == nullptr) {
            return 0.0f;
        }

        __try {
            auto skillMgr = skillMgrOf(character);
            auto handler = skillMgr != nullptr ? g_findHandler(skillMgr, skill) : nullptr;
            auto state = skillMgr != nullptr ? g_findSkill(skillMgr, skill) : nullptr;

            if (handler == nullptr || state == nullptr) {
                return 0.0f;
            }

            SkillContext context{ character, true, state };
            auto level = g_levelDesc(handler, &context);
            auto value = level != nullptr ? *(const float*)(level + offset) : 0.0f;

            return isfinite(value) && value > 0.0f ? value : 0.0f;
        }
        __except (EXCEPTION_EXECUTE_HANDLER) {
            return 0.0f;
        }
    }

    float SkillRange::levelValueAt(void* character, uint16_t skill, uintptr_t offset) {
        return isReady() && character != nullptr ? levelValue(character, skill, offset) : 0.0f;
    }

    // Whether you're using a wand of the kind (its tag), as the bolts' use checks ask: your state says
    // you're using a wand, and your current weapon has the tag.
    static bool isUsingWand(void* character, const wchar_t* tag) {
        if (g_isUsingWand == nullptr || g_validWeapon == nullptr || g_itemHasTag == nullptr) {
            return false;
        }

        __try {
            auto vtable = *(uintptr_t**)character;
            auto stateMgr = ((StateMgrFn)vtable[characterStateMgrSlot / sizeof(uintptr_t)])(character);

            if (stateMgr == nullptr || !g_isUsingWand(stateMgr)) {
                return false;
            }

            auto weapon = g_validWeapon(character, mainWeapon);

            return weapon != nullptr && g_itemHasTag(weapon, tag);
        }
        __except (EXCEPTION_EXECUTE_HANDLER) {
            return false;
        }
    }

    // The spell a mana forming crystal casts (Thunder, Fireball or Ice Spear), while its skill is the
    // one loaded (CSkillUseItemManaForming::_GetCurrentSkillId); 0 if the skill isn't one.
    static uint16_t wrappedSpell(void* character, uint16_t skill) {
        using SkillIdFn = uint16_t(__thiscall*)(void* handler, SkillContext* context);

        if (g_manaFormingSpell == 0 || !isClass(character, skill, manaFormingClass)) {
            return 0;
        }

        __try {
            auto skillMgr = skillMgrOf(character);
            auto handler = skillMgr != nullptr ? g_findHandler(skillMgr, skill) : nullptr;
            auto state = skillMgr != nullptr ? g_findSkill(skillMgr, skill) : nullptr;

            if (handler == nullptr || state == nullptr) {
                return 0;
            }

            SkillContext context{ character, true, state };
            auto spell = ((SkillIdFn)g_manaFormingSpell)(handler, &context);

            for (auto valid : manaFormingSpells) {
                if (spell == valid) {
                    return spell;
                }
            }
        }
        __except (EXCEPTION_EXECUTE_HANDLER) {
        }

        return 0;
    }

    // How far the loaded skill (or, with none, your weapon) reaches, what kind of range it is, how
    // it's measured against a target, and (isWeapon) whether it's just your weapon's reach.
    static float rangeFor(void* character, uint16_t skill, bool showWeapon, const char*& kind, Reach& reach,
        bool* isWeapon = nullptr) {
        kind = "";
        reach = Reach::Plain;

        if (isWeapon != nullptr) {
            *isWeapon = false;
        }

        if (skill == 0) {
            if (isWeapon != nullptr) {
                *isWeapon = showWeapon;
            }

            return showWeapon ? weaponReach(character, kind, reach) : 0.0f;
        }

        // A mana forming crystal's use check is its spell's (with the spell's range, bonuses and wand).
        if (auto spell = wrappedSpell(character, skill)) {
            skill = spell;
        }

        for (auto area : areaAroundYou) {
            if (skill == area) {
                kind = "area around you";

                if (isWindmill(character, skill)) {
                    reach = Reach::Windmill;
                }

                return areaRadius(character, skill);
            }
        }

        // Charge: melee reach plus its longest dash.
        if (isClass(character, skill, assaultClass)) {
            auto melee = meleeReachOf(character);
            auto dash = levelValue(character, skill, levelAssaultMaxDash);

            kind = "melee reach + Charge's dash";
            reach = Reach::Melee;

            return melee > 0.0f ? melee + dash : 0.0f;
        }

        // Wand Slash (Blaze): melee reach plus its own.
        if (isClass(character, skill, wandSlashClass)) {
            auto melee = meleeReachOf(character);

            kind = "melee reach + Wand Slash's";
            reach = Reach::Melee;

            return melee > 0.0f ? melee + wandSlashRange : 0.0f;
        }

        float targetRange{};
        uint32_t type{};

        if (!readSkill(character, skill, targetRange, type)) {
            return 0.0f;
        }

        // The skill's own range for your rank (Water Cannon, Wind Blast, Final Hit's warp...), or
        // else its range in the skill data (bolts, Fireball, Healing, First Aid...).
        auto function = rangeFunctionOf(character, skill);
        auto range = function.isSplash ? areaRadius(character, skill) :
            (function.address != 0 ? callRangeFunction(character, skill, function) : targetRange);

        if (range > 0.0f) {
            auto wand = function.wandTag != nullptr && isUsingWand(character, function.wandTag) ? wandRange : 0.0f;

            if (function.isWarp) {
                kind = "teleport range";
            }
            else if (function.isArea) {
                kind = "area around you";
            }
            else if (wand > 0.0f) {
                kind = function.addsBonus ? "cast range, with ranged bonus and wand" : "cast range, with wand";
            }
            else {
                kind = function.addsBonus ? "cast range, with ranged bonus" : "cast range";
            }

            return range + (function.addsBonus ? rangedBonus() : 0.0f) + wand + function.adjustment;
        }

        // Attack skills that hit with your weapon: Smash, Magnum Shot...
        if (type == skillMelee || type == skillRanged) {
            if (isWeapon != nullptr) {
                *isWeapon = true;
            }

            return weaponReach(character, kind, reach);
        }

        // Anything else (Mana Shield, Meditation...) has no range.
        return 0.0f;
    }

    // Whether Skill Range leaves the skill without a ring (see noRingSkills).
    static bool hasNoRing(void* character, uint16_t skill) {
        for (auto none : noRingSkills) {
            if (skill == none) {
                return true;
            }
        }

        for (auto name : noRingClasses) {
            if (isClass(character, skill, name)) {
                return true;
            }
        }

        return false;
    }

    // The ring drawn for a range: against a target, melee reach depends on both sizes (see
    // ground::meleeReach). The game's own numbers here are against a target your size (your weapon)
    // or of the usual size (Windmill's area). The ring is measured instead to the edge of a target's
    // hurtbox (half its size, or more for big ones; see Hurtboxes), so your part of it is half your
    // size: the ring touching a hurtbox (or a target's body) is then exactly in reach. Always, so the
    // ring is the same size whether Hurtboxes is on or not.
    static float ringFor(void* character, float radius, Reach reach, bool& isToEdge) {
        isToEdge = false;

        if (radius <= 0.0f || reach == Reach::Plain) {
            return radius;
        }

        auto size = ground::attackSize(character);

        if (size <= 0.0f) {
            return radius;
        }

        isToEdge = true;

        // Melee reach against your size is your whole size (plus what the skill adds: Charge's dash,
        // Blaze's 50); to a hurtbox's edge, your part of it is half.
        if (reach == Reach::Melee) {
            return radius - size * 0.5f;
        }

        // Windmill's area is its reach against a character of the usual size. Hurtboxes only depend on
        // sizes, so the ring takes everything Windmill adds (its 150, a rank bonus, a race's own range):
        // the area less that character's hurtbox. Touching a hurtbox is then exactly in reach for
        // usual-size targets; with a percentage rank bonus, slightly short of it for big ones (the
        // safe side).
        return radius - (ground::meleeReach(size, defaultAttackSize) - size * 0.5f);
    }

    // Whether Skill Range's ring is your weapon's reach for the loaded skill, and whether it's on the
    // screen now (not waiting for its key).
    static bool g_drawingWeaponReach{ false };
    static bool g_isRingOnScreen{ false };

    RangeRing::RangeRing(float red, float green, float blue, float edge, float fill, float width)
        : m_defaults{ red, green, blue, edge, fill, width },
        m_color{ red, green, blue, 1.0f },
        m_edge{ edge },
        m_fill{ fill },
        m_width{ width },
        m_radius{ 0.0f },
        m_drawRadius{ 0.0f },
        m_isToEdge{ false },
        m_kind{ "" },
        m_disc{},
        m_offsetX{ 0.0f },
        m_offsetZ{ 0.0f }
    {
    }

    void RangeRing::show(float radius, float drawRadius, bool isToEdge, const char* kind) {
        m_radius = radius;
        m_drawRadius = drawRadius > 0.0f ? drawRadius : 0.0f;
        m_isToEdge = isToEdge;
        m_kind = kind;
    }

    void RangeRing::draw(ground::Painter& painter, void* character) {
        float x{};
        float y{};
        float z{};

        if (m_drawRadius <= 0.0f || !ground::feetPosition(character, x, y, z)) {
            return;
        }

        // The points on the ground are worked out again only when something changed.
        auto width = fminf(m_width, m_drawRadius * 0.5f);

        m_offsetX = x - m_disc.x;
        m_offsetZ = z - m_disc.z;

        if (m_disc.rim.empty() || fabsf(m_offsetX) >= rebuildDistance || fabsf(m_offsetZ) >= rebuildDistance ||
            m_drawRadius != m_disc.radius || width != m_disc.width) {
            // After a jump far away (a new map can reuse the terrain), the remembered ground is forgotten.
            if (fabsf(m_offsetX) > 3000.0f || fabsf(m_offsetZ) > 3000.0f) {
                ground::forgetHeights();
            }

            ground::buildDisc(m_disc, x, y, z, m_drawRadius, width, ringSteps);
            m_offsetX = 0.0f;
            m_offsetZ = 0.0f;
        }

        painter.draw(m_disc, m_offsetX, m_offsetZ, ground::color(m_color, m_edge), ground::color(m_color, m_fill));
    }

    void RangeRing::drawAt(ground::Painter& painter, ground::Disc& disc, float x, float y, float z, float radius) const {
        if (radius <= 0.0f) {
            return;
        }

        auto width = fminf(m_width, radius * 0.5f);
        auto dx = x - disc.x;
        auto dz = z - disc.z;

        if (disc.rim.empty() || fabsf(dx) >= rebuildDistance || fabsf(dz) >= rebuildDistance ||
            radius != disc.radius || width != disc.width) {
            ground::buildDisc(disc, x, y, z, radius, width, ringSteps);
            dx = 0.0f;
            dz = 0.0f;
        }

        painter.draw(disc, dx, dz, ground::color(m_color, m_edge), ground::color(m_color, m_fill));
    }

    void RangeRing::drawPieces(ground::Painter& painter, const ground::Quads& pieces) const {
        if (pieces.corners.empty()) {
            return;
        }

        painter.draw(pieces, 0.0f, 0.0f, ground::color(m_color, m_fill > 0.0f ? m_fill : m_edge * 0.3f));
    }

    void RangeRing::release() {
        if (m_disc.rim.capacity() != 0) {
            m_disc = ground::Disc{};
        }
    }

    void RangeRing::onUI(const char* id) {
        auto label = [&](const char* text) { return std::string{ text } + "##" + id; };

        ImGui::ColorEdit3(label("Colour").c_str(), m_color);
        ImGui::SliderFloat(label("Edge opacity").c_str(), &m_edge, 0.0f, 1.0f, "%.2f");
        ImGui::SliderFloat(label("Inside fill").c_str(), &m_fill, 0.0f, 1.0f, "%.2f");
        ImGui::TextDisabled("0 hides the edge or the inside.");
        ImGui::SliderFloat(label("Edge width").c_str(), &m_width, 4.0f, 80.0f, "%.0f");

        if (m_drawRadius > 0.0f) {
            if (m_isToEdge) {
                ImGui::TextDisabled("Showing %.0f (%s, to hurtbox edges; %.0f centre to centre).",
                    m_drawRadius, m_kind, m_radius);
            }
            else {
                ImGui::TextDisabled("Showing %.0f (%s).", m_drawRadius, m_kind);
            }
        }
    }

    void RangeRing::load(const Config& cfg, const std::string& prefix) {
        m_color[0] = cfg.get<float>(prefix + "ColorR").value_or(m_defaults[0]);
        m_color[1] = cfg.get<float>(prefix + "ColorG").value_or(m_defaults[1]);
        m_color[2] = cfg.get<float>(prefix + "ColorB").value_or(m_defaults[2]);
        m_color[3] = 1.0f;
        // Before there was an edge opacity, the colour's alpha was it.
        m_edge = cfg.get<float>(prefix + "EdgeOpacity").value_or(cfg.get<float>(prefix + "ColorA").value_or(m_defaults[3]));
        m_fill = cfg.get<float>(prefix + "Fill").value_or(m_defaults[4]);
        m_width = cfg.get<float>(prefix + "Width").value_or(m_defaults[5]);
    }

    void RangeRing::save(Config& cfg, const std::string& prefix) const {
        cfg.set<float>(prefix + "ColorR", m_color[0]);
        cfg.set<float>(prefix + "ColorG", m_color[1]);
        cfg.set<float>(prefix + "ColorB", m_color[2]);
        cfg.set<float>(prefix + "EdgeOpacity", m_edge);
        cfg.set<float>(prefix + "Fill", m_fill);
        cfg.set<float>(prefix + "Width", m_width);
    }

    HoldKey::HoldKey()
        : m_onlyWithKey{ false },
        m_key{}
    {
        m_key.hotkey = VK_CONTROL;
    }

    bool HoldKey::allows() const {
        if (!m_onlyWithKey) {
            return true;
        }

        auto key = m_key.hotkey != 0 ? m_key.hotkey : VK_CONTROL;
        DWORD process{ 0 };

        GetWindowThreadProcessId(GetForegroundWindow(), &process);

        return process == GetCurrentProcessId() && (GetAsyncKeyState(key) & 0x8000) != 0;
    }

    void HoldKey::onUI(const char* id) {
        auto label = std::string{ "Show only while holding a key##" } + id;

        ImGui::Checkbox(label.c_str(), &m_onlyWithKey);

        if (!m_onlyWithKey) {
            return;
        }

        label = std::string{ "Key##" } + id;
        m_key.Display(label.c_str(), ImVec2(ImGui::GetContentRegionAvail().x - 25.0f, 25.0f));

        // Either Ctrl, Shift or Alt (the picker sees the left or right one last); cleared, Ctrl.
        switch (m_key.hotkey) {
        case 0:
        case VK_LCONTROL: case VK_RCONTROL: m_key.hotkey = VK_CONTROL; break;
        case VK_LSHIFT: case VK_RSHIFT: m_key.hotkey = VK_SHIFT; break;
        case VK_LMENU: case VK_RMENU: m_key.hotkey = VK_MENU; break;
        default: break;
        }

        ImGui::TextDisabled("Ctrl by default (the game's targeting key). Click to change; Esc resets.");
    }

    void HoldKey::load(const Config& cfg, const std::string& prefix) {
        m_onlyWithKey = cfg.get<bool>(prefix + "OnlyWithKey").value_or(false);
        m_key.hotkey = cfg.get<int>(prefix + "Key").value_or(VK_CONTROL);
    }

    void HoldKey::save(Config& cfg, const std::string& prefix) const {
        cfg.set<bool>(prefix + "OnlyWithKey", m_onlyWithKey);
        cfg.set<int>(prefix + "Key", m_key.hotkey);
    }

    SkillRange::SkillRange()
        : m_isEnabled{ false },
        m_ring{ 0.35f, 0.85f, 1.0f, 0.9f, 0.2f, 14.0f },
        m_radiusSkill{ 0xFFFF },
        m_radiusTick{ 0 },
        m_isHooked{ false },
        m_isSettled{ false },
        m_waitLogged{ false }
    {
        // Standard.dll and Skill.dll are loaded by the game some time after Kanan starts, so the
        // exports may not be there yet: onFrame looks again until they are.
        resolve();
    }

    bool SkillRange::resolve() {
        if (m_isSettled) {
            return m_isHooked;
        }

        auto standard = GetModuleHandleA("Standard.dll");
        auto skillDll = GetModuleHandleA("Skill.dll");

        if (standard == nullptr || skillDll == nullptr) {
            if (!m_waitLogged) {
                m_waitLogged = true;
                log("[SkillRange] Standard.dll / Skill.dll aren't loaded yet; waiting for them to set up");
            }

            return false;
        }

        // Both are loaded: from here on a miss is the game's code having moved.
        m_isSettled = true;

        // 700.2 x64 export mangling: QAE -> QEAA / QBE -> QEBA, PAV -> PEAV, ?B -> ?A, and the
        // stdapi_* names are now real named exports (verified in Standard.dll / Skill.dll).
        g_getCurrentSkill = (GetCurrentSkillFn)GetProcAddress(standard,
            "?GetCurrentSkill@ISkillMgr@core@@QEBAGW4ESkillAlternativeType@2@@Z");
        g_splashRadius = (SplashRadiusFn)GetProcAddress(standard, "?GetSplashRadius@ISkillMgr@core@@QEBAKG@Z");
        g_findHandler = (FindHandlerFn)GetProcAddress(standard, "?FindHandler@ISkillMgr@core@@QEBAPEBVISkillHandler@2@G@Z");
        g_findSkill = (FindSkillFn)GetProcAddress(standard, "?FindSkill@ISkillMgr@core@@QEBAPEBUSSkillState@2@G@Z");
        g_attackType = (AttackTypeFn)GetProcAddress(standard,
            "?GetEquipedItemAttackType@ICharacter@core@@QEAA?AW4EAttackType@@PEAM@Z");
        g_meleeRange = (MeleeRangeFn)GetProcAddress(standard,
            "?stdapi_GetMeleeAttackRange@core@@YAMPEBVICharacter@1@0@Z");
        g_rangedBonus = (RangedBonusFn)GetProcAddress(standard, "?stdapi_GetRangedBonusAttackRange@core@@YAM_K0M@Z");
        g_skillDescMgr = (SkillDescMgrFn)GetProcAddress(standard, "?Instance@CSkillDescMgr@core@@SAAEAV12@XZ");
        // IsInitialized@CSkillDescMgr isn't exported in 700.2 (dropped since 605.0); readSkill reads
        // byte 0 of the manager instead.
        g_skillDescReady = nullptr;
        g_findSkillDesc = (FindSkillDescFn)GetProcAddress(standard,
            "?Find@CSkillDescMgr@core@@QEBAPEBUSSkillDesc@2@GW4ERaceType@@@Z");
        g_targetRange = (DescFloatFn)GetProcAddress(standard, "?GetTargetRange@SSkillDesc@core@@QEBAMXZ");
        g_skillType = (DescValueFn)GetProcAddress(standard, "?GetSkillType@SSkillDesc@core@@QEBA?AW4ESkillType@2@XZ");
        g_raceType = (RaceTypeFn)GetProcAddress(standard, "?GetRaceType@IParameter@core@@QEBA?AW4ERaceType@@XZ");
        g_isUsingWand = (IsUsingWandFn)GetProcAddress(standard, "?IsUsingWand@IStateMgr@core@@QEAA_NXZ");
        g_validWeapon = (ValidWeaponFn)GetProcAddress(standard,
            "?GetCurrentValidWeapon@ICharacter@core@@QEBAPEAVIItem@2@W4EWeaponParameterType@@@Z");
        g_itemHasTag = (ItemHasTagFn)GetProcAddress(standard, "?CheckFastStringID@IItem@core@@QEBA_NPEB_W@Z");
        g_levelDesc = (LevelDescFn)GetProcAddress(standard,
            "?GetCurLevelDesc@ISkillHandler@core@@QEBAPEBUSSkillLevelDesc@2@AEAUSSkillContext@2@@Z");

        readRangeExports(skillDll);
        g_manaFormingSpell = (uintptr_t)GetProcAddress(skillDll,
            "?_GetCurrentSkillId@CSkillUseItemManaForming@core@@AEBAGAEAUSSkillContext@2@@Z");
        g_manaFormingHandler = (uintptr_t)GetProcAddress(skillDll,
            "?_GetCurrentSkillHandler@CSkillUseItemManaForming@core@@AEBAPEBVISkillHandler@2@AEAUSSkillContext@2@0@Z");

        // Optional: what's missing here only turns part of the range working out off (the wand
        // bonus, the class-specific bits, Charge's dash...); the log says which, so a dropped export
        // is visible.
        const struct {
            uintptr_t value;
            const char* name;
        } optional[] = {
            { (uintptr_t)g_raceType, "GetRaceType@IParameter" },
            { (uintptr_t)g_isUsingWand, "IsUsingWand@IStateMgr" },
            { (uintptr_t)g_validWeapon, "GetCurrentValidWeapon@ICharacter" },
            { (uintptr_t)g_itemHasTag, "CheckFastStringID@IItem" },
            { (uintptr_t)g_levelDesc, "GetCurLevelDesc@ISkillHandler" },
            { g_manaFormingSpell, "_GetCurrentSkillId@CSkillUseItemManaForming" },
            { g_manaFormingHandler, "_GetCurrentSkillHandler@CSkillUseItemManaForming" },
        };

        for (auto& entry : optional) {
            if (entry.value == 0) {
                log("[SkillRange] Optional export not found: %s", entry.name);
            }
        }

        if (g_rangeExports.empty()) {
            log("[SkillRange] Skill.dll has no range functions by these names; skill data ranges only");
        }

        if (!isReady()) {
            log("[SkillRange] Missing: skill %d, ranges %d %d %d %d, skill data %d", g_getCurrentSkill != nullptr,
                g_splashRadius != nullptr, g_attackType != nullptr, g_meleeRange != nullptr, g_rangedBonus != nullptr,
                g_skillDescMgr != nullptr && g_findSkillDesc != nullptr &&
                g_targetRange != nullptr && g_skillType != nullptr);
            return false;
        }

        m_isHooked = ground::addDrawer(this);

        log("[SkillRange] %s (%u skill range functions)", m_isHooked ? "Ready" : "Failed to hook the ground drawing",
            (uint32_t)g_rangeExports.size());

        return m_isHooked;
    }

    SkillRange::~SkillRange() {
        if (m_isHooked) {
            ground::removeDrawer(this);
        }
    }

    SkillRange::Target SkillRange::loadedSkillTarget() {
        // Worked out again when the skill changes, and a few times a second (your weapon can change).
        static uint16_t s_skill{ 0xFFFF };
        static DWORD s_tick{ 0 };
        static Target s_target{ Target::None };

        if (!isReady()) {
            return Target::None;
        }

        auto character = ground::localCharacter();

        if (character == nullptr) {
            return Target::None;
        }

        auto skill = currentSkill(character);
        auto now = GetTickCount();

        if (skill == s_skill && s_tick != 0 && now - s_tick <= 250) {
            return s_target;
        }

        auto kind = "";
        auto reach = Reach::Plain;
        auto radius = rangeFor(character, skill, true, kind, reach);

        s_skill = skill;
        s_tick = now;
        s_target = radius <= 0.0f ? Target::None : (reach == Reach::Plain ? Target::Middle : Target::Size);

        return s_target;
    }

    bool SkillRange::weaponRing(void* character, float& radius, float& drawRadius, bool& isToEdge, const char*& kind) {
        if (!isReady()) {
            return false;
        }

        auto reach = Reach::Plain;

        kind = "";
        radius = weaponReach(character, kind, reach);
        drawRadius = ringFor(character, radius, reach, isToEdge);

        return radius > 0.0f;
    }

    bool SkillRange::isSkillLoaded(void* character) {
        return isReady() && currentSkill(character) != 0;
    }

    uint16_t SkillRange::loadedSkill(void* character) {
        return isReady() && character != nullptr ? currentSkill(character) : 0;
    }

    bool SkillRange::skillClass(void* character, uint16_t skill, char* out, size_t size) {
        auto handler = isReady() && character != nullptr ? handlerOf(character, skill) : nullptr;

        return handler != nullptr && handlerClass(handler, out, size);
    }

    float SkillRange::splashRadius(void* character, uint16_t skill) {
        return isReady() && character != nullptr ? areaRadius(character, skill) : 0.0f;
    }

    float SkillRange::callSkillFunction(void* character, uint16_t skill, uintptr_t address, bool isFloat) {
        if (!isReady() || character == nullptr || address == 0) {
            return 0.0f;
        }

        RangeFunction function{};

        function.address = address;
        function.isFloat = isFloat;

        auto value = callRangeFunction(character, skill, function);

        return isfinite(value) && value > 0.0f ? value : 0.0f;
    }

    uint16_t SkillRange::crystalSpell(void* character, uint16_t skill) {
        return isReady() && character != nullptr ? wrappedSpell(character, skill) : 0;
    }

    float SkillRange::crystalSpellValue(void* character, uint16_t skill, uintptr_t address, bool isFloat) {
        using HandlerFn = void*(__thiscall*)(void* handler, SkillContext* context, SkillContext* spell);
        using FloatFn = float(__thiscall*)(void* handler, SkillContext* context);
        using WholeFn = uint32_t(__thiscall*)(void* handler, SkillContext* context);

        if (!isReady() || character == nullptr || g_manaFormingHandler == 0 || wrappedSpell(character, skill) == 0) {
            return 0.0f;
        }

        __try {
            auto skillMgr = skillMgrOf(character);
            auto handler = skillMgr != nullptr ? g_findHandler(skillMgr, skill) : nullptr;
            auto state = skillMgr != nullptr ? g_findSkill(skillMgr, skill) : nullptr;

            if (handler == nullptr || state == nullptr) {
                return 0.0f;
            }

            // As the crystal's own functions do: its spell's handler, with a context at the crystal's level.
            SkillContext context{ character, true, state };
            SkillContext spell{};
            auto spellHandler = ((HandlerFn)g_manaFormingHandler)(handler, &context, &spell);

            if (spellHandler == nullptr) {
                return 0.0f;
            }

            float value{};

            if (address == 0) {
                auto vtable = *(uintptr_t**)spellHandler;

                value = (float)((WholeFn)vtable[splashRadiusSlot / sizeof(uintptr_t)])(spellHandler, &spell);
            }
            else {
                value = isFloat ? ((FloatFn)address)(spellHandler, &spell) : (float)((WholeFn)address)(spellHandler, &spell);
            }

            return isfinite(value) && value > 0.0f ? value : 0.0f;
        }
        __except (EXCEPTION_EXECUTE_HANDLER) {
            return 0.0f;
        }
    }

    bool SkillRange::isDrawingWeaponReach() {
        return g_drawingWeaponReach && g_isRingOnScreen;
    }

    void SkillRange::onFrame() {
        ground::onFrame();

        if (!m_isSettled) {
            resolve();
        }

        // Turned off: the ring's points are given back (they're made again when it's turned on).
        if (!m_isEnabled) {
            m_ring.release();
            m_ring.show(0.0f, 0.0f, false, "");
            g_drawingWeaponReach = false;
            g_isRingOnScreen = false;
        }
    }

    bool SkillRange::wantsToDraw() {
        return m_isEnabled;
    }

    void SkillRange::update(void* character) {
        auto skill = currentSkill(character);
        auto now = GetTickCount();

        if (skill == m_radiusSkill && m_radiusTick != 0 && now - m_radiusTick <= 250) {
            return;
        }

        const char* kind = "";
        auto reach = Reach::Plain;
        auto isWeapon = false;
        // Only the loaded skill's: your weapon's own ring is Weapon Range's.
        auto radius = hasNoRing(character, skill) ? 0.0f : rangeFor(character, skill, false, kind, reach, &isWeapon);
        auto isToEdge = false;
        auto drawRadius = ringFor(character, radius, reach, isToEdge);

        m_ring.show(radius, drawRadius, isToEdge, kind);
        m_radiusSkill = skill;
        m_radiusTick = now;
        g_drawingWeaponReach = radius > 0.0f && isWeapon;
    }

    void SkillRange::drawGround(ground::Painter& painter) {
        auto character = ground::localCharacter();

        if (character == nullptr) {
            return;
        }

        update(character);

        // Only while its key is held, if asked (it's still worked out, so it's ready the moment it is).
        g_isRingOnScreen = m_holdKey.allows();

        if (g_isRingOnScreen) {
            m_ring.draw(painter, character);
        }
    }

    void SkillRange::onUI() {
        if (!m_isHooked) {
            return;
        }

        if (ImGui::TreeNode("Skill Range")) {
            // All text here wraps at the window's edge (the grey notes too).
            ImGui::PushTextWrapPos(0.0f);
            ImGui::TextWrapped("A ring around you showing how far your loaded skill reaches.");
            ImGui::Spacing();
            ImGui::Checkbox("Enabled##SkillRange", &m_isEnabled);
            m_holdKey.onUI("SkillRange");
            m_ring.onUI("SkillRange");
            ImGui::PopTextWrapPos();
            ImGui::TreePop();
        }
    }

    void SkillRange::onConfigLoad(const Config& cfg) {
        m_isEnabled = cfg.get<bool>("SkillRange.Enabled").value_or(false);
        m_holdKey.load(cfg, "SkillRange.");
        m_ring.load(cfg, "SkillRange.");
    }

    void SkillRange::onConfigSave(Config& cfg) {
        cfg.set<bool>("SkillRange.Enabled", m_isEnabled);
        m_holdKey.save(cfg, "SkillRange.");
        m_ring.save(cfg, "SkillRange.");
    }
}

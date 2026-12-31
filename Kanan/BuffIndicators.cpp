#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <sstream>

#include <Windows.h>
#include <imgui.h>

#include <Scan.hpp>

#include "BuffIndicators.hpp"
#include "ChainCylinderTint.hpp"
#include "CharacterHook.hpp"
#include "GroundDrawing.hpp"
#include "Kanan.hpp"
#include "Log.hpp"
#include "MeditationTint.hpp"
#include "MusicBuffTracker.hpp"
#include "RainCloudTracker.hpp"

using namespace std;

namespace kanan {
    namespace {
        // Offsets on pleione::CCharacter, pleione::CInventory, and pleione::CAction (MabiPro G13 client).
        // 700.2 x64 vtable byte offsets (CCharacter vtable 0x18089e538):
        //   parameter getter = slot 14 (0x70) -> `mov rax,[rcx+0xA8]; ret` at 0x180127450 (the field
        //     itself is CCharacter+0xA8; matches SkillRange.cpp's 0x70 slot and EntityViewer's 0xA8);
        //   conditionMgr getter = slot 36 (0x120) -> `mov rax,[rcx+0xE0]; ret` at 0x1801274f8
        //     (same slot MusicBuffTracker uses; CCharacter field +0xE0).
        //   skillMgr is a plain field read, 700.2 CCharacter+0xB8 (was 0x90).
        constexpr uintptr_t characterParameterSlot = 0x70;
        constexpr uintptr_t characterSkillMgr = 0xB8;
        constexpr uintptr_t characterConditionMgrSlot = 0x120;
        // 700.2 x64: CCharacter::renderEntry is +0x2C8 (was 0x198). Verified in Pleione:
        // FUN_1801c3544 reads/replaces [character+0x2c8] (CCharacter render-entry setter).
        constexpr uintptr_t characterRenderEntryOffset = 0x2C8;
        // 700.2 x64: CInventory::ownerCharacter moved 0x28 -> 0x40 (new UseItemDefault
        // FUN_18034f0b8 reads the owning character at inv+0x40 throughout).
        constexpr uintptr_t inventoryOwnerOffset = 0x40;
        // 700.2 x64: CAction::character (the owning pleione::CCharacter*) is +0x48 (was 0x40).
        // Evidence: CAction ctor FUN_180225858 stores its character argument at [this+0x48]
        // (called as FUN_180225858(action, character) from FUN_1801c548a); the action item-sound
        // FUN_180226eec reads *(this+0x48) and passes it as the sound's 3D-position character.
        constexpr uintptr_t actionOwnerOffset = 0x48;

        // core::SConditionDesc offsets (Standard.dll), 700.2 x64. esl::CStringT<wchar_t> is a
        // single pointer (8 bytes) on x64, so each string field is 8-byte spaced. Verified in
        // CConditionDescMgr::LoadXML (Standard.dll 0x180009412): ConditionEngName -> [desc+0x10]
        // (lea rcx,[rax+0x10] @ 0x180009663), ConditionLocalName -> +0x18 (@ 0x18000969f),
        // Description -> +0x20 (@ 0x1800096d7), ImageFile -> +0x28 (@ 0x18000970f),
        // PositionX -> dword +0x30 (@ 0x180009750), PositionY -> dword +0x34 (@ 0x180009787),
        // DurationType -> dword +0x50 (@ 0x18000986a), DefaultDurationTime -> dword +0x54 (@ 0x1800098a1).
        // (606.1 x86 values were 0x0C / 0x10 / 0x14 / 0x18 / 0x1C / 0x20 / 0x30 / 0x34.)
        constexpr uintptr_t condEngNameOffset = 0x10;
        constexpr uintptr_t condLocalNameOffset = 0x18;
        constexpr uintptr_t condDescOffset = 0x20;
        constexpr uintptr_t condImageFileOffset = 0x28;
        constexpr uintptr_t condPosXOffset = 0x30;
        constexpr uintptr_t condPosYOffset = 0x34;
        constexpr uintptr_t condDurationTypeOffset = 0x50;
        constexpr uintptr_t condDefaultDurationOffset = 0x54;

        // core::SSkillDesc offsets (Standard.dll), 700.2 x64. Verified in:
        //   GetLocalName 0x1801abe24: `lea rdx,[rcx+0x10]` (SkillLocalName -> +0x10);
        //   GetImageFile 0x1801abe06: `lea rdx,[rcx+0x70]` (ImageFile -> +0x70);
        //   BuildDesc 0x1801b7328: PositionX -> dword [rcx+0x78] (@ 0x1801b7917),
        //                          PositionY -> dword [rcx+0x7c] (@ 0x1801b795f).
        // (606.1 x86 values were 0x08 / 0x48 / 0x4C / 0x50.)
        constexpr uintptr_t skillLocalNameOffset = 0x10;
        constexpr uintptr_t skillImageFileOffset = 0x70;
        constexpr uintptr_t skillXOffset = 0x78;
        constexpr uintptr_t skillYOffset = 0x7C;

        // SSkillLevelDesc Var1 offset, 700.2 x64: Var1..Var20 are contiguous floats starting at
        // +0x120 (Standard.dll FUN_1801b9779 writes Var1 -> [param+0x120], Var2 -> +0x124, ...,
        // Var14 -> +0x154; was 0xDC on 606.1 x86).
        constexpr uintptr_t skillLevelVar1Offset = 0x120;
        // Magic Shields (Fire/Ice/Lightning/Natural) duration offset in SSkillLevelDesc
        // (Var5, ms) = Var1 + 4*4 = 0x130 on 700.2 x64 (was 0xEC on 606.1 x86).
        constexpr uintptr_t magicShieldDurationOffset = 0x130;

        // Tracked special skill IDs.
        constexpr uint16_t cookingSkillId = 10020;
        constexpr uint16_t restorationSkillId = 30001; // Healing_Alpha (CSkillHealing)
        constexpr uint16_t hailstormSkillId = 30307;   // Hailstorm (CSkillBlizzardStrike)

        // Client-only overhead condition icons (Meditation=161, Chain Cylinder=162,
        // Restoration=163, Music Buff=164).
        constexpr uint32_t restorationConditionId = 163;
        constexpr CustomConditionSpec restorationConditionSpec{
            restorationConditionId,
            "Restoration",
            "Restoration",
            L"data/db/CharacterCondition_Restoration.xml",
            "data/gfx/image/gui_condition_restoration.dds",
            L"data/gfx/image/gui_icon_skill_002.dds",
            2, 6,
            true
        };

        // Playing Instrument (SkillID 10003): gui_icon_skill_000.dds cell (4, 0) (from db/skill/skillinfo.xml).
        constexpr uint32_t musicBuffConditionId = 164;
        constexpr CustomConditionSpec musicBuffConditionSpec{
            musicBuffConditionId,
            "Music Buff",
            "Music Buff",
            L"data/db/CharacterCondition_MusicBuff.xml",
            "data/gfx/image/gui_condition_musicbuff.dds",
            L"data/gfx/image/gui_icon_skill_000.dds",
            4, 0,
            true
        };

        // Number of conditions the client tracks (IDs 0..160). Unchanged on 700.2 x64:
        // Standard.dll CConditionDescMgr::LoadXML 0x180009412 has `cmp ecx, 0xA1` (161) at
        // 0x180009947 (bytes 81 F9 A1 00 00 00 7C 11) rejecting ConditionID >= 161.
        constexpr uint32_t conditionCount = 161;

        // Minimum icon size (px) and bar layout constants.
        constexpr float minIconSize = 24.0f;
        constexpr float maxIconSize = 64.0f;
        constexpr float barPad = 6.0f;
        constexpr float iconGap = 4.0f;

        // Verified 1-of-1 unique byte patterns in MabiPro 700.2 x64 Pleione.dll for food consumption hooks.
        // CInventory::UseItemDefault — Pleione 0x18034f0b8 (FUN_18034f0b8, 3826 bytes).
        constexpr auto useItemDefaultPattern =
            "55 41 57 41 56 41 55 41 54 56 57 53 48 81 EC C8 01 00 00 48 8D AC 24 80 00 00 00 "
            "48 C7 85 40 01 00 00 FE FF FF FF 4C 89 85 A0 00 00 00 48 89 D7 48 89 CE 48 89 D1 FF 15 ? ? ? ? 3D 46 64 01 00";
        // inventory item-use sound — Pleione 0x180351b5a (FUN_180351b5a, 250 bytes; ignores this).
        constexpr auto invPlayItemSoundPattern =
            "55 56 57 48 83 EC 30 48 8D 6C 24 30 48 C7 45 F8 FE FF FF FF 89 D1 FF 15 ? ? ? ? 48 85 C0 0F 84";
        // action item-use sound — Pleione 0x180226eec (FUN_180226eec, 275 bytes; keeps this in rsi).
        constexpr auto actionPlayItemSoundPattern =
            "55 56 57 53 48 83 EC 38 48 8D 6C 24 30 48 C7 45 00 FE FF FF FF 48 89 CE 89 D1 FF 15 ? ? ? ? 48 85 C0 0F 84";

        // esl::CStringT<wchar_t>: a single pointer.
        struct EslString {
            void* data;
        };

        // core::SSkillContext layout on 700.2 x64 (Standard.dll, sizeof 0x18):
        //   +0x00 ICharacter* me       — SSkillContext::Me 0x1801c5c16/0x1801c5c1a: return *(this)
        //   +0x08 bool hasState        — IsStateValid 0x1801b0806: return this[8]; ctor 0x1801c5c04
        //                                clears it; ISkillMgr::MakeSkillContext sets it to 1
        //   +0x10 SSkillState* state   — SkillState 0x1801c5c1e/0x1801c5c24: return *(this+0x10)
        // operator= 0x180102ae8 copies exactly these three fields (0x18 bytes total).
        struct SkillContext {
            void* me;
            bool hasState;
            void* state;
        };
        static_assert(sizeof(SkillContext) == 0x18, "core::SSkillContext x64 must be 24 bytes");

        // mint::CMessage on 700.2 x64 is 24 bytes (was 12 on x86): +0x00 vftable,
        // +0x08 uint32 reading offset, +0x10 data-block pointer.
        struct MintMessage {
            alignas(8) uint8_t storage[24];
        };
        static_assert(sizeof(MintMessage) == 24, "mint::CMessage x64 must be 24 bytes");
        // mint::CMessage::readingOffset is the uint32 at +0x08 (was +0x04 on x86). Evidence
        // (Mint.dll 700.2): ctor 0x180069ae0 clears dword [this+8]; ResetReadingOffset
        // 0x180005a0c writes 0 to [this+8]; SetReadingOffset 0x180005a18 sets [this+8];
        // GetReadingOffset (export 0x180007fda) returns *(uint32*)(this+8); ReadU64 0x180005db4
        // passes (uint*)(this+8) to FUN_180005a26, which reads and increments it.
        constexpr uintptr_t mintMessageReadingOffset = 0x08;

        using StringFromTextFn = EslString*(__thiscall*)(EslString* self, const wchar_t* text);
        using StringFreeFn = void(__thiscall*)(EslString* self);
        using StringContentFn = const wchar_t*(__thiscall*)(const void* self);
        using FileLoadFn = const uint8_t*(__thiscall*)(uintptr_t fs, const EslString* path, uint32_t* size, void* desc);
        using FileFreeFn = void(__thiscall*)(uintptr_t fs, const uint8_t* data);

        using GetPointerFn = void*(__thiscall*)(void* object);

        using ConditionGetFlagFn = uint64_t(__thiscall*)(void* condMgr, uint32_t wordIndex);
        using ConditionGetMetaFn = bool(__thiscall*)(void* condMgr, uint32_t condId, EslString* out);
        using ConditionFindFn = const void*(__thiscall*)(uintptr_t descMgr, uint32_t condId);

        using IsTurnedOnFn = bool(__thiscall*)(void* skillMgr, uint16_t skillId);
        using FindSkillFn = void*(__thiscall*)(void* skillMgr, uint16_t skillId);
        using GetSkillLevelFn = uint16_t(__thiscall*)(void* skillMgr, uint16_t skillId);
        using GetCurrentSkillFn = uint16_t(__thiscall*)(void* skillMgr, int alternative);
        using GetSkillProgressFn = int(__thiscall*)(void* skillMgr, uint16_t skillId);
        using GetStackLimitTimeFn = uint64_t(__thiscall*)(void* skillMgr, int alternative);
        using GetGlobalTimeFn = uint64_t(__cdecl*)();
        using SkillHandlerMgrFn = void*(__cdecl*)();
        using FindHandlerFn = void*(__thiscall*)(void* mgr, uint16_t skillId);
        using LevelDescFn = const void*(__thiscall*)(void* handler, SkillContext* ctx);

        using SkillDescMgrFn = void*(__cdecl*)();
        using SkillDescReadyFn = bool(__thiscall*)(void* mgr);
        using FindSkillDescFn = const void*(__thiscall*)(void* mgr, uint16_t skillId, uint32_t race);

        using RaceTypeFn = uint32_t(__thiscall*)(void* parameter);
        using ParamBoolFn = bool(__thiscall*)(const void* parameter);
        using ParamU16Fn = uint16_t(__thiscall*)(void* parameter);
        using ParamI16Fn = int16_t(__thiscall*)(void* parameter);
        using ParamFloatFn = float(__thiscall*)(void* parameter);
        using ParamWeaponI16Fn = int16_t(__thiscall*)(void* parameter, int weaponType);
        using ParamWeaponBoolFloatFn = float(__thiscall*)(void* parameter, int weaponType, bool flag);
        using ParamWeaponBoolI16Fn = int16_t(__thiscall*)(void* parameter, int weaponType, bool flag);
        using FeatureMatrixInstFn = void*(__cdecl*)();
        using FeatureIsEnableFn = bool(__thiscall*)(void* mgr, uint32_t feature);

        using SkillDurationFn = uint32_t(__thiscall*)(void* handler, SkillContext* ctx);
        using HailstormPrepareTimeFn = uint64_t(__thiscall*)(void* handler, SkillContext* ctx);
        using HailstormPhaseFn = uint8_t(__thiscall*)(void* handler, SkillContext* ctx);
        using MsgReadU64Fn = uint64_t(__thiscall*)(MintMessage* msg);
        using GetObjectIdFn = uint64_t(__thiscall*)(const void* obj);
        // 700.2 x64: Skill OnProcessing(this, SSkillContext*, CMessage*) — the by-value CMessage is
        // passed as a hidden pointer in r8 (Skill.dll 0x180090c40 decompile: CMessage *param_3).
        using HealingOnProcessingFn = void(__fastcall*)(void* handler, SkillContext* ctx, MintMessage* msg);

        using ItemGetClassIdFn = uint32_t(__thiscall*)(const void* item);
        using ItemGetQualityFn = int32_t(__thiscall*)(const void* item);
        using FindItemDbDescFn = const void*(__cdecl*)(uint32_t itemClassId);
        using ItemDescStrFn = const void*(__thiscall*)(const void* desc);

        // 700.2 x64: no `edx` filler argument on x64 hooks.
        using InvPlaySoundFn = void(__fastcall*)(void* inv, uint32_t itemClassId);
        using ActionPlaySoundFn = void(__fastcall*)(void* action, uint32_t itemClassId);
        using UseItemDefaultFn = uint64_t(__fastcall*)(void* inv, void* item, MintMessage* msg);

        struct GameFns {
            StringFromTextFn stringFromText{ nullptr };
            StringFreeFn stringFree{ nullptr };
            StringContentFn stringContent{ nullptr };
            uintptr_t fileSystem{ 0 };
            FileLoadFn fileLoad{ nullptr };
            FileFreeFn fileFree{ nullptr };

            uintptr_t conditionDescMgr{ 0 };
            ConditionFindFn conditionFind{ nullptr };
            ConditionGetFlagFn conditionGetFlag{ nullptr };

            IsTurnedOnFn isTurnedOn{ nullptr };
            FindSkillFn findSkill{ nullptr };
            GetSkillLevelFn getSkillLevel{ nullptr };
            GetCurrentSkillFn getCurrentSkill{ nullptr };
            GetSkillProgressFn getSkillProgress{ nullptr };
            GetStackLimitTimeFn getStackLimitTime{ nullptr };
            GetGlobalTimeFn getGlobalTime{ nullptr };
            SkillHandlerMgrFn skillHandlerMgr{ nullptr };
            FindHandlerFn findHandler{ nullptr };
            LevelDescFn getLevelDesc{ nullptr };

            SkillDescMgrFn skillDescMgr{ nullptr };
            SkillDescReadyFn skillDescReady{ nullptr };
            FindSkillDescFn findSkillDesc{ nullptr };

            RaceTypeFn raceType{ nullptr };
            ParamBoolFn isStatusDead{ nullptr };
            ParamU16Fn getRebirthCount{ nullptr };
            ParamU16Fn getAppearanceAge{ nullptr };
            ParamU16Fn getAge{ nullptr };
            FeatureMatrixInstFn featureMatrixInst{ nullptr };
            FeatureIsEnableFn featureIsEnable{ nullptr };

            ParamFloatFn getLifeMax{ nullptr };
            ParamFloatFn getManaMax{ nullptr };
            ParamFloatFn getStaminaMax{ nullptr };
            ParamFloatFn getStrength{ nullptr };
            ParamFloatFn getIntelligence{ nullptr };
            ParamFloatFn getDexterity{ nullptr };
            ParamFloatFn getWill{ nullptr };
            ParamFloatFn getLuck{ nullptr };
            ParamI16Fn getDefense{ nullptr };
            ParamFloatFn getProtect{ nullptr };
            ParamWeaponI16Fn getAttackMin{ nullptr };
            ParamWeaponI16Fn getAttackMax{ nullptr };
            ParamWeaponBoolFloatFn getCritical{ nullptr };
            ParamWeaponBoolI16Fn getRate{ nullptr };

            ParamFloatFn getCondStr{ nullptr };
            ParamFloatFn getCondInt{ nullptr };
            ParamFloatFn getCondDex{ nullptr };
            ParamFloatFn getCondWill{ nullptr };
            ParamFloatFn getCondLuck{ nullptr };

            ParamFloatFn getToxicStr{ nullptr };
            ParamFloatFn getToxicInt{ nullptr };
            ParamFloatFn getToxicDex{ nullptr };
            ParamFloatFn getToxicWill{ nullptr };
            ParamFloatFn getToxicLuck{ nullptr };

            SkillDurationFn durBerserk{ nullptr };
            SkillDurationFn durFinalHit{ nullptr };
            SkillDurationFn durFinalShot{ nullptr };
            SkillDurationFn durWindGuard{ nullptr };
            SkillDurationFn durDemigod{ nullptr };
            SkillDurationFn durHailstorm{ nullptr };
            HailstormPrepareTimeFn hailstormGetPrepareTime{ nullptr };
            HailstormPhaseFn hailstormGetCurrentPhase{ nullptr };
            HailstormPhaseFn hailstormGetMaxPhase{ nullptr };
            MsgReadU64Fn msgReadU64{ nullptr };
            GetObjectIdFn getObjectId{ nullptr };

            ItemGetClassIdFn itemGetClassId{ nullptr };
            ItemGetQualityFn itemGetQuality{ nullptr };
            FindItemDbDescFn findItemDbDesc{ nullptr };
            ItemDescStrFn itemDescGetName{ nullptr };
            ItemDescStrFn itemDescGetImageName{ nullptr };

            bool loaded{ false };
        };

        GameFns g_fns{};
        BuffIndicators* g_instance{ nullptr };
        uintptr_t g_origUseItemDefault{ 0 };
        InvPlaySoundFn g_origInvPlaySound{ nullptr };
        ActionPlaySoundFn g_origActionPlaySound{ nullptr };
        HealingOnProcessingFn g_origHealingOnProcessing{ nullptr };

        constexpr auto eslStringTmpl = "?$CStringT@_WVunicode_string_trait@esl@@Vunicode_string_implement@2@";

        // Skills that represent active combat buffs or persistent toggles on your character.
        struct TrackedSkillSpec {
            uint16_t skillId;
            const char* fallbackName;
            bool isToggle;      // Checked via ISkillMgr::IsTurnedOn
            bool isActiveSlot;  // Checked via ISkillMgr::GetCurrentSkill (0 or 1)
            bool isCombatBuff;  // True = CombatBuff category, false = Toggle category
            int suppressesCond; // Condition ID superseded by this skill (-1 if none)
        };

        constexpr TrackedSkillSpec trackedSkills[] = {
            // Timed active / toggle combat buffs
            { 22004, "Final Hit",         false, true,  true,  -1 },
            { 23030, "Final Shot",        false, true,  true,  -1 },
            { 23028, "Wind Guard",        false, true,  true,  -1 },
            { hailstormSkillId, "Hailstorm", false, true, true, -1 },
            { 20013, "Berserk",           true,  false, true, 130 },
            { 20014, "Berserk",           true,  false, true, 130 },
            { 45001, "Demigod",           true,  false, true,  78 },
            { 45008, "Wings of Eclipse",  true,  false, true,  -1 },
            { 40001, "Paladin",           true,  false, true,  -1 },
            { 41001, "Dark Knight",       true,  false, true,  -1 },
            { 43001, "Falcon",            true,  false, true,  -1 },
            { 44001, "Beast",             true,  false, true,  -1 },
            { 50017, "Shadow Cloak",      true,  false, true,  21 },
            // Persistent toggles
            { 30464, "Mana Shield",       true,  false, false, 59 },
            { 35015, "Chain Cylinder",    true,  false, false, -1 },
            { 30003, "Meditation",        true,  false, false, -1 },
            { 20007, "Full Swing",        true,  false, false, -1 },
            { 20008, "Final Smash",       true,  false, false, -1 },
            { 20009, "Fury of Bard",      true,  false, false, -1 },
        };

        // Magic shield conditions -> their corresponding skill ID (for 32x32 icon & rank duration).
        struct MagicShieldMap {
            uint32_t condId;
            uint16_t skillId;
            const char* name;
        };

        constexpr MagicShieldMap magicShields[] = {
            { 46, 30460, "Fire Magic Shield" },
            { 47, 30461, "Ice Magic Shield" },
            { 48, 30462, "Lightning Magic Shield" },
            { 49, 30463, "Natural Magic Shield" },
        };

        // Conditions that are debuffs/ailments.
        bool isDebuffCondition(uint32_t id) {
            switch (id) {
            case 0:   // Poison
            case 1:   // Deadly
            case 2:   // PotionToxicosis
            case 3:   // Paralyze
            case 4:   // Silence
            case 5:   // Stone
            case 6:   // Coward
            case 8:   // Confuse
            case 10:  // Slow
            case 12:  // Unlucky
            case 14:  // Explosive (10s)
            case 15:  // Explosive (30s)
            case 16:  // Mirage
            case 17:  // Weakness
            case 18:  // PVPPenalty
            case 19:  // Enervation
            case 20:  // Dark Knight Disarming
            case 26:  // NoChatting
            case 31:  // Weaken
            case 43:  // ManaWasting
            case 44:  // StaminaWasting
            case 50:  // Slow Moving
            case 55:  // Sulfur Poison
            case 56:  // Burn
            case 57:  // Freeze
            case 67:  // SkillConfusion
            case 69:  // Curse
            case 70:  // Blind
            case 71:  // Freeze no effect
            case 75:  // FailMacroCheck
            case 80:  // DoubleGorePainful
            case 82:  // ValentineUnhappy
            case 85:  // DumbTalking
            case 92:  // NoPotionFood
            case 118: // RavenAttacked
            case 121: // StatDownCurse
            case 129: // DamageCurse
            case 135: // DissolvingSoul
                return true;
            default:
                return false;
            }
        }

        // Conditions that are always-on passive/set/internal state flags (hidden unless requested).
        bool isPassiveOrInternalCondition(uint32_t id) {
            if (id >= 102 && id <= 115) { // DemiGod passive bonuses, Brionac/Bard/SpeedUp passives
                return true;
            }
            if (id >= 138 && id <= 152) { // *_enhance set effect flags
                return true;
            }
            switch (id) {
            case 13:  // Race Enchantment
            case 24:  // Notrade
            case 25:  // Follow
            case 27:  // Cutscene
            case 28:  // Ensemble
            case 37:  // PoisonImmune
            case 38:  // StoneImmune
            case 39:  // ManaSaving
            case 40:  // StaminaSaving
            case 41:  // ExplosionResistance
            case 42:  // StompResistance
            case 60:  // CherryTreeKit
            case 95:  // StandEffect
            case 100: // NameColorChange
            case 101: // Equipped
            case 117: // HeightAdjust
            case 119: // NuadhaPhaseChange
            case 120: // EnableAttackWithRider
            case 127: // ChattingColorChange
            case 131: // NuadhaSet
            case 132: // StageDungeonSpotLight
            case 154: // WearOpheliaGlove
            case 155: // PetFlyingBoost
            case 156: // TailingClaudius
            case 157: // PetTrainingKit
            case 158: // PetTrainingBoost
            case 159: // PetTrainingFlyingBoost
            case 160: // TodayShadowMissionComplete
                return true;
            default:
                return false;
            }
        }

        // Combat-related condition IDs (sorted under CombatBuffs instead of Boosts).
        bool isCombatCondition(uint32_t id) {
            switch (id) {
            case 7:   // Berserk
            case 21:  // Stealth
            case 23:  // Transparency
            case 29:  // Sharp Aiming
            case 30:  // Fast Casting
            case 46:  // Fire Magic Shield
            case 47:  // Ice Magic Shield
            case 48:  // Lightning Magic Shield
            case 49:  // Natural Magic Shield
            case 52:  // Dash
            case 53:  // FastAttack
            case 59:  // ManaShield
            case 61:  // Boost
            case 62:  // Fast Casting (timed)
            case 63:  // Boost Attack
            case 64:  // Half-Transparent
            case 78:  // DemiGod
            case 90:  // Berserk Effect
            case 93:  // PythonstoneBarrier
            case 116: // DemiGodImmune
            case 130: // Frenzy
            case 134: // OutOfBody
            case 153: // ArmorBearRoar
                return true;
            default:
                return false;
            }
        }

        string wideToUtf8(const wchar_t* wstr) {
            if (wstr == nullptr || wstr[0] == L'\0') {
                return {};
            }

            auto needed = WideCharToMultiByte(CP_UTF8, 0, wstr, -1, nullptr, 0, nullptr, nullptr);

            if (needed <= 1) {
                return {};
            }

            string out(needed - 1, '\0');
            WideCharToMultiByte(CP_UTF8, 0, wstr, -1, out.data(), needed, nullptr, nullptr);
            return out;
        }

        wstring utf8ToWide(const string& str) {
            if (str.empty()) {
                return {};
            }

            auto needed = MultiByteToWideChar(CP_UTF8, 0, str.c_str(), -1, nullptr, 0);

            if (needed <= 1) {
                return {};
            }

            wstring out(needed - 1, L'\0');
            MultiByteToWideChar(CP_UTF8, 0, str.c_str(), -1, out.data(), needed);
            return out;
        }

        string normalizeGamePath(string path) {
            for (auto& ch : path) {
                if (ch == '\\') {
                    ch = '/';
                }
                else {
                    ch = (char)tolower((unsigned char)ch);
                }
            }

            if (!path.empty() && path.rfind("data/", 0) != 0) {
                path = "data/" + path;
            }

            return path;
        }

        string makeFallbackTag(const string& name) {
            string tag;

            for (size_t i = 0; i < name.size() && tag.size() < 2; ++i) {
                if (i == 0 || name[i - 1] == ' ') {
                    if (isalnum((unsigned char)name[i])) {
                        tag.push_back((char)toupper((unsigned char)name[i]));
                    }
                }
            }

            if (tag.empty() && !name.empty()) {
                tag.push_back((char)toupper((unsigned char)name[0]));
            }

            return tag.empty() ? "?" : tag;
        }

        string formatShortTime(float seconds, bool isEstimate) {
            int s = (int)ceilf(max(0.0f, seconds));
            char buf[32]{};
            const char* pfx = isEstimate ? "~" : "";

            if (seconds > 0.0f && seconds < 10.0f && !isEstimate) {
                snprintf(buf, sizeof(buf), "%.1f", seconds);
            }
            else if (s < 60) {
                snprintf(buf, sizeof(buf), "%s%ds", pfx, s);
            }
            else if (s < 3600) {
                snprintf(buf, sizeof(buf), "%s%dm", pfx, (s + 59) / 60);
            }
            else {
                snprintf(buf, sizeof(buf), "%s%dh", pfx, s / 3600);
            }

            return buf;
        }

        string formatLongTime(float seconds, bool isEstimate) {
            int s = (int)ceilf(max(0.0f, seconds));
            char buf[48]{};
            const char* pfx = isEstimate ? "~" : "";

            if (s >= 3600) {
                snprintf(buf, sizeof(buf), "%s%d:%02d:%02d", pfx, s / 3600, (s % 3600) / 60, s % 60);
            }
            else {
                snprintf(buf, sizeof(buf), "%s%d:%02d", pfx, s / 60, s % 60);
            }

            return buf;
        }

        const char* foodParamDisplayName(const string& param) {
            if (param == "lifemax")         return "Max HP";
            if (param == "manamax")         return "Max MP";
            if (param == "staminamax")      return "Max Stamina";
            if (param == "str")             return "Str";
            if (param == "int")             return "Int";
            if (param == "dex")             return "Dex";
            if (param == "will")            return "Will";
            if (param == "luck")            return "Luck";
            if (param == "defence" || param == "defense") return "Defense";
            if (param == "protect")         return "Protection";
            if (param == "attackmin")       return "Min Damage";
            if (param == "attackmax")       return "Max Damage";
            if (param == "critical")        return "Critical";
            if (param == "life_recover")    return "HP Regen";
            if (param == "mana_recover")    return "MP Regen";
            if (param == "stamina_recover") return "Stamina Regen";
            if (param == "wound_recover")   return "Wound Regen";
            return param.c_str();
        }

        // ---- Lightweight XML attribute/tag helpers for data/db/itemdb.xml FoodEffectXML ----

        string unescapeXmlAttr(const string& in) {
            string out;
            out.reserve(in.size());

            for (size_t i = 0; i < in.size(); ++i) {
                if (in[i] == '&') {
                    if (in.compare(i, 4, "&lt;") == 0) { out.push_back('<'); i += 3; continue; }
                    if (in.compare(i, 4, "&gt;") == 0) { out.push_back('>'); i += 3; continue; }
                    if (in.compare(i, 6, "&quot;") == 0) { out.push_back('"'); i += 5; continue; }
                    if (in.compare(i, 5, "&amp;") == 0) { out.push_back('&'); i += 4; continue; }
                    if (in.compare(i, 6, "&apos;") == 0) { out.push_back('\''); i += 5; continue; }
                }
                else if (in[i] == '\\' && i + 1 < in.size() && in[i + 1] == 'n') {
                    out.push_back('\n');
                    ++i;
                    continue;
                }
                out.push_back(in[i]);
            }

            return out;
        }

        bool extractXmlAttr(const char* tagStart, const char* tagEnd, const char* attrName, string& outVal) {
            const size_t nameLen = strlen(attrName);
            const char* p = tagStart;

            while (p < tagEnd) {
                // Find attrName preceded by whitespace.
                const char* hit = nullptr;
                for (const char* q = p; q + nameLen < tagEnd; ++q) {
                    if (q > tagStart && !isspace((unsigned char)q[-1])) {
                        continue;
                    }
                    bool eq = true;
                    for (size_t k = 0; k < nameLen; ++k) {
                        if (tolower((unsigned char)q[k]) != tolower((unsigned char)attrName[k])) {
                            eq = false;
                            break;
                        }
                    }
                    if (eq) {
                        hit = q + nameLen;
                        break;
                    }
                }

                if (hit == nullptr) {
                    return false;
                }

                while (hit < tagEnd && isspace((unsigned char)*hit)) ++hit;
                if (hit >= tagEnd || *hit != '=') {
                    p = hit;
                    continue;
                }
                ++hit;
                while (hit < tagEnd && isspace((unsigned char)*hit)) ++hit;
                if (hit >= tagEnd || (*hit != '"' && *hit != '\'')) {
                    p = hit;
                    continue;
                }

                char quote = *hit++;
                const char* valStart = hit;
                while (hit < tagEnd && *hit != quote) ++hit;
                outVal.assign(valStart, hit);
                return true;
            }

            return false;
        }

        // ---- SEH-protected game memory helpers (kept free of C++ objects with destructors) ----

        static const wchar_t* readEslStringSafe(const void* eslStringPtr) {
            if (eslStringPtr == nullptr || g_fns.stringContent == nullptr) {
                return nullptr;
            }

            __try {
                return g_fns.stringContent(eslStringPtr);
            }
            __except (EXCEPTION_EXECUTE_HANDLER) {
                return nullptr;
            }
        }

        static bool readGameFileRaw(const wchar_t* path, const uint8_t*& outPtr, uint32_t& outSize) {
            outPtr = nullptr;
            outSize = 0;

            if (g_fns.fileSystem == 0 || g_fns.fileLoad == nullptr || g_fns.stringFromText == nullptr ||
                g_fns.stringFree == nullptr)
            {
                return false;
            }

            EslString eslPath{};

            __try {
                g_fns.stringFromText(&eslPath, path);
                outPtr = g_fns.fileLoad(g_fns.fileSystem, &eslPath, &outSize, nullptr);
                g_fns.stringFree(&eslPath);
                return outPtr != nullptr && outSize > 0;
            }
            __except (EXCEPTION_EXECUTE_HANDLER) {
                return false;
            }
        }

        static void freeGameFileRaw(const uint8_t* ptr) {
            if (ptr == nullptr || g_fns.fileSystem == 0 || g_fns.fileFree == nullptr) {
                return;
            }

            __try {
                g_fns.fileFree(g_fns.fileSystem, ptr);
            }
            __except (EXCEPTION_EXECUTE_HANDLER) {
            }
        }

        static void* readPtrSafe(const void* base, uintptr_t offset) {
            if (base == nullptr) {
                return nullptr;
            }

            __try {
                return *(void**)((uintptr_t)base + offset);
            }
            __except (EXCEPTION_EXECUTE_HANDLER) {
                return nullptr;
            }
        }

        static bool readItemClassAndQualitySafe(const void* item, uint32_t& outClassId, int32_t& outQuality) {
            outClassId = 0;
            outQuality = 50;

            if (item == nullptr || g_fns.itemGetClassId == nullptr) {
                return false;
            }

            __try {
                outClassId = g_fns.itemGetClassId(item);
                if (g_fns.itemGetQuality != nullptr) {
                    outQuality = g_fns.itemGetQuality(item);
                }
                return outClassId != 0;
            }
            __except (EXCEPTION_EXECUTE_HANDLER) {
                return false;
            }
        }

        static bool readItemDbNameAndImageSafe(uint32_t itemClassId, const wchar_t*& outName, const wchar_t*& outImage) {
            outName = nullptr;
            outImage = nullptr;

            if (itemClassId == 0 || g_fns.findItemDbDesc == nullptr) {
                return false;
            }

            __try {
                auto desc = g_fns.findItemDbDesc(itemClassId);
                if (desc == nullptr) {
                    return false;
                }

                if (g_fns.itemDescGetName != nullptr) {
                    auto nameStr = g_fns.itemDescGetName(desc);
                    outName = readEslStringSafe(nameStr);
                }
                if (g_fns.itemDescGetImageName != nullptr) {
                    auto imgStr = g_fns.itemDescGetImageName(desc);
                    outImage = readEslStringSafe(imgStr);
                }

                return outName != nullptr || outImage != nullptr;
            }
            __except (EXCEPTION_EXECUTE_HANDLER) {
                return false;
            }
        }

        static void* conditionMgrOf(void* character) {
            if (character == nullptr) {
                return nullptr;
            }

            __try {
                auto vtable = *(uintptr_t**)character;
                auto fn = (GetPointerFn)vtable[characterConditionMgrSlot / sizeof(uintptr_t)];
                return fn(character);
            }
            __except (EXCEPTION_EXECUTE_HANDLER) {
                return nullptr;
            }
        }

        static void* parameterOf(void* character) {
            if (character == nullptr) {
                return nullptr;
            }

            __try {
                auto vtable = *(uintptr_t**)character;
                auto fn = (GetPointerFn)vtable[characterParameterSlot / sizeof(uintptr_t)];
                return fn(character);
            }
            __except (EXCEPTION_EXECUTE_HANDLER) {
                return nullptr;
            }
        }

        static void* skillMgrOf(void* character) {
            return readPtrSafe(character, characterSkillMgr);
        }

        static bool readConditionFlagsSafe(void* condMgr, uint64_t outWords[3]) {
            if (condMgr == nullptr || g_fns.conditionGetFlag == nullptr) {
                return false;
            }

            __try {
                outWords[0] = g_fns.conditionGetFlag(condMgr, 0);
                outWords[1] = g_fns.conditionGetFlag(condMgr, 1);
                outWords[2] = g_fns.conditionGetFlag(condMgr, 2);
                return true;
            }
            __except (EXCEPTION_EXECUTE_HANDLER) {
                return false;
            }
        }

        struct RawConditionInfo {
            const wchar_t* engName{ nullptr };
            const wchar_t* localName{ nullptr };
            const wchar_t* desc{ nullptr };
            const wchar_t* imageFile{ nullptr };
            int posX{ 0 };
            int posY{ 0 };
            int durationType{ 0 };
            int defaultDurationSec{ 0 };
        };

        static bool readConditionDescSafe(uint32_t condId, RawConditionInfo& out) {
            if (g_fns.conditionDescMgr == 0 || g_fns.conditionFind == nullptr) {
                return false;
            }

            __try {
                auto desc = (const uint8_t*)g_fns.conditionFind(g_fns.conditionDescMgr, condId);

                if (desc == nullptr) {
                    return false;
                }

                out.engName = readEslStringSafe(desc + condEngNameOffset);
                out.localName = readEslStringSafe(desc + condLocalNameOffset);
                out.desc = readEslStringSafe(desc + condDescOffset);
                out.imageFile = readEslStringSafe(desc + condImageFileOffset);
                out.posX = *(const int*)(desc + condPosXOffset);
                out.posY = *(const int*)(desc + condPosYOffset);
                out.durationType = *(const int*)(desc + condDurationTypeOffset);
                out.defaultDurationSec = *(const int*)(desc + condDefaultDurationOffset);
                return true;
            }
            __except (EXCEPTION_EXECUTE_HANDLER) {
                return false;
            }
        }

        static bool readConditionMetaSafe(void* condMgr, uint32_t condId, wchar_t* outBuf, size_t outCap) {
            if (condMgr == nullptr || outBuf == nullptr || outCap == 0 ||
                g_fns.stringFromText == nullptr || g_fns.stringFree == nullptr || g_fns.stringContent == nullptr)
            {
                return false;
            }

            outBuf[0] = L'\0';

            __try {
                // IConditionMgr::GetMeta(ECharacterCondition, CStringT&) is vtable slot 12
                // (0x1801e9582). 700.2 x64 vtable starts at 0x1802d03c8 (COL/RTTI at 0x1802d03c0 =
                // .?AVIConditionMgr@core@@), so the byte offset is 12*8 = 0x60 (was 0x30 on x86
                // where slots were 4 bytes). Slot 0 = deleting dtor, 1.. = ReadMsg, WriteMsgFast,
                // LoadFromDB, WriteToDB, WriteToFile, Update, Add, Remove, ReserveAddPoisonAttack,
                // ReserveAddCondition, GetRemainTime, GetMeta(bool,...).
                auto vtable = *(uintptr_t**)condMgr;
                auto getMeta = (ConditionGetMetaFn)vtable[0x60 / sizeof(uintptr_t)];
                EslString str{};
                g_fns.stringFromText(&str, L"");
                auto ok = getMeta(condMgr, condId, &str);

                if (ok) {
                    auto content = g_fns.stringContent(&str);
                    if (content != nullptr && content[0] != L'\0') {
                        wcsncpy_s(outBuf, outCap, content, _TRUNCATE);
                    }
                    else {
                        ok = false;
                    }
                }

                g_fns.stringFree(&str);
                return ok;
            }
            __except (EXCEPTION_EXECUTE_HANDLER) {
                return false;
            }
        }

        struct RawSkillInfo {
            const wchar_t* localName{ nullptr };
            const wchar_t* imageFile{ nullptr };
            uint32_t xOffset{ 0 };
            uint32_t yOffset{ 0 };
        };

        static uint32_t raceOfSafe(void* character) {
            if (character == nullptr || g_fns.raceType == nullptr) {
                return 0;
            }

            __try {
                auto param = parameterOf(character);
                return param != nullptr ? g_fns.raceType(param) : 0;
            }
            __except (EXCEPTION_EXECUTE_HANDLER) {
                return 0;
            }
        }

        static bool readSkillDescSafe(uint16_t skillId, uint32_t race, RawSkillInfo& out) {
            if (g_fns.skillDescMgr == nullptr || g_fns.findSkillDesc == nullptr) {
                return false;
            }

            __try {
                auto mgr = g_fns.skillDescMgr();

                if (mgr == nullptr) {
                    return false;
                }

                // 605.0 dropped the ?IsInitialized@CSkillDescMgr export (it was just `mov al,[ecx]; ret`);
                // the flag is still byte 0 (StartUp sets it, CleanUp checks it).
                const bool ready = g_fns.skillDescReady != nullptr ? g_fns.skillDescReady(mgr)
                    : *(const uint8_t*)mgr != 0;

                if (!ready) {
                    return false;
                }

                auto desc = (const uint8_t*)g_fns.findSkillDesc(mgr, skillId, race);

                if (desc == nullptr && race != 0) {
                    desc = (const uint8_t*)g_fns.findSkillDesc(mgr, skillId, 0);
                }

                if (desc == nullptr) {
                    return false;
                }

                out.localName = readEslStringSafe(desc + skillLocalNameOffset);
                out.imageFile = readEslStringSafe(desc + skillImageFileOffset);
                out.xOffset = *(const uint32_t*)(desc + skillXOffset);
                out.yOffset = *(const uint32_t*)(desc + skillYOffset);
                return true;
            }
            __except (EXCEPTION_EXECUTE_HANDLER) {
                return false;
            }
        }

        static bool isSkillTurnedOnSafe(void* skillMgr, uint16_t skillId) {
            if (skillMgr == nullptr || g_fns.isTurnedOn == nullptr) {
                return false;
            }

            __try {
                return g_fns.isTurnedOn(skillMgr, skillId);
            }
            __except (EXCEPTION_EXECUTE_HANDLER) {
                return false;
            }
        }

        static bool hasSkillSafe(void* skillMgr, uint16_t skillId) {
            if (skillMgr == nullptr || g_fns.findSkill == nullptr) {
                return false;
            }

            __try {
                return g_fns.findSkill(skillMgr, skillId) != nullptr;
            }
            __except (EXCEPTION_EXECUTE_HANDLER) {
                return false;
            }
        }

        static int readSkillLevelSafe(void* skillMgr, uint16_t skillId) {
            if (skillMgr == nullptr || g_fns.findSkill == nullptr || g_fns.getSkillLevel == nullptr) {
                return -1;
            }

            __try {
                if (g_fns.findSkill(skillMgr, skillId) == nullptr) {
                    return -1;
                }
                return static_cast<int>(g_fns.getSkillLevel(skillMgr, skillId));
            }
            __except (EXCEPTION_EXECUTE_HANDLER) {
                return -1;
            }
        }

        static uint16_t currentSkillSafe(void* skillMgr, int alt) {
            if (skillMgr == nullptr || g_fns.getCurrentSkill == nullptr) {
                return 0;
            }

            __try {
                return g_fns.getCurrentSkill(skillMgr, alt);
            }
            __except (EXCEPTION_EXECUTE_HANDLER) {
                return 0;
            }
        }

        static bool isRacialTransformSkill(uint16_t skillId) {
            return skillId == 40001 || skillId == 41001 || skillId == 43001 || skillId == 44001;
        }

        // Exact G13 transformation duration formula (Paladin / Dark Knight / Falcon / Beast).
        static uint32_t queryTransformDurationMsSafe(void* character) {
            if (character == nullptr || g_fns.getRebirthCount == nullptr ||
                (g_fns.getAppearanceAge == nullptr && g_fns.getAge == nullptr))
            {
                return 0;
            }

            __try {
                auto param = parameterOf(character);
                if (param == nullptr) {
                    return 0;
                }

                uint32_t rb = g_fns.getRebirthCount(param);
                bool useAppearanceAge = false;
                if (g_fns.featureMatrixInst != nullptr && g_fns.featureIsEnable != nullptr) {
                    auto fm = g_fns.featureMatrixInst();
                    if (fm != nullptr) {
                        useAppearanceAge = g_fns.featureIsEnable(fm, 0x14);
                    }
                }

                uint32_t age = 0;
                if (useAppearanceAge && g_fns.getAppearanceAge != nullptr) {
                    age = g_fns.getAppearanceAge(param);
                }
                else if (g_fns.getAge != nullptr) {
                    age = g_fns.getAge(param);
                }
                else if (g_fns.getAppearanceAge != nullptr) {
                    age = g_fns.getAppearanceAge(param);
                }

                if (age > 50) {
                    age = 50;
                }

                uint32_t baseSec = 0;
                if (rb <= 10) {
                    baseSec = 240u + (rb * 240u) / 30u;
                }
                else if (rb <= 100) {
                    baseSec = 320u + (rb * 240u) / 180u;
                }
                else {
                    baseSec = 450u + (rb * 240u) / 5400u;
                }

                uint64_t penaltyMs = ((uint64_t)(baseSec - 160u) * (uint64_t)age * 1000ull) / (uint64_t)(rb + 50u);
                uint64_t totalMs = (uint64_t)baseSec * 1000ull;
                return totalMs > penaltyMs ? (uint32_t)(totalMs - penaltyMs) : 0;
            }
            __except (EXCEPTION_EXECUTE_HANDLER) {
                return 0;
            }
        }

        static const wchar_t* readCharacterNameSafe(void* character) {
            if (character == nullptr) {
                return nullptr;
            }

            __try {
                auto param = parameterOf(character);
                if (param == nullptr) {
                    return nullptr;
                }
                // 700.2 x64 Standard.dll!IParameterBase2::GetName (0x18003ea1c) does
                // `lea rdx,[rcx+0x28]` -> esl::CStringT<wchar_t> name at param + 0x28 (x86 was 0x14).
                return readEslStringSafe((const void*)((uintptr_t)param + 0x28));
            }
            __except (EXCEPTION_EXECUTE_HANDLER) {
                return nullptr;
            }
        }

        struct RawLiveStats {
            float lifeMax{ 0.0f };
            float manaMax{ 0.0f };
            float staminaMax{ 0.0f };
            float str{ 0.0f };
            float intel{ 0.0f };
            float dex{ 0.0f };
            float will{ 0.0f };
            float luck{ 0.0f };
            int def{ 0 };
            float prot{ 0.0f };
            int minAtk{ 0 };
            int maxAtk{ 0 };
            float crit{ 0.0f };
            int balance{ 0 };
        };

        static bool readLiveStatsSafe(void* character, RawLiveStats& out) {
            if (character == nullptr || g_fns.getLifeMax == nullptr || g_fns.getStrength == nullptr) {
                return false;
            }

            __try {
                auto param = parameterOf(character);
                if (param == nullptr) {
                    return false;
                }

                out.lifeMax = g_fns.getLifeMax(param);
                out.manaMax = g_fns.getManaMax != nullptr ? g_fns.getManaMax(param) : 0.0f;
                out.staminaMax = g_fns.getStaminaMax != nullptr ? g_fns.getStaminaMax(param) : 0.0f;
                out.str = g_fns.getStrength(param);
                out.intel = g_fns.getIntelligence != nullptr ? g_fns.getIntelligence(param) : 0.0f;
                out.dex = g_fns.getDexterity != nullptr ? g_fns.getDexterity(param) : 0.0f;
                out.will = g_fns.getWill != nullptr ? g_fns.getWill(param) : 0.0f;
                out.luck = g_fns.getLuck != nullptr ? g_fns.getLuck(param) : 0.0f;
                out.def = g_fns.getDefense != nullptr ? (int)g_fns.getDefense(param) : 0;
                out.prot = g_fns.getProtect != nullptr ? g_fns.getProtect(param) : 0.0f;
                // WeaponParameterType 1 = primary/right-hand weapon (verified in CCharacterView.cpp).
                out.minAtk = g_fns.getAttackMin != nullptr ? (int)g_fns.getAttackMin(param, 1) : 0;
                out.maxAtk = g_fns.getAttackMax != nullptr ? (int)g_fns.getAttackMax(param, 1) : 0;
                out.crit = g_fns.getCritical != nullptr ? g_fns.getCritical(param, 1, true) : 0.0f;
                out.balance = g_fns.getRate != nullptr ? (int)g_fns.getRate(param, 1, true) : 0;
                return true;
            }
            __except (EXCEPTION_EXECUTE_HANDLER) {
                return false;
            }
        }

        static uint32_t querySkillDurationMsSafe(void* character, void* skillMgr, uint16_t skillId) {
            if (isRacialTransformSkill(skillId)) {
                return queryTransformDurationMsSafe(character);
            }

            if (character == nullptr || skillMgr == nullptr || g_fns.findSkill == nullptr ||
                g_fns.skillHandlerMgr == nullptr || g_fns.findHandler == nullptr)
            {
                return 0;
            }

            __try {
                auto state = g_fns.findSkill(skillMgr, skillId);
                auto handlerMgr = g_fns.skillHandlerMgr();
                auto handler = handlerMgr != nullptr ? g_fns.findHandler(handlerMgr, skillId) : nullptr;

                if (state == nullptr || handler == nullptr) {
                    return 0;
                }

                SkillContext ctx{ character, true, state };

                switch (skillId) {
                case 20013: // Berserk
                case 20014: // Berserk (hidden)
                    return g_fns.durBerserk != nullptr ? g_fns.durBerserk(handler, &ctx) : 0;
                case 22004: // Final Hit
                    return g_fns.durFinalHit != nullptr ? g_fns.durFinalHit(handler, &ctx) : 0;
                case 23030: // Final Shot
                    return g_fns.durFinalShot != nullptr ? g_fns.durFinalShot(handler, &ctx) : 0;
                case 23028: // Wind Guard
                    return g_fns.durWindGuard != nullptr ? g_fns.durWindGuard(handler, &ctx) : 0;
                case 45001: // Demigod
                    return g_fns.durDemigod != nullptr ? g_fns.durDemigod(handler, &ctx) : 0;
                case hailstormSkillId: // Hailstorm (Var13 seconds -> ms via _GetSkillDuration)
                    if (g_fns.durHailstorm != nullptr) {
                        return g_fns.durHailstorm(handler, &ctx);
                    }
                    if (g_fns.getLevelDesc != nullptr) {
                        auto level = (const uint8_t*)g_fns.getLevelDesc(handler, &ctx);
                        if (level != nullptr) {
                            auto sec = *(const float*)(level + skillLevelVar1Offset + 12 * 4);
                            return sec > 0.0f ? (uint32_t)roundf(sec * 1000.0f) : 0;
                        }
                    }
                    return 0;
                case 30460: // Fire Magic Shield
                case 30461: // Ice Magic Shield
                case 30462: // Lightning Magic Shield
                case 30463: // Natural Magic Shield
                    if (g_fns.getLevelDesc != nullptr) {
                        auto level = (const uint8_t*)g_fns.getLevelDesc(handler, &ctx);
                        if (level != nullptr) {
                            auto ms = *(const float*)(level + magicShieldDurationOffset);
                            return ms > 0.0f ? (uint32_t)ms : 0;
                        }
                    }
                    return 0;
                default:
                    return 0;
                }
            }
            __except (EXCEPTION_EXECUTE_HANDLER) {
                return 0;
            }
        }

        static int getSkillProgressSafe(void* skillMgr, uint16_t skillId) {
            if (skillMgr == nullptr || g_fns.getSkillProgress == nullptr) {
                return 0;
            }
            __try {
                return g_fns.getSkillProgress(skillMgr, skillId);
            }
            __except (EXCEPTION_EXECUTE_HANDLER) {
                return 0;
            }
        }

        // ISkillMgr::SetStackLimitTime stores (GetGlobalTime() + durMs + 2000) as a latency buffer.
        // Subtracting 2000 ms recovers the exact server-side Hailstorm stance expiry timestamp.
        static float queryHailstormRemainingSecSafe(void* skillMgr, int alt, float maxDurSec) {
            if (skillMgr == nullptr || g_fns.getStackLimitTime == nullptr || g_fns.getGlobalTime == nullptr) {
                return -1.0f;
            }
            __try {
                uint64_t limitTime = g_fns.getStackLimitTime(skillMgr, alt);
                uint64_t nowMs = g_fns.getGlobalTime();
                if (limitTime <= 2000 || nowMs == 0) {
                    return -1.0f;
                }
                uint64_t expiryMs = limitTime - 2000;
                float rem = expiryMs > nowMs ? (float)(expiryMs - nowMs) / 1000.0f : 0.0f;
                if (maxDurSec > 0.0f) {
                    rem = clamp(rem, 0.0f, maxDurSec);
                }
                return rem;
            }
            __except (EXCEPTION_EXECUTE_HANDLER) {
                return -1.0f;
            }
        }

        static bool readHailstormChargesSafe(void* character, void* skillMgr, uint8_t& outCur, uint8_t& outMax) {
            outCur = 0;
            outMax = 0;
            if (character == nullptr || skillMgr == nullptr || g_fns.findSkill == nullptr ||
                g_fns.skillHandlerMgr == nullptr || g_fns.findHandler == nullptr ||
                g_fns.hailstormGetPrepareTime == nullptr || g_fns.hailstormGetCurrentPhase == nullptr ||
                g_fns.hailstormGetMaxPhase == nullptr)
            {
                return false;
            }
            __try {
                auto state = g_fns.findSkill(skillMgr, hailstormSkillId);
                auto handlerMgr = g_fns.skillHandlerMgr();
                auto handler = handlerMgr != nullptr ? g_fns.findHandler(handlerMgr, hailstormSkillId) : nullptr;
                if (state == nullptr || handler == nullptr) {
                    return false;
                }
                SkillContext ctx{ character, true, state };
                outMax = g_fns.hailstormGetMaxPhase(handler, &ctx);
                if (getSkillProgressSafe(skillMgr, hailstormSkillId) == 2 &&
                    g_fns.hailstormGetPrepareTime(handler, &ctx) != 0)
                {
                    outCur = g_fns.hailstormGetCurrentPhase(handler, &ctx);
                }
                return outMax > 0;
            }
            __except (EXCEPTION_EXECUTE_HANDLER) {
                return false;
            }
        }

        static uint64_t peekMsgU64Safe(MintMessage* msg) {
            if (msg == nullptr || g_fns.msgReadU64 == nullptr) {
                return 0;
            }
            // Save/restore CMessage's reading offset (+0x08 on x64, was +0x04 on x86) so the
            // original hook re-reads the same field.
            uint64_t value = 0;
            __try {
                auto readingOffset = reinterpret_cast<uint32_t*>(
                    reinterpret_cast<uint8_t*>(msg) + mintMessageReadingOffset);
                const uint32_t savedOffset = *readingOffset;
                value = g_fns.msgReadU64(msg);
                *readingOffset = savedOffset;
            }
            __except (EXCEPTION_EXECUTE_HANDLER) {
                value = 0;
            }
            return value;
        }

        static uint64_t getObjectIdSafe(const void* character) {
            if (character == nullptr || g_fns.getObjectId == nullptr) {
                return 0;
            }
            __try {
                return g_fns.getObjectId(character);
            }
            __except (EXCEPTION_EXECUTE_HANDLER) {
                return 0;
            }
        }

        static bool isCharacterDeadSafe(void* character) {
            if (character == nullptr || g_fns.isStatusDead == nullptr) {
                return false;
            }
            __try {
                auto param = parameterOf(character);
                return param != nullptr && g_fns.isStatusDead(param);
            }
            __except (EXCEPTION_EXECUTE_HANDLER) {
                return false;
            }
        }

        static string makeTargetBadge(const string& name) {
            if (name.empty()) {
                return "Ally";
            }
            // Keep up to 5 UTF-8 code points so the compact top strip stays readable on 36px tiles.
            string out;
            size_t chars = 0;
            for (size_t i = 0; i < name.size() && chars < 5; ) {
                unsigned char c = (unsigned char)name[i];
                size_t step = 1;
                if ((c & 0xE0) == 0xC0) step = 2;
                else if ((c & 0xF0) == 0xE0) step = 3;
                else if ((c & 0xF8) == 0xF0) step = 4;
                if (i + step > name.size()) break;
                out.append(name, i, step);
                i += step;
                ++chars;
            }
            return out;
        }

        static bool readSkillVarsSafe(void* character, void* skillMgr, uint16_t skillId, float outVars[14]) {
            for (int i = 0; i < 14; ++i) {
                outVars[i] = 0.0f;
            }

            if (character == nullptr || skillMgr == nullptr || g_fns.findSkill == nullptr ||
                g_fns.skillHandlerMgr == nullptr || g_fns.findHandler == nullptr || g_fns.getLevelDesc == nullptr)
            {
                return false;
            }

            __try {
                auto state = g_fns.findSkill(skillMgr, skillId);
                auto handlerMgr = g_fns.skillHandlerMgr();
                auto handler = handlerMgr != nullptr ? g_fns.findHandler(handlerMgr, skillId) : nullptr;
                if (state == nullptr || handler == nullptr) {
                    return false;
                }

                SkillContext ctx{ character, true, state };
                auto level = (const uint8_t*)g_fns.getLevelDesc(handler, &ctx);
                if (level == nullptr) {
                    return false;
                }

                const float* vars = (const float*)(level + skillLevelVar1Offset);
                for (int i = 0; i < 14; ++i) {
                    outVars[i] = vars[i];
                }
                return true;
            }
            __except (EXCEPTION_EXECUTE_HANDLER) {
                return false;
            }
        }

        static bool readToxicPenaltiesSafe(void* character, float out[5]) {
            if (character == nullptr || g_fns.getToxicStr == nullptr || g_fns.getToxicInt == nullptr ||
                g_fns.getToxicDex == nullptr || g_fns.getToxicWill == nullptr || g_fns.getToxicLuck == nullptr)
            {
                return false;
            }

            __try {
                auto param = parameterOf(character);

                if (param == nullptr) {
                    return false;
                }

                out[0] = g_fns.getToxicStr(param);
                out[1] = g_fns.getToxicInt(param);
                out[2] = g_fns.getToxicDex(param);
                out[3] = g_fns.getToxicWill(param);
                out[4] = g_fns.getToxicLuck(param);
                return true;
            }
            __except (EXCEPTION_EXECUTE_HANDLER) {
                return false;
            }
        }

        static bool readConditionStatModsSafe(void* character, float out[5]) {
            if (character == nullptr || g_fns.getCondStr == nullptr || g_fns.getCondInt == nullptr ||
                g_fns.getCondDex == nullptr || g_fns.getCondWill == nullptr || g_fns.getCondLuck == nullptr)
            {
                return false;
            }

            __try {
                auto param = parameterOf(character);
                if (param == nullptr) {
                    return false;
                }

                out[0] = g_fns.getCondStr(param);
                out[1] = g_fns.getCondInt(param);
                out[2] = g_fns.getCondDex(param);
                out[3] = g_fns.getCondWill(param);
                out[4] = g_fns.getCondLuck(param);
                return true;
            }
            __except (EXCEPTION_EXECUTE_HANDLER) {
                return false;
            }
        }

        static bool equalsIgnoreCase(const string& a, const string& b) {
            if (a.size() != b.size()) {
                return false;
            }
            for (size_t i = 0; i < a.size(); ++i) {
                if (tolower((unsigned char)a[i]) != tolower((unsigned char)b[i])) {
                    return false;
                }
            }
            return true;
        }

        static string trimCopy(const string& s) {
            size_t begin = 0;
            size_t end = s.size();
            while (begin < end && isspace((unsigned char)s[begin])) {
                ++begin;
            }
            while (end > begin && isspace((unsigned char)s[end - 1])) {
                --end;
            }
            return s.substr(begin, end - begin);
        }

        static string lowerCopy(string s) {
            for (char& c : s) {
                c = (char)tolower((unsigned char)c);
            }
            return s;
        }

        static vector<uint32_t> targetCondsForPotionCategory(const string& catLower) {
            if (catLower.find("/combat_double_exp/") != string::npos)               return { 9, 66 };
            if (catLower.find("/combatpower_weaken/") != string::npos)              return { 31 };
            if (catLower.find("/fast_casting_potion/") != string::npos)            return { 62, 30 };
            if (catLower.find("/boost_attack_potion/") != string::npos)            return { 63 };
            if (catLower.find("/boost_potion/") != string::npos)                   return { 61, 31 };
            if (catLower.find("/production_rate_modify/") != string::npos)         return { 72 };
            if (catLower.find("/itemexp_rate_up/") != string::npos)                return { 73 };
            if (catLower.find("/itemdrop_rate_up_real_time/") != string::npos)     return { 124, 123 };
            if (catLower.find("/itemdrop_rate_up/") != string::npos)               return { 123, 124 };
            if (catLower.find("/fishingdrop_booster_real_time/") != string::npos)  return { 126, 125 };
            if (catLower.find("/fishingdrop_booster/") != string::npos)            return { 125, 126 };
            if (catLower.find("/skill_exp_boost/") != string::npos)                return { 96, 97, 98, 99 };
            return {};
        }

        static int64_t nowEpochSec() {
            return chrono::duration_cast<chrono::seconds>(chrono::system_clock::now().time_since_epoch()).count();
        }

        static string escapeJsonString(const string& in) {
            string out;
            out.reserve(in.size() + 4);
            for (unsigned char c : in) {
                switch (c) {
                case '"':  out += "\\\""; break;
                case '\\': out += "\\\\"; break;
                case '\n': out += "\\n"; break;
                case '\r': out += "\\r"; break;
                case '\t': out += "\\t"; break;
                default:
                    if (c >= 0x20) {
                        out.push_back((char)c);
                    }
                    break;
                }
            }
            return out;
        }

        static bool extractJsonString(const string& obj, const char* key, string& out) {
            string pat = string("\"") + key + "\"";
            auto pos = obj.find(pat);
            if (pos == string::npos) return false;
            pos = obj.find(':', pos + pat.size());
            if (pos == string::npos) return false;
            ++pos;
            while (pos < obj.size() && isspace((unsigned char)obj[pos])) ++pos;
            if (pos >= obj.size() || obj[pos] != '"') return false;
            ++pos;

            string val;
            while (pos < obj.size() && obj[pos] != '"') {
                if (obj[pos] == '\\' && pos + 1 < obj.size()) {
                    ++pos;
                    char esc = obj[pos];
                    if (esc == 'n') val.push_back('\n');
                    else if (esc == 'r') val.push_back('\r');
                    else if (esc == 't') val.push_back('\t');
                    else val.push_back(esc);
                }
                else {
                    val.push_back(obj[pos]);
                }
                ++pos;
            }
            out = move(val);
            return true;
        }

        static bool extractJsonInt64(const string& obj, const char* key, int64_t& out) {
            string pat = string("\"") + key + "\"";
            auto pos = obj.find(pat);
            if (pos == string::npos) return false;
            pos = obj.find(':', pos + pat.size());
            if (pos == string::npos) return false;
            ++pos;
            while (pos < obj.size() && isspace((unsigned char)obj[pos])) ++pos;
            if (pos >= obj.size()) return false;
            char* endPtr = nullptr;
            long long v = strtoll(obj.c_str() + pos, &endPtr, 10);
            if (endPtr == obj.c_str() + pos) return false;
            out = (int64_t)v;
            return true;
        }

        static bool extractJsonFloat(const string& obj, const char* key, float& out) {
            string pat = string("\"") + key + "\"";
            auto pos = obj.find(pat);
            if (pos == string::npos) return false;
            pos = obj.find(':', pos + pat.size());
            if (pos == string::npos) return false;
            ++pos;
            while (pos < obj.size() && isspace((unsigned char)obj[pos])) ++pos;
            if (pos >= obj.size()) return false;
            char* endPtr = nullptr;
            float v = strtof(obj.c_str() + pos, &endPtr);
            if (endPtr == obj.c_str() + pos) return false;
            out = v;
            return true;
        }

        static bool extractJsonBool(const string& obj, const char* key, bool& out) {
            string pat = string("\"") + key + "\"";
            auto pos = obj.find(pat);
            if (pos == string::npos) return false;
            pos = obj.find(':', pos + pat.size());
            if (pos == string::npos) return false;
            ++pos;
            while (pos < obj.size() && isspace((unsigned char)obj[pos])) ++pos;
            if (pos + 4 <= obj.size() && obj.compare(pos, 4, "true") == 0) {
                out = true;
                return true;
            }
            if (pos + 5 <= obj.size() && obj.compare(pos, 5, "false") == 0) {
                out = false;
                return true;
            }
            return false;
        }

        // Exact MabiPro server potion toxicity formula (Standard.dll ?CalcToxicRate@core@@YAMMKK@Z):
        //   sec = min(200, elapsedMs / 1000);
        //   newToxic = max(0, curToxic + itemToxic * (3.0 - sec / 100.0));
        static float calcToxicRate(float curToxic, uint32_t elapsedMs, uint32_t itemToxic) {
            const uint32_t sec = min(200u, elapsedMs / 1000u);
            const float mul = 3.0f - (float)sec / 100.0f;
            return max(0.0f, curToxic + (float)itemToxic * mul);
        }

        // Exact G13 server 1-minute online decay simulation (GameSystemD.dll @ 0x67e66871):
        // Each 60s online tick subtracts 60 from Toxic first, then recovers each toxic* stat by
        // +2 if Toxic < 500 else +1.
        // - Official CC 2 (Toxic >= 800): waitForZeroToxic = true (clears when toxic* == 0 AND Toxic <= 0).
        // - Mild stage (Toxic 500-799, CC 2 off): waitForZeroToxic = false (stat debuffs clear when toxic* == 0).
        static float computeToxicRemainingSec(float toxic, float maxPen, float secToNextTick, bool waitForZeroToxic) {
            float t = max(0.0f, toxic);
            float p = max(0.0f, maxPen);
            int ticks = 0;

            while (((waitForZeroToxic && t > 0.01f) || p > 0.01f) && ticks < 2000) {
                t = max(0.0f, t - 60.0f);
                const float rec = (t < 500.0f) ? 2.0f : 1.0f;
                p = max(0.0f, p - rec);
                ++ticks;
            }

            if (ticks <= 0) {
                return 0.0f;
            }

            return (float)(ticks - 1) * 60.0f + clamp(secToNextTick, 0.0f, 60.0f);
        }

        // Estimate initial Toxic value when logging into an already-poisoned character with no saved JSON state,
        // using the server-synced live toxic* stat penalties (0x2a Private sync) and CC 2 flag.
        static float estimateToxicFromServerState(bool isCond2On, float maxPen) {
            if (!isCond2On) {
                // Mild stage: server applies GetToxicPenalty at Toxic > 500 and sets CC 2 at Toxic >= 800.
                return clamp(460.0f + maxPen * 16.0f, 480.0f, 780.0f);
            }
            if (maxPen > 0.05f) {
                // Official CC 2 active with live stat debuffs: Toxic peaked >= 800 and may still be high or decaying.
                return clamp(320.0f + maxPen * 20.0f, 360.0f, 1200.0f);
            }
            // Official CC 2 active after all stat penalties recovered to 0: Toxic is draining below 500 (1..8 min).
            return 240.0f;
        }

        static float defaultConditionDurationSec(uint32_t cid, const RawConditionInfo& cinfo) {
            if ((cinfo.durationType != 2 && cinfo.durationType != 4) || cinfo.defaultDurationSec <= 0) {
                return 0.0f;
            }

            // Fix conditions whose DefaultDurationTime in db/charactercondition.xml was authored in milliseconds.
            switch (cid) {
            case 70:  // Blind (5000 ms -> 5s)
            case 94:  // SkillDischarge (30000 ms -> 30s)
            case 133: // PiperOfHamelin (600000 ms -> 600s)
            case 153: // ArmorBearRoar (600000 ms -> 600s)
                return cinfo.defaultDurationSec >= 1000
                    ? (float)cinfo.defaultDurationSec / 1000.0f
                    : (float)cinfo.defaultDurationSec;
            case 130: // Frenzy (600000 ms placeholder; real duration is rank-based 15-30s from Berserk)
                return 0.0f;
            default:
                return (float)cinfo.defaultDurationSec;
            }
        }

        using TooltipLine = BuffIndicators::TooltipLine;
        using LineTone = BuffIndicators::LineTone;

        static void addLine(vector<TooltipLine>& lines, const string& text, LineTone tone) {
            if (!text.empty()) {
                lines.push_back({ text, tone });
            }
        }

        static void addSignedStatLine(vector<TooltipLine>& lines, const char* label, int val, const char* suffix = "") {
            if (val == 0) {
                return;
            }
            char buf[96]{};
            snprintf(buf, sizeof(buf), "%s %+d%s", label, val, suffix);
            addLine(lines, buf, val > 0 ? LineTone::Buff : LineTone::Debuff);
        }

        static void appendFrenzyMetaLines(vector<TooltipLine>& lines, const string& rawMeta, const float* skillVars) {
            // Berserk / Frenzy: attack damage % from Var1/Var6, movement speed from meta or Var4,
            // defense/protection penalties from meta or Var7/Var8.
            if (skillVars != nullptr) {
                int dmgPct = (int)roundf(skillVars[0] > 0.0f ? skillVars[0] : skillVars[5]);
                if (dmgPct > 100) {
                    char buf[64]{};
                    snprintf(buf, sizeof(buf), "Attack Damage +%d%% (%d%%)", dmgPct - 100, dmgPct);
                    addLine(lines, buf, LineTone::Buff);
                }
            }

            bool hasSpd = false, hasDef = false, hasProt = false;
            float spdMul = 0.0f;
            int defPen = 0;
            float protPen = 0.0f;

            if (!rawMeta.empty()) {
                const char* s = rawMeta.data();
                const char* e = s + rawMeta.size();
                string spdStr, defStr, protStr;
                if (extractXmlAttr(s, e, "speed", spdStr)) {
                    spdMul = (float)atof(spdStr.c_str());
                    hasSpd = true;
                }
                if (extractXmlAttr(s, e, "defense", defStr)) {
                    defPen = atoi(defStr.c_str());
                    hasDef = true;
                }
                if (extractXmlAttr(s, e, "protect", protStr)) {
                    protPen = (float)atof(protStr.c_str());
                    hasProt = true;
                }
            }

            if (!hasSpd && skillVars != nullptr && skillVars[3] > 100.0f) {
                spdMul = skillVars[3] / 100.0f;
                hasSpd = true;
            }
            if (!hasDef && skillVars != nullptr && skillVars[6] > 0.0f) {
                defPen = (int)roundf(skillVars[6]);
                hasDef = true;
            }
            if (!hasProt && skillVars != nullptr && skillVars[7] > 0.0f) {
                protPen = skillVars[7];
                hasProt = true;
            }

            if (hasSpd && spdMul > 0.0f) {
                int bonusPct = (int)roundf((spdMul - 1.0f) * 100.0f);
                char buf[64]{};
                if (bonusPct != 0) {
                    snprintf(buf, sizeof(buf), "Movement Speed %+d%%", bonusPct);
                    addLine(lines, buf, bonusPct > 0 ? LineTone::Buff : LineTone::Debuff);
                }
            }

            addLine(lines, "Knockdown & Stagger Immunity", LineTone::Buff);

            if (hasDef && defPen != 0) {
                addSignedStatLine(lines, "Defense", -abs(defPen));
            }
            if (hasProt && fabsf(protPen) >= 0.5f) {
                addSignedStatLine(lines, "Protection", -(int)roundf(fabsf(protPen)));
            }
        }

        static void appendSkillEffectLines(vector<TooltipLine>& lines, uint16_t skillId,
            void* character, void* skillMgr, void* condMgr, bool hasConds,
            bool cond130On, bool cond7On)
        {
            float v[14]{};
            bool hasVars = readSkillVarsSafe(character, skillMgr, skillId, v);
            char buf[128]{};

            switch (skillId) {
            case 20013: // Berserk
            case 20014: // Berserk (hidden)
            {
                string metaStr;
                if (hasConds) {
                    uint32_t metaCond = cond130On ? 130u : (cond7On ? 7u : 0u);
                    if (metaCond != 0) {
                        wchar_t meta[256]{};
                        if (readConditionMetaSafe(condMgr, metaCond, meta, 256)) {
                            metaStr = wideToUtf8(meta);
                        }
                    }
                }
                appendFrenzyMetaLines(lines, metaStr, hasVars ? v : nullptr);
                break;
            }
            case 22004: // Final Hit
                if (hasVars && v[2] > 0.0f) {
                    snprintf(buf, sizeof(buf), "Teleport Range: %.0f", v[2]);
                    addLine(lines, buf, LineTone::Buff);
                }
                addLine(lines, "No Knockdown on Hits", LineTone::Buff);
                addLine(lines, "No Stamina Cost on Attacks", LineTone::Buff);
                break;
            case 23030: // Final Shot
                if (hasVars) {
                    if (v[0] > 1.0f) {
                        snprintf(buf, sizeof(buf), "Aim Speed +%d%% (%.2fx)", (int)roundf((v[0] - 1.0f) * 100.0f), v[0]);
                        addLine(lines, buf, LineTone::Buff);
                    }
                    if (v[1] > 1.0f) {
                        snprintf(buf, sizeof(buf), "Skill Charge Speed +%d%% (%.2fx)", (int)roundf((v[1] - 1.0f) * 100.0f), v[1]);
                        addLine(lines, buf, LineTone::Buff);
                    }
                    if (v[5] > 0.0f) {
                        snprintf(buf, sizeof(buf), "Teleport Range: %.0f", v[5]);
                        addLine(lines, buf, LineTone::Buff);
                    }
                }
                break;
            case 23028: // Wind Guard
                if (hasVars) {
                    addSignedStatLine(lines, "Defense", (int)roundf(v[0]));
                    addSignedStatLine(lines, "Protection", (int)roundf(v[1]), "%");
                }
                addLine(lines, "Knockdown & Stagger Immunity", LineTone::Buff);
                break;
            case hailstormSkillId: // Hailstorm
            {
                uint8_t curCharge = 0, maxCharge = 0;
                if (readHailstormChargesSafe(character, skillMgr, curCharge, maxCharge)) {
                    snprintf(buf, sizeof(buf), "Charges: %u / %u", (unsigned)curCharge, (unsigned)maxCharge);
                    addLine(lines, buf, LineTone::Buff);
                }
                if (hasVars) {
                    if (v[0] > 0.0f && v[1] > 0.0f) {
                        snprintf(buf, sizeof(buf), "Base Damage: %.0f ~ %.0f", v[0], v[1]);
                        addLine(lines, buf, LineTone::Buff);
                    }
                    if (v[10] < 0.0f) {
                        snprintf(buf, sizeof(buf), "MP Drain: %.0f MP/sec", v[10]);
                        addLine(lines, buf, LineTone::Debuff);
                    }
                }
                break;
            }
            case 45001: // Demigod
                if (hasVars) {
                    if (v[7] > 0.0f) {
                        addSignedStatLine(lines, "Movement Speed", (int)roundf(v[7]), "%");
                    }
                    if (v[2] > 0.0f) addSignedStatLine(lines, "HP Regen", (int)roundf(v[2]));
                    if (v[3] > 0.0f) addSignedStatLine(lines, "MP Regen", (int)roundf(v[3]));
                    if (v[4] > 0.0f) addSignedStatLine(lines, "Stamina Regen", (int)roundf(v[4]));
                }
                break;
            case 45008: // Wings of Eclipse
                if (hasVars) {
                    if (v[4] > 0.0f) {
                        snprintf(buf, sizeof(buf), "Damage Taken -%d%%", (int)roundf(v[4]));
                        addLine(lines, buf, LineTone::Buff);
                    }
                    if (v[3] > 0.0f) {
                        snprintf(buf, sizeof(buf), "Shield Capacity: %.0f", v[3]);
                        addLine(lines, buf, LineTone::Buff);
                    }
                }
                break;
            case 50017: // Shadow Cloak
                addLine(lines, "Invisible to Monsters", LineTone::Buff);
                addLine(lines, "Drains Stamina while active", LineTone::Debuff);
                break;
            case 30464: // Mana Shield
                if (hasVars && v[0] > 0.0f) {
                    snprintf(buf, sizeof(buf), "Damage Absorbed: %.2f per 1 MP", v[0]);
                    addLine(lines, buf, LineTone::Buff);
                }
                if (hasVars && v[1] > 0.0f) {
                    snprintf(buf, sizeof(buf), "MP Drain: -%.1f MP/sec", v[1]);
                    addLine(lines, buf, LineTone::Debuff);
                }
                break;
            case 35015: // Chain Cylinder
                if (hasVars) {
                    if (v[0] > 0.0f) {
                        snprintf(buf, sizeof(buf), "Extra Alchemy Charge Chance: +%d%%", (int)roundf(v[0]));
                        addLine(lines, buf, LineTone::Buff);
                    }
                    if (v[1] > 0.0f) {
                        snprintf(buf, sizeof(buf), "Max Bonus Charges: +%d", (int)roundf(v[1]));
                        addLine(lines, buf, LineTone::Buff);
                    }
                }
                break;
            case 30003: // Meditation
                if (hasVars && v[0] > 0.0f) {
                    snprintf(buf, sizeof(buf), "MP Regeneration Rate: %d%%", (int)roundf(v[0]));
                    addLine(lines, buf, LineTone::Buff);
                }
                addLine(lines, "Cannot run while active", LineTone::Debuff);
                break;
            case 30460: // Fire Magic Shield
            case 30461: // Ice Magic Shield
            case 30462: // Lightning Magic Shield
            case 30463: // Natural Magic Shield
            {
                const char* elem = skillId == 30460 ? "Fire Magic" :
                                   skillId == 30461 ? "Ice Magic" :
                                   skillId == 30462 ? "Lightning Magic" : "Ranged / Natural";
                if (hasVars && v[1] > 0.0f) {
                    snprintf(buf, sizeof(buf), "%s Damage Taken -%d%%", elem, (int)roundf(v[1] * 100.0f));
                    addLine(lines, buf, LineTone::Buff);
                }
                if (hasVars && v[3] > 0.0f) {
                    snprintf(buf, sizeof(buf), "Shield Radius: %.0f", v[3]);
                    addLine(lines, buf, LineTone::Buff);
                }
                break;
            }
            case 20007: // Full Swing
                if (hasVars && v[0] > 0.0f) {
                    snprintf(buf, sizeof(buf), "Splash Damage: %d%% to nearby enemies", (int)roundf(v[0]));
                    addLine(lines, buf, LineTone::Buff);
                }
                break;
            case 20008: // Final Smash
                addLine(lines, "Triggers Smash on final combo hit", LineTone::Buff);
                break;
            case 20009: // Fury of Bard
                if (hasVars) {
                    if (v[0] > 0.0f) {
                        snprintf(buf, sizeof(buf), "Damage: %d%%", (int)roundf(v[0]));
                        addLine(lines, buf, LineTone::Buff);
                    }
                    if (v[1] > 0.0f) {
                        snprintf(buf, sizeof(buf), "Confuse Chance: %d%%", (int)roundf(v[1]));
                        addLine(lines, buf, LineTone::Buff);
                    }
                    if (v[2] > 0.0f) {
                        snprintf(buf, sizeof(buf), "Defense Seal Chance: %d%%", (int)roundf(v[2]));
                        addLine(lines, buf, LineTone::Buff);
                    }
                    if (v[3] > 0.0f) {
                        snprintf(buf, sizeof(buf), "Counter Seal Chance: %d%%", (int)roundf(v[3]));
                        addLine(lines, buf, LineTone::Buff);
                    }
                }
                break;
            default:
                break;
            }
        }

        static void appendConditionEffectLines(vector<TooltipLine>& lines, uint32_t cid,
            const RawConditionInfo& cinfo, bool hasDesc, bool isDebuff, void* condMgr, uint32_t sourceItemId)
        {
            string metaStr;
            wchar_t metaBuf[256]{};
            if (readConditionMetaSafe(condMgr, cid, metaBuf, 256)) {
                metaStr = wideToUtf8(metaBuf);
            }

            char buf[128]{};
            bool handled = true;

            switch (cid) {
            case 0:  // Poison
            case 55: // Sulfur Poison
                addLine(lines, "Periodic HP Drain (Poison)", LineTone::Debuff);
                break;
            case 7:  // Berserk (Berserker Music)
                addLine(lines, "Berserker Music boost active", LineTone::Buff);
                addLine(lines, "Defense skill locked", LineTone::Debuff);
                break;
            case 9:  // DoubleCombatExp (online)
            case 66: // DoubleCombatExp (real-time)
                addLine(lines, "Combat EXP +100% (2x)", LineTone::Buff);
                addLine(lines, cid == 66 ? "Ticks while offline" : "Pauses while offline", LineTone::Neutral);
                break;
            case 10: // Slow
            case 50: // Slow Moving
                addLine(lines, "Movement Speed Reduced", LineTone::Debuff);
                break;
            case 11: // Lucky
                addLine(lines, "Luck +100% (2x)", LineTone::Buff);
                break;
            case 12: // Unlucky
                addLine(lines, "Luck -50%", LineTone::Debuff);
                break;
            case 17: // Weakness (failed Berserker Music)
                addLine(lines, "Weakened by failed Berserker Music", LineTone::Debuff);
                break;
            case 22: // Blessed
                addLine(lines, "Critical Rate 100%", LineTone::Buff);
                addLine(lines, "Balance 100%", LineTone::Buff);
                break;
            case 29: // Sharp Aiming (Music Buff) - verified in StandardD!ISkillMgr::QueryCurrentHitRatio (0.99 -> 1.2)
                addLine(lines, "Max Ranged Accuracy Cap: 120% (up from 99%)", LineTone::Buff);
                break;
            case 30: // Fast Casting
            case 62: // Fast Casting (Magic Speed Potion)
                addLine(lines, "Magic Casting Time -10% (up to -1.0s per cast)", LineTone::Buff);
                if (cid == 62) {
                    addLine(lines, "Ticks while offline", LineTone::Neutral);
                }
                break;
            case 31: // Weaken (Tendering Potion)
            {
                bool isS = (sourceItemId == 63707 || sourceItemId == 85005 || sourceItemId == 85505);
                addLine(lines, isS ? "Monster CP Tier +2 (Tendering S)" : "Monster CP Tier +1 (capped at Boss)", LineTone::Buff);
                addLine(lines, "Combat Power Lowered (for CP skill training)", LineTone::Debuff);
                addLine(lines, "Pauses while offline", LineTone::Neutral);
                break;
            }
            case 51: // Fast Collect (High Gathering Speed Potion)
            {
                float rate = 1.5f;
                if (!metaStr.empty()) {
                    float parsed = (float)atof(metaStr.c_str());
                    if (parsed > 1.0f && parsed <= 10.0f) {
                        rate = parsed;
                    }
                }
                snprintf(buf, sizeof(buf), "Gathering Speed +%d%% (%.1fx)", (int)roundf((rate - 1.0f) * 100.0f), rate);
                addLine(lines, buf, LineTone::Buff);
                addLine(lines, "Increased Stamina Drain while gathering", LineTone::Debuff);
                break;
            }
            case 63: // Boost Attack (Weapon / Physical Power Potion)
                addLine(lines, "Min Damage +20%", LineTone::Buff);
                addLine(lines, "Max Damage +20%", LineTone::Buff);
                addLine(lines, "Ticks while offline", LineTone::Neutral);
                break;
            case 65: // MoreCombatExp
                addLine(lines, "Combat EXP Boost Active", LineTone::Buff);
                addLine(lines, "Pauses while offline", LineTone::Neutral);
                break;
            case 72: // ProductionRateModify (Failure Potion)
            {
                int rate = -20;
                if (!metaStr.empty()) {
                    int parsed = atoi(metaStr.c_str());
                    if (parsed != 0) {
                        rate = parsed;
                    }
                }
                addSignedStatLine(lines, "Production Success Rate", rate, "%");
                addLine(lines, "Pauses while offline", LineTone::Neutral);
                break;
            }
            case 73: // ItemExpRateUp (Potion of Proficiency)
                addLine(lines, "Equipment Proficiency Gain: Age 25 Rate (Max)", LineTone::Buff);
                addLine(lines, "Pauses while offline", LineTone::Neutral);
                break;
            case 96: // LifeSkillExpBoost
                addLine(lines, "Life Skill Training EXP +100% (2x)", LineTone::Buff);
                addLine(lines, "Pauses while offline", LineTone::Neutral);
                break;
            case 97: // CombatSkillExpBoost
                addLine(lines, "Combat Skill Training EXP +100% (2x)", LineTone::Buff);
                addLine(lines, "Pauses while offline", LineTone::Neutral);
                break;
            case 98: // MagicSkillExpBoost
                addLine(lines, "Magic Skill Training EXP +100% (2x)", LineTone::Buff);
                addLine(lines, "Pauses while offline", LineTone::Neutral);
                break;
            case 99: // AlchemySkillExpBoost
                addLine(lines, "Alchemy Skill Training EXP +100% (2x)", LineTone::Buff);
                addLine(lines, "Pauses while offline", LineTone::Neutral);
                break;
            case 122: // ShadowMissionBonus (Shadow Crystal)
            {
                string expStr, goldStr;
                bool any = false;
                if (!metaStr.empty()) {
                    const char* ms = metaStr.data();
                    const char* me = ms + metaStr.size();
                    if (extractXmlAttr(ms, me, "exp_bonus", expStr)) {
                        addSignedStatLine(lines, "Shadow Mission EXP", atoi(expStr.c_str()), "%");
                        any = true;
                    }
                    if (extractXmlAttr(ms, me, "money_bonus", goldStr)) {
                        addSignedStatLine(lines, "Shadow Mission Gold", atoi(goldStr.c_str()), "%");
                        any = true;
                    }
                }
                if (!any) {
                    addLine(lines, "Shadow Mission Clear EXP & Gold Bonus", LineTone::Buff);
                }
                addLine(lines, "Consumed on next Shadow Mission completion", LineTone::Neutral);
                break;
            }
            case 123: // EventItemDropRateUp (online)
            case 124: // EventItemDropRateUp2 (real-time)
            {
                float pct = 20.0f;
                if (!metaStr.empty()) {
                    float parsed = (float)atof(metaStr.c_str());
                    if (parsed > 0.0f) {
                        pct = parsed <= 5.0f ? (parsed * 100.0f) : parsed;
                    }
                }
                snprintf(buf, sizeof(buf), "Monster Item Drop Rate +%d%%", (int)roundf(pct));
                addLine(lines, buf, LineTone::Buff);
                addLine(lines, cid == 124 ? "Ticks while offline" : "Pauses while offline", LineTone::Neutral);
                break;
            }
            case 125: // FishingDropBooster (online)
            case 126: // FishingDropBooster2 (real-time)
                addLine(lines, "Auto-Fishing Success Rate +50%", LineTone::Buff);
                addLine(lines, "Fish & Quest Catch Chance -50% (higher item ratio)", LineTone::Debuff);
                addLine(lines, cid == 126 ? "Ticks while offline" : "Pauses while offline", LineTone::Neutral);
                break;
            case 130: // Standalone Frenzy
                appendFrenzyMetaLines(lines, metaStr, nullptr);
                break;
            default:
                handled = false;
                break;
            }

            if (!handled && hasDesc && cinfo.desc != nullptr && cinfo.desc[0] != L'\0') {
                addLine(lines, wideToUtf8(cinfo.desc), isDebuff ? LineTone::Debuff : LineTone::Buff);
            }
        }

        static string resolveItemInvImage(uint32_t itemClassId, const string& xmlFallback = {}) {
            if (itemClassId != 0) {
                const wchar_t* wname = nullptr;
                const wchar_t* wimg = nullptr;
                if (readItemDbNameAndImageSafe(itemClassId, wname, wimg) &&
                    wimg != nullptr && wimg[0] != L'\0')
                {
                    return wideToUtf8(wimg);
                }
            }
            return xmlFallback;
        }

        // Representative potion item IDs for timed potion conditions that have no sprite (0,0) in gui_condition_change.dds.
        static uint32_t fallbackPotionItemIdForCondition(uint32_t cid) {
            switch (cid) {
            case 31: return 63059; // Weaken -> Tendering Potion (item_poiton_weak)
            case 51: return 63068; // Fast Collect -> High Gathering Speed Potion (item_potioncollection)
            case 65: return 91057; // MoreCombatExp -> Combat 2x EXP Potion (item_poitonEXP)
            case 72: return 85035; // ProductionRateModify -> Production Failure Potion (item_reduce_success_potion)
            case 73: return 85036; // ItemExpRateUp -> Potion of Proficiency (item_c3_skillup01_i)
            case 96: return 91128; // LifeSkillExpBoost -> Double Life Skill EXP Potion
            case 97: return 91129; // CombatSkillExpBoost -> Double Combat Skill EXP Potion
            case 98: return 91130; // MagicSkillExpBoost -> Double Magic Skill EXP Potion
            case 99: return 91131; // AlchemySkillExpBoost -> Double Alchemy Skill EXP Potion
            default: return 0;
            }
        }

        // Skill icon fallbacks for combat conditions that have no sprite (0,0) in gui_condition_change.dds.
        static uint16_t fallbackSkillIdForCondition(uint32_t cid) {
            switch (cid) {
            case 74:  return RainCloudTracker::rainCastingSkillId; // SkillCloudy -> Rain Casting icon
            case 130: return 20013; // Frenzy -> Berserk icon
            case 153: return 23057; // ArmorBearRoar -> Roar icon
            default:  return 0;
            }
        }

        static void appendRainCloudTooltipLines(vector<BuffIndicators::TooltipLine>& lines,
            const RainCloudTracker::RainCloudBenefits& b,
            bool isOwnCloud, bool isInsideRange, float radius, float distFromCenter, bool hasCloudData)
        {
            char buf[160]{};

            if (isOwnCloud) {
                if (b.knownSkillLevel >= 0 && radius > 0.0f) {
                    snprintf(buf, sizeof(buf), "Your Cloud (%s)  |  Radius: %.0f",
                        RainCloudTracker::rankLabel(b.knownSkillLevel), radius);
                }
                else if (b.knownSkillLevel >= 0) {
                    snprintf(buf, sizeof(buf), "Your Cloud (%s)", RainCloudTracker::rankLabel(b.knownSkillLevel));
                }
                else if (radius > 0.0f) {
                    snprintf(buf, sizeof(buf), "Your Cloud  |  Radius: %.0f", radius);
                }
                else {
                    snprintf(buf, sizeof(buf), "Your Cloud");
                }
                addLine(lines, buf, LineTone::Neutral);
            }
            else if (hasCloudData) {
                if (b.knownSkillLevel >= 0 && radius > 0.0f) {
                    snprintf(buf, sizeof(buf), "Other Player's Cloud (%s)  |  Radius: %.0f",
                        RainCloudTracker::rankLabel(b.knownSkillLevel), radius);
                }
                else if (radius > 0.0f) {
                    snprintf(buf, sizeof(buf), "Other Player's Cloud  |  Radius: %.0f", radius);
                }
                else {
                    snprintf(buf, sizeof(buf), "Other Player's Cloud");
                }
                addLine(lines, buf, LineTone::Neutral);
            }
            else {
                addLine(lines, "Standing inside a Rain Casting cloud", LineTone::Neutral);
                return;
            }

            if (isInsideRange) {
                addLine(lines, "Status: Inside range", LineTone::Buff);
            }
            else if (distFromCenter >= 0.0f && radius > 0.0f) {
                snprintf(buf, sizeof(buf), "Status: Outside range (%.0f / %.0f)", distFromCenter, radius);
                addLine(lines, buf, LineTone::Neutral);
            }
            else {
                addLine(lines, "Status: Outside range", LineTone::Neutral);
            }

            if (b.tier == RainCloudTracker::WeatherTier::Thunderstorm) {
                addLine(lines, "Weather: Thunderstorm (100% Rain)", LineTone::Buff);
            }
            else if (b.tier == RainCloudTracker::WeatherTier::Rain) {
                if (fabsf(b.rainMaxPct - b.rainMinPct) < 0.05f) {
                    snprintf(buf, sizeof(buf), "Weather: Rain (%.1f%% intensity)", b.rainMinPct);
                }
                else {
                    snprintf(buf, sizeof(buf), "Weather: Rain (%.1f%%-%.1f%% intensity)", b.rainMinPct, b.rainMaxPct);
                }
                addLine(lines, buf, LineTone::Buff);
            }
            else {
                addLine(lines, "Weather: Cloudy (No rain bonus)", LineTone::Neutral);
            }

            if (b.wcBonusMaxPct > 0) {
                if (b.wcBonusMinPct == b.wcBonusMaxPct) {
                    snprintf(buf, sizeof(buf), "Water Cannon Damage +%d%%", b.wcBonusMinPct);
                }
                else {
                    snprintf(buf, sizeof(buf), "Water Cannon Damage +%d%%-%d%%", b.wcBonusMinPct, b.wcBonusMaxPct);
                }
                addLine(lines, buf, LineTone::Buff);
            }

            if (b.synthBonusPct >= 20) {
                addLine(lines, "Synthesis Success +20%", LineTone::Buff);
                addLine(lines, "Fragmentation Thunderstorm Bonus", LineTone::Buff);
            }
            else if (b.synthBonusPct >= 10) {
                addLine(lines, "Synthesis & Fragmentation Success +10%", LineTone::Buff);
            }

            if (b.rainMaxPct > 0.0f) {
                // Actual scaled bonuses from db/production.xml (SuccessRateBonusInRain up to +20%),
                // db/manualform.xml (MaxProgressBonusInRain up to +15%), and
                // db/collectingform.xml (ResourceReducingBonusInRain).
                auto formatBonusRange = [&](const char* prefix, float maxAtFullRain, const char* suffix) {
                    float lo = maxAtFullRain * (b.rainMinPct / 100.0f);
                    float hi = maxAtFullRain * (b.rainMaxPct / 100.0f);
                    if (hi < 0.05f) {
                        return;
                    }
                    if (fabsf(hi - lo) < 0.05f) {
                        if (hi < 1.0f) {
                            snprintf(buf, sizeof(buf), "%s+%.1f%%%s", prefix, hi, suffix);
                        }
                        else {
                            snprintf(buf, sizeof(buf), "%s+%.0f%%%s", prefix, roundf(hi), suffix);
                        }
                    }
                    else if (hi < 2.0f) {
                        snprintf(buf, sizeof(buf), "%s+%.1f%%-%.1f%%%s", prefix, lo, hi, suffix);
                    }
                    else {
                        int loI = max(1, static_cast<int>(roundf(lo)));
                        int hiI = max(loI, static_cast<int>(roundf(hi)));
                        if (loI == hiI) {
                            snprintf(buf, sizeof(buf), "%s+%d%%%s", prefix, hiI, suffix);
                        }
                        else {
                            snprintf(buf, sizeof(buf), "%s+%d%%-%d%%%s", prefix, loI, hiI, suffix);
                        }
                    }
                    addLine(lines, buf, LineTone::Buff);
                };

                formatBonusRange("Production Success: up to ", 20.0f, " (by recipe)");
                formatBonusRange("Blacksmith / Tailoring Progress: up to ", 15.0f, "");

                // Standard gatherables in db/collectingform.xml reduce resource/MP cost per gather by
                // 25% (herbs, sheep, cows) up to 50% (crops, chickens, sulfur) at 100% rain intensity.
                // Convert cost reduction r into extra gathers before running out: r / (1 - r).
                float rLo = 0.25f * (b.rainMinPct / 100.0f);
                float rHi = 0.50f * (b.rainMaxPct / 100.0f);
                float moreLo = (rLo < 0.99f) ? (rLo / (1.0f - rLo)) * 100.0f : 0.0f;
                float moreHi = (rHi < 0.99f) ? (rHi / (1.0f - rHi)) * 100.0f : 0.0f;
                if (moreHi >= 0.05f) {
                    if (moreLo < 0.1f) {
                        if (moreHi < 2.0f) {
                            snprintf(buf, sizeof(buf), "Gathering: up to +%.1f%% more gathers per spot/animal", moreHi);
                        }
                        else {
                            snprintf(buf, sizeof(buf), "Gathering: up to +%.0f%% more gathers per spot/animal", roundf(moreHi));
                        }
                    }
                    else if (moreHi < 2.0f) {
                        snprintf(buf, sizeof(buf), "Gathering: +%.1f%%-%.1f%% more gathers per spot/animal", moreLo, moreHi);
                    }
                    else {
                        int loI = max(1, static_cast<int>(roundf(moreLo)));
                        int hiI = max(loI, static_cast<int>(roundf(moreHi)));
                        snprintf(buf, sizeof(buf), "Gathering: +%d%%-%d%% more gathers per spot/animal", loI, hiI);
                    }
                    addLine(lines, buf, LineTone::Buff);
                }
            }

            if (b.hasThunderBonus) {
                addLine(lines, "Periodic Lightning Strikes (Rank 1)", LineTone::Buff);
            }
        }

        static string conditionNameFromDesc(const RawConditionInfo& cinfo, uint32_t cid) {
            if (cinfo.localName != nullptr && cinfo.localName[0] != L'\0') {
                return wideToUtf8(cinfo.localName);
            }
            if (cinfo.engName != nullptr && cinfo.engName[0] != L'\0') {
                return wideToUtf8(cinfo.engName);
            }
            return "Condition " + to_string(cid);
        }

        // ---- Pleione.dll food consumption hooks (main game thread) ----

        // CInventory::UseItemDefault(IItem*, mint::CMessage) -> bool. 700.2 x64 (Pleione 0x18034f0b8):
        // decompiled as FUN_18034f0b8(CInventory* this /*rcx*/, IItem* item /*rdx*/,
        // CMessage* msg /*r8, hidden pointer for the by-value CMessage*/).
        static void peekUseItemDefault(void* inv, void* item) {
            if (g_instance != nullptr && inv != nullptr && item != nullptr) {
                auto localChar = ground::localCharacter();
                auto owner = readPtrSafe(inv, inventoryOwnerOffset);

                if (localChar != nullptr && owner == localChar) {
                    uint32_t classId = 0;
                    int32_t quality = 50;
                    if (readItemClassAndQualitySafe(item, classId, quality)) {
                        g_instance->onItemUseStarting(classId, quality);
                    }
                }
            }
        }

        // 700.2 x64: plain __fastcall hook (args in rcx/rdx/r8), replacing the x86 naked tail-jump
        // trampoline that had to read the IItem* off the x86 stack.
        static uint64_t __fastcall hookedUseItemDefault(void* inv, void* item, MintMessage* msg) {
            peekUseItemDefault(inv, item);

            if (g_origUseItemDefault != 0) {
                return ((UseItemDefaultFn)g_origUseItemDefault)(inv, item, msg);
            }
            return 0;
        }

        static void __fastcall hookedInvPlaySound(void* inv, uint32_t itemClassId) {
            if (g_origInvPlaySound != nullptr) {
                g_origInvPlaySound(inv, itemClassId);
            }

            if (g_instance != nullptr && inv != nullptr && itemClassId != 0) {
                auto localChar = ground::localCharacter();
                auto owner = readPtrSafe(inv, inventoryOwnerOffset);

                if (localChar != nullptr && owner == localChar) {
                    g_instance->onItemConsumed(itemClassId, false);
                }
            }
        }

        static void __fastcall hookedActionPlaySound(void* action, uint32_t itemClassId) {
            if (g_origActionPlaySound != nullptr) {
                g_origActionPlaySound(action, itemClassId);
            }

            if (g_instance != nullptr && action != nullptr && itemClassId != 0) {
                auto localChar = ground::localCharacter();
                auto owner = readPtrSafe(action, actionOwnerOffset);

                if (localChar != nullptr && owner == localChar) {
                    g_instance->onItemConsumed(itemClassId, true);
                }
            }
        }

        // Hook on core::CSkillRestoration::OnProcessing (Skill.dll 0x180090c40, 700.2 x64;
        // skill 30001 = Restoration). Only tracks casts initiated by the local player
        // (caster == localCharacter) on self or another player. CMessage by value arrives as a
        // hidden pointer in r8 (Skill.dll decompile signature: OnProcessing(this, SSkillContext*, CMessage*)).
        static void __fastcall hookedHealingOnProcessing(void* handler, SkillContext* ctx, MintMessage* msg) {
            void* caster = nullptr;
            uint64_t targetId = 0;

            if (g_instance != nullptr && ctx != nullptr) {
                auto localChar = ground::localCharacter();
                if (localChar != nullptr && ctx->me == localChar) {
                    caster = localChar;
                    targetId = peekMsgU64Safe(msg);
                }
            }

            if (g_origHealingOnProcessing != nullptr) {
                g_origHealingOnProcessing(handler, ctx, msg);
            }

            if (g_instance != nullptr && caster != nullptr && targetId != 0) {
                g_instance->onRestorationCast(caster, targetId);
            }
        }

        // ---- DDS decoding into a managed D3D9 texture (A1R5G5B5, A8R8G8B8, and DXT1) ----

        struct DecodedDdsInfo {
            uint32_t width{ 0 };
            uint32_t height{ 0 };
            uint32_t minX{ 0 };
            uint32_t minY{ 0 };
            uint32_t maxX{ 0 };
            uint32_t maxY{ 0 };
            bool hasBounds{ false };
        };

        static void rgb565ToRgb888(uint16_t c, uint32_t& r, uint32_t& g, uint32_t& b) {
            r = ((c >> 11) & 31) * 255 / 31;
            g = ((c >> 5) & 63) * 255 / 63;
            b = (c & 31) * 255 / 31;
        }

        static IDirect3DTexture9* createTextureFromDds(IDirect3DDevice9* device, const uint8_t* bytes, uint32_t size,
            DecodedDdsInfo& out)
        {
            constexpr uint32_t headerSize = 128;

            if (device == nullptr || bytes == nullptr || size < headerSize || memcmp(bytes, "DDS ", 4) != 0) {
                return nullptr;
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

            if (width == 0 || height == 0 || width > 2048 || height > 2048) {
                return nullptr;
            }

            const bool isDxt1 = ((pfFlags & 0x4u) != 0 && memcmp(fourcc, "DXT1", 4) == 0);
            const bool isA1R5G5B5 = (!isDxt1 && bpp == 16 && rm == 0x7C00 && gm == 0x03E0 && bm == 0x001F && am == 0x8000);
            const bool isA8R8G8B8 = (!isDxt1 && bpp == 32 && rm == 0x00FF0000 && gm == 0x0000FF00 && bm == 0x000000FF);

            if (!isDxt1 && !isA1R5G5B5 && !isA8R8G8B8) {
                return nullptr;
            }

            if (isDxt1) {
                uint32_t bx = max(1u, (width + 3) / 4);
                uint32_t by = max(1u, (height + 3) / 4);
                if (size < headerSize + bx * by * 8) {
                    return nullptr;
                }
            }
            else {
                const uint32_t bytesPerPixel = bpp / 8;
                if (size < headerSize + width * height * bytesPerPixel) {
                    return nullptr;
                }
            }

            IDirect3DTexture9* tex = nullptr;

            if (FAILED(device->CreateTexture(width, height, 1, 0, D3DFMT_A8R8G8B8, D3DPOOL_MANAGED, &tex, nullptr)) ||
                tex == nullptr)
            {
                return nullptr;
            }

            D3DLOCKED_RECT locked{};

            if (FAILED(tex->LockRect(0, &locked, nullptr, 0))) {
                tex->Release();
                return nullptr;
            }

            uint32_t minX = width, minY = height, maxX = 0, maxY = 0;
            bool anyOpaque = false;

            auto recordPixel = [&](uint32_t x, uint32_t y, uint32_t argb) {
                if ((argb >> 24) > 16) {
                    if (!anyOpaque) {
                        minX = maxX = x;
                        minY = maxY = y;
                        anyOpaque = true;
                    }
                    else {
                        if (x < minX) minX = x;
                        if (x > maxX) maxX = x;
                        if (y < minY) minY = y;
                        if (y > maxY) maxY = y;
                    }
                }
            };

            const uint8_t* src = bytes + headerSize;

            if (isDxt1) {
                const uint32_t bxCount = max(1u, (width + 3) / 4);
                const uint32_t byCount = max(1u, (height + 3) / 4);

                for (uint32_t by = 0; by < byCount; ++by) {
                    for (uint32_t bx = 0; bx < bxCount; ++bx) {
                        const uint8_t* blk = src + (by * bxCount + bx) * 8;
                        uint16_t c0{}, c1{};
                        uint32_t bits{};
                        memcpy(&c0, blk, 2);
                        memcpy(&c1, blk + 2, 2);
                        memcpy(&bits, blk + 4, 4);

                        uint32_t r0, g0, b0, r1, g1, b1;
                        rgb565ToRgb888(c0, r0, g0, b0);
                        rgb565ToRgb888(c1, r1, g1, b1);

                        uint32_t pal[4]{};
                        pal[0] = 0xFF000000u | (r0 << 16) | (g0 << 8) | b0;
                        pal[1] = 0xFF000000u | (r1 << 16) | (g1 << 8) | b1;

                        if (c0 > c1) {
                            pal[2] = 0xFF000000u | (((2 * r0 + r1) / 3) << 16) | (((2 * g0 + g1) / 3) << 8) | ((2 * b0 + b1) / 3);
                            pal[3] = 0xFF000000u | (((r0 + 2 * r1) / 3) << 16) | (((g0 + 2 * g1) / 3) << 8) | ((b0 + 2 * b1) / 3);
                        }
                        else {
                            pal[2] = 0xFF000000u | (((r0 + r1) / 2) << 16) | (((g0 + g1) / 2) << 8) | ((b0 + b1) / 2);
                            pal[3] = 0x00000000u;
                        }

                        for (uint32_t py = 0; py < 4; ++py) {
                            uint32_t y = by * 4 + py;
                            if (y >= height) continue;
                            auto dst = (uint32_t*)((uint8_t*)locked.pBits + y * locked.Pitch);
                            for (uint32_t px = 0; px < 4; ++px) {
                                uint32_t x = bx * 4 + px;
                                uint32_t code = (bits >> ((py * 4 + px) * 2)) & 3u;
                                if (x < width) {
                                    dst[x] = pal[code];
                                    recordPixel(x, y, pal[code]);
                                }
                            }
                        }
                    }
                }
            }
            else {
                for (uint32_t y = 0; y < height; ++y) {
                    auto dst = (uint32_t*)((uint8_t*)locked.pBits + y * locked.Pitch);

                    if (isA1R5G5B5) {
                        auto row = (const uint16_t*)(src + y * width * 2);

                        for (uint32_t x = 0; x < width; ++x) {
                            uint16_t p = row[x];
                            uint32_t a = (p & 0x8000) ? 0xFF : 0x00;
                            uint32_t r = ((p >> 10) & 31) * 255 / 31;
                            uint32_t g = ((p >> 5) & 31) * 255 / 31;
                            uint32_t b = (p & 31) * 255 / 31;
                            uint32_t argb = (a << 24) | (r << 16) | (g << 8) | b;
                            dst[x] = argb;
                            recordPixel(x, y, argb);
                        }
                    }
                    else {
                        auto row = (const uint32_t*)(src + y * width * 4);

                        for (uint32_t x = 0; x < width; ++x) {
                            uint32_t p = row[x];
                            if (am == 0) {
                                p |= 0xFF000000u;
                            }
                            dst[x] = p;
                            recordPixel(x, y, p);
                        }
                    }
                }
            }

            tex->UnlockRect(0);
            out.width = width;
            out.height = height;
            out.minX = minX;
            out.minY = minY;
            out.maxX = maxX;
            out.maxY = maxY;
            out.hasBounds = anyOpaque;
            return tex;
        }

        // ---- Discrete slot-grid bar sizing math ----

        static float spanForSlots(int slots, float cell) {
            slots = max(1, slots);
            return barPad * 2.0f + slots * cell + (slots - 1) * iconGap;
        }

        static int snapSlotsForSpan(float desiredSpan, float cell, int minSlots, int maxSlots) {
            const float step = cell + iconGap;
            const float avail = desiredSpan - barPad * 2.0f + iconGap;
            const int slots = (int)floorf((avail + step * 0.5f) / step);
            return clamp(slots, minSlots, maxSlots);
        }
    }

    BuffIndicators::BuffIndicators() {
        g_instance = this;
        m_bar.rightToLeft = true;
        m_bar.iconSize = 36.0f;
        rebuildIgnoredConditions();
    }

    void BuffIndicators::rebuildIgnoredConditions() {
        m_ignoredTokens.clear();
        m_ignoredConditionIds.clear();
        m_ignoredConditionNames.clear();

        string text{ m_ignoredConditions.data() };
        size_t pos = 0;

        while (pos <= text.size()) {
            size_t sep = text.find_first_of(",;\r\n", pos);
            if (sep == string::npos) {
                sep = text.size();
            }

            string token = trimCopy(text.substr(pos, sep - pos));
            if (!token.empty()) {
                bool numeric = true;
                size_t digitStart = (!token.empty() && token[0] == '#') ? 1 : 0;
                if (digitStart == token.size()) {
                    numeric = false;
                }
                for (size_t i = digitStart; i < token.size() && numeric; ++i) {
                    if (!isdigit((unsigned char)token[i])) {
                        numeric = false;
                    }
                }

                if (numeric) {
                    try {
                        unsigned long value = stoul(token.substr(digitStart));
                        if (value <= 0xFFFFFFFFul) {
                            uint32_t cid = (uint32_t)value;
                            if (m_ignoredConditionIds.insert(cid).second) {
                                m_ignoredTokens.push_back(to_string(cid));
                            }
                        }
                    }
                    catch (...) {
                    }
                }
                else {
                    string lowered = lowerCopy(token);
                    if (m_ignoredConditionNames.insert(lowered).second) {
                        m_ignoredTokens.push_back(token);
                    }
                }
            }

            if (sep == text.size()) {
                break;
            }
            pos = sep + 1;
        }
    }

    void BuffIndicators::syncIgnoredTextFromTokens() {
        string joined;
        for (size_t i = 0; i < m_ignoredTokens.size(); ++i) {
            if (i > 0) {
                joined += ", ";
            }
            joined += m_ignoredTokens[i];
        }
        strncpy_s(m_ignoredConditions.data(), m_ignoredConditions.size(), joined.c_str(), _TRUNCATE);
        rebuildIgnoredConditions();
        m_pollDirty.store(true, memory_order_release);
    }

    void BuffIndicators::ensureIgnoreCatalog() {
        if (m_ignoreCatalogBuilt) {
            return;
        }

        ensureInit();
        m_ignoreCatalog.clear();

        size_t loadedConds = 0;
        if (g_fns.conditionDescMgr != 0 && g_fns.conditionFind != nullptr) {
            for (uint32_t cid = 0; cid < conditionCount; ++cid) {
                RawConditionInfo cinfo{};
                if (!readConditionDescSafe(cid, cinfo)) {
                    continue;
                }

                string localName = (cinfo.localName != nullptr) ? trimCopy(wideToUtf8(cinfo.localName)) : "";
                string engName = (cinfo.engName != nullptr) ? trimCopy(wideToUtf8(cinfo.engName)) : "";
                if (localName.empty() && engName.empty()) {
                    continue;
                }

                ++loadedConds;

                string displayName = !localName.empty() ? localName : engName;
                if (cid == RainCloudTracker::rainCloudConditionId) {
                    displayName = "Rain Casting";
                }

                IgnoreCatalogEntry e{};
                e.displayName = displayName;
                e.engName = engName;
                e.condId = static_cast<int>(cid);
                e.token = to_string(cid);

                bool showEng = !engName.empty() && lowerCopy(engName) != lowerCopy(displayName);
                if (showEng) {
                    e.comboLabel = displayName + " (#" + e.token + ", " + engName + ")";
                }
                else {
                    e.comboLabel = displayName + " (#" + e.token + ")";
                }

                string search = displayName;
                if (!localName.empty() && lowerCopy(localName) != lowerCopy(displayName)) {
                    search += " " + localName;
                }
                if (!engName.empty()) {
                    search += " " + engName;
                }
                search += " #" + e.token + " " + e.token;
                e.searchText = lowerCopy(move(search));

                m_ignoreCatalog.push_back(move(e));
            }
        }

        // Add tracked skill-based indicators (e.g. Final Hit, Hailstorm, Meditation, Restoration)
        // that aren't already represented by a single condition ID.
        unordered_set<string> seenSkillNames;
        auto addSkillEntry = [&](const char* name, int linkedCondId) {
            if (name == nullptr || name[0] == '\0') {
                return;
            }
            string key = lowerCopy(name);
            if (!seenSkillNames.insert(key).second) {
                return;
            }

            IgnoreCatalogEntry e{};
            e.displayName = name;
            e.engName = name;
            e.condId = linkedCondId;
            e.token = (linkedCondId >= 0) ? to_string(linkedCondId) : string(name);
            if (linkedCondId >= 0) {
                e.comboLabel = string(name) + " (Skill, #" + e.token + ")";
                e.searchText = lowerCopy(string(name) + " skill #" + e.token + " " + e.token);
            }
            else {
                e.comboLabel = string(name) + " (Skill)";
                e.searchText = lowerCopy(string(name) + " skill");
            }
            m_ignoreCatalog.push_back(move(e));
        };

        for (const auto& spec : trackedSkills) {
            addSkillEntry(spec.fallbackName, -1);
        }
        addSkillEntry("Restoration", -1);

        // Sort alphabetically by display name (case-insensitive), then by condition ID.
        sort(m_ignoreCatalog.begin(), m_ignoreCatalog.end(),
            [](const IgnoreCatalogEntry& a, const IgnoreCatalogEntry& b) {
                string la = lowerCopy(a.displayName);
                string lb = lowerCopy(b.displayName);
                if (la != lb) {
                    return la < lb;
                }
                if (a.condId != b.condId) {
                    return a.condId < b.condId;
                }
                return a.comboLabel < b.comboLabel;
            });

        // Only lock in the catalog once game condition descriptions are actually loaded.
        if (loadedConds > 0) {
            m_ignoreCatalogBuilt = true;
        }
    }

    bool BuffIndicators::isCatalogEntryIgnored(const IgnoreCatalogEntry& entry) const {
        if (entry.condId >= 0 && isIgnoredConditionId(static_cast<uint32_t>(entry.condId))) {
            return true;
        }
        if (isIgnoredConditionName(entry.displayName)) {
            return true;
        }
        if (!entry.engName.empty() && isIgnoredConditionName(entry.engName)) {
            return true;
        }
        return false;
    }

    void BuffIndicators::addIgnoredToken(const string& rawToken) {
        string token = trimCopy(rawToken);
        if (token.empty()) {
            return;
        }

        // Normalize leading '#' on numeric tokens.
        bool numeric = true;
        size_t digitStart = (token[0] == '#') ? 1 : 0;
        if (digitStart == token.size()) {
            numeric = false;
        }
        for (size_t i = digitStart; i < token.size() && numeric; ++i) {
            if (!isdigit((unsigned char)token[i])) {
                numeric = false;
            }
        }
        if (numeric) {
            try {
                unsigned long val = stoul(token.substr(digitStart));
                if (val <= 0xFFFFFFFFul) {
                    uint32_t cid = (uint32_t)val;
                    if (m_ignoredConditionIds.count(cid) != 0) {
                        return;
                    }
                    m_ignoredTokens.push_back(to_string(cid));
                    syncIgnoredTextFromTokens();
                }
            }
            catch (...) {
            }
            return;
        }

        string lowered = lowerCopy(token);
        if (m_ignoredConditionNames.count(lowered) != 0) {
            return;
        }
        m_ignoredTokens.push_back(token);
        syncIgnoredTextFromTokens();
    }

    void BuffIndicators::removeIgnoredTokenByIndex(size_t index) {
        if (index >= m_ignoredTokens.size()) {
            return;
        }
        m_ignoredTokens.erase(m_ignoredTokens.begin() + static_cast<ptrdiff_t>(index));
        syncIgnoredTextFromTokens();
    }

    void BuffIndicators::removeIgnoredCatalogEntry(const IgnoreCatalogEntry& entry) {
        string dispLower = lowerCopy(entry.displayName);
        string engLower = lowerCopy(entry.engName);

        bool removed = false;
        for (auto it = m_ignoredTokens.begin(); it != m_ignoredTokens.end();) {
            bool match = false;
            if (entry.condId >= 0 && *it == to_string(entry.condId)) {
                match = true;
            }
            else {
                string tl = lowerCopy(*it);
                if (tl == dispLower || (!engLower.empty() && tl == engLower)) {
                    match = true;
                }
            }
            if (match) {
                it = m_ignoredTokens.erase(it);
                removed = true;
            }
            else {
                ++it;
            }
        }
        if (removed) {
            syncIgnoredTextFromTokens();
        }
    }

    string BuffIndicators::friendlyIgnoredLabel(const string& token) const {
        if (token.empty()) {
            return token;
        }

        bool numeric = true;
        for (char c : token) {
            if (!isdigit((unsigned char)c)) {
                numeric = false;
                break;
            }
        }

        if (numeric) {
            try {
                int cid = stoi(token);
                for (const auto& entry : m_ignoreCatalog) {
                    if (entry.condId == cid) {
                        return entry.displayName + " (#" + token + ")";
                    }
                }
            }
            catch (...) {
            }
            return "Condition #" + token;
        }

        string lowered = lowerCopy(token);
        for (const auto& entry : m_ignoreCatalog) {
            if (lowerCopy(entry.displayName) == lowered ||
                (!entry.engName.empty() && lowerCopy(entry.engName) == lowered))
            {
                return entry.comboLabel;
            }
        }
        return token;
    }

    bool BuffIndicators::isIgnoredConditionId(uint32_t condId) const {
        return m_ignoredConditionIds.count(condId) != 0;
    }

    bool BuffIndicators::isIgnoredConditionName(const string& name) const {
        if (m_ignoredConditionNames.empty()) {
            return false;
        }

        string trimmed = trimCopy(name);
        return !trimmed.empty() && m_ignoredConditionNames.count(lowerCopy(move(trimmed))) != 0;
    }

    BuffIndicators::~BuffIndicators() {
        if (m_timersLoaded) {
            if (m_characterId != 0) {
                snapshotOnlineTimers(m_characterId, Clock::now());
            }
            savePersistedTimers();
        }

        g_instance = nullptr;
        m_useItemDefaultHook.reset();
        m_invPlaySoundHook.reset();
        m_actionPlaySoundHook.reset();
        m_healingProcessHook.reset();
        g_origUseItemDefault = 0;
        g_origInvPlaySound = nullptr;
        g_origActionPlaySound = nullptr;
        g_origHealingOnProcessing = nullptr;
        releaseTextures();
    }

    void BuffIndicators::installFoodHooks() {
        if (!m_useItemDefaultHook) {
            if (auto addr = scan("Pleione.dll", useItemDefaultPattern)) {
                auto hook = make_unique<FunctionHook>(*addr, (uintptr_t)&hookedUseItemDefault);
                if (hook->isValid()) {
                    g_origUseItemDefault = hook->getOriginal();
                    m_useItemDefaultHook = move(hook);
                }
            }
        }

        if (!m_invPlaySoundHook) {
            if (auto addr = scan("Pleione.dll", invPlayItemSoundPattern)) {
                auto hook = make_unique<FunctionHook>(*addr, (uintptr_t)&hookedInvPlaySound);
                if (hook->isValid()) {
                    g_origInvPlaySound = (InvPlaySoundFn)hook->getOriginal();
                    m_invPlaySoundHook = move(hook);
                }
            }
        }

        if (!m_actionPlaySoundHook) {
            if (auto addr = scan("Pleione.dll", actionPlayItemSoundPattern)) {
                auto hook = make_unique<FunctionHook>(*addr, (uintptr_t)&hookedActionPlaySound);
                if (hook->isValid()) {
                    g_origActionPlaySound = (ActionPlaySoundFn)hook->getOriginal();
                    m_actionPlaySoundHook = move(hook);
                }
            }
        }
    }

    void BuffIndicators::installSkillHooks() {
        if (!m_healingProcessHook) {
            if (auto skill = GetModuleHandleA("Skill.dll")) {
                // 606.1 renamed core::CSkillHealing to core::CSkillRestoration (same skill 30001);
                // try the current export first and fall back to the 605.0 name.
                auto addr = (uintptr_t)GetProcAddress(skill,
                    "?OnProcessing@CSkillRestoration@core@@UEBAXAEAUSSkillContext@2@VCMessage@mint@@@Z");
                if (addr == 0) {
                    addr = (uintptr_t)GetProcAddress(skill,
                        "?OnProcessing@CSkillHealing@core@@UEBAXAEAUSkillContext@2@VCMessage@mint@@@Z");
                }
                if (addr != 0) {
                    auto hook = make_unique<FunctionHook>(addr, (uintptr_t)&hookedHealingOnProcessing);
                    if (hook->isValid()) {
                        g_origHealingOnProcessing = (HealingOnProcessingFn)hook->getOriginal();
                        m_healingProcessHook = move(hook);
                    }
                }
            }
        }
    }

    bool BuffIndicators::ensureInit() {
        if (m_isInitialized) {
            return m_isReady;
        }

        m_isInitialized = true;

        if (!ground::init()) {
            log("[BuffIndicators] ground::init failed; local character unavailable.");
            return false;
        }

        if (!g_fns.loaded) {
            g_fns.loaded = true;

            auto esl = GetModuleHandleA("ESL.dll");
            auto standard = GetModuleHandleA("Standard.dll");
            auto skill = GetModuleHandleA("Skill.dll");
            auto mint = GetModuleHandleA("Mint.dll");
            const string t = eslStringTmpl;

            if (esl != nullptr) {
                g_fns.stringFromText = (StringFromTextFn)GetProcAddress(esl, ("??0" + t + "@esl@@QEAA@PEB_W@Z").c_str());
                g_fns.stringFree = (StringFreeFn)GetProcAddress(esl, ("??1" + t + "@esl@@QEAA@XZ").c_str());
                g_fns.stringContent = (StringContentFn)GetProcAddress(esl, ("?GetSafeContent@" + t + "@esl@@QEBAPEB_WXZ").c_str());
                g_fns.fileSystem = (uintptr_t)GetProcAddress(esl, "?g_cFileSystemBlock@esl@@3PAEA");
                g_fns.fileLoad = (FileLoadFn)GetProcAddress(esl,
                    "?LoadImmediate@CFileSystem@esl@@QEAAPEBEAEBV?$CStringT@_WVunicode_string_trait@esl@@Vunicode_string_implement@2@@2@AEAKPEAUfile_desc@2@@Z");
                g_fns.fileFree = (FileFreeFn)GetProcAddress(esl, "?FreeImmediate@CFileSystem@esl@@QEAAXPEBE@Z");
            }

            if (standard != nullptr) {
                g_fns.conditionDescMgr = (uintptr_t)GetProcAddress(standard, "?g_cConditionMgrBlock@core@@3PAEA");
                g_fns.conditionFind = (ConditionFindFn)GetProcAddress(standard,
                    "?Find@CConditionDescMgr@core@@QEAAPEBUSConditionDesc@2@W4ECharacterCondition@@@Z");
                g_fns.conditionGetFlag = (ConditionGetFlagFn)GetProcAddress(standard,
                    "?GetFlag@IConditionMgr@core@@QEBA_KK@Z");

                g_fns.isTurnedOn = (IsTurnedOnFn)GetProcAddress(standard, "?IsTurnedOn@ISkillMgr@core@@QEAA_NG@Z");
                g_fns.findSkill = (FindSkillFn)GetProcAddress(standard, "?FindSkill@ISkillMgr@core@@QEAAPEAUSSkillState@2@G@Z");
                g_fns.getSkillLevel = (GetSkillLevelFn)GetProcAddress(standard, "?GetSkillLevel@ISkillMgr@core@@QEBAGG@Z");
                g_fns.getCurrentSkill = (GetCurrentSkillFn)GetProcAddress(standard,
                    "?GetCurrentSkill@ISkillMgr@core@@QEBAGW4ESkillAlternativeType@2@@Z");
                g_fns.getSkillProgress = (GetSkillProgressFn)GetProcAddress(standard,
                    "?GetProgress@ISkillMgr@core@@QEBA?AW4ESkillProgress@2@G@Z");
                g_fns.getStackLimitTime = (GetStackLimitTimeFn)GetProcAddress(standard,
                    "?GetStackLimitTime@ISkillMgr@core@@QEAA_KW4ESkillAlternativeType@2@@Z");
                g_fns.getGlobalTime = (GetGlobalTimeFn)GetProcAddress(standard,
                    "?stdapi_GetGlobalTime@core@@YA_KXZ");
                g_fns.skillHandlerMgr = (SkillHandlerMgrFn)GetProcAddress(standard,
                    "?Instance@CSkillHandlerMgr@core@@SAAEAV12@XZ");
                g_fns.findHandler = (FindHandlerFn)GetProcAddress(standard,
                    "?FindHandler@CSkillHandlerMgr@core@@QEAAPEBVISkillHandler@2@G@Z");
                g_fns.getLevelDesc = (LevelDescFn)GetProcAddress(standard,
                    "?GetCurLevelDesc@ISkillHandler@core@@QEBAPEBUSSkillLevelDesc@2@AEAUSSkillContext@2@@Z");

                g_fns.skillDescMgr = (SkillDescMgrFn)GetProcAddress(standard, "?Instance@CSkillDescMgr@core@@SAAEAV12@XZ");
                g_fns.skillDescReady = (SkillDescReadyFn)GetProcAddress(standard, "?IsInitialized@CSkillDescMgr@core@@QBE_NXZ");
                g_fns.findSkillDesc = (FindSkillDescFn)GetProcAddress(standard,
                    "?Find@CSkillDescMgr@core@@QEBAPEBUSSkillDesc@2@GW4ERaceType@@@Z");

                g_fns.raceType = (RaceTypeFn)GetProcAddress(standard, "?GetType@IParameterBase2@core@@QEBAKXZ");
                g_fns.isStatusDead = (ParamBoolFn)GetProcAddress(standard, "?IsStatusDead@IParameter@core@@QEBA_NXZ");
                g_fns.getRebirthCount = (ParamU16Fn)GetProcAddress(standard, "?GetRebirthCount@IParameterBase2@core@@QEBAGXZ");
                g_fns.getAppearanceAge = (ParamU16Fn)GetProcAddress(standard, "?GetAppearanceAge@IParameter@core@@QEBAGXZ");
                g_fns.getAge = (ParamU16Fn)GetProcAddress(standard, "?GetAge@IParameterBase2@core@@QEBAGXZ");
                g_fns.featureMatrixInst = (FeatureMatrixInstFn)GetProcAddress(standard, "?Instance@CFeatureMatrix@core@@SAAEAV12@XZ");
                g_fns.featureIsEnable = (FeatureIsEnableFn)GetProcAddress(standard, "?IsEnable@CFeatureMatrix@core@@QEBA_NW4_EGameFeature@2@@Z");

                g_fns.getLifeMax = (ParamFloatFn)GetProcAddress(standard, "?GetLifeMax@IParameterBase2@core@@QEAAMXZ");
                g_fns.getManaMax = (ParamFloatFn)GetProcAddress(standard, "?GetManaMax@IParameterBase2@core@@QEAAMXZ");
                g_fns.getStaminaMax = (ParamFloatFn)GetProcAddress(standard, "?GetStaminaMax@IParameterBase2@core@@QEAAMXZ");
                g_fns.getStrength = (ParamFloatFn)GetProcAddress(standard, "?GetStrength@IParameter@core@@QEAAMXZ");
                g_fns.getIntelligence = (ParamFloatFn)GetProcAddress(standard, "?GetIntelligence@IParameter@core@@QEAAMXZ");
                g_fns.getDexterity = (ParamFloatFn)GetProcAddress(standard, "?GetDexterity@IParameter@core@@QEAAMXZ");
                g_fns.getWill = (ParamFloatFn)GetProcAddress(standard, "?GetWill@IParameter@core@@QEAAMXZ");
                g_fns.getLuck = (ParamFloatFn)GetProcAddress(standard, "?GetLuck@IParameter@core@@QEAAMXZ");
                g_fns.getDefense = (ParamI16Fn)GetProcAddress(standard, "?GetDefense@IParameter@core@@QEAAFXZ");
                g_fns.getProtect = (ParamFloatFn)GetProcAddress(standard, "?GetProtect@IParameter@core@@QEAAMXZ");
                g_fns.getAttackMin = (ParamWeaponI16Fn)GetProcAddress(standard, "?GetAttackMin@IParameter@core@@QEAAFW4EWeaponParameterType@@@Z");
                g_fns.getAttackMax = (ParamWeaponI16Fn)GetProcAddress(standard, "?GetAttackMax@IParameter@core@@QEAAFW4EWeaponParameterType@@@Z");
                g_fns.getCritical = (ParamWeaponBoolFloatFn)GetProcAddress(standard, "?GetCritical@IParameter@core@@QEAAMW4EWeaponParameterType@@_N@Z");
                g_fns.getRate = (ParamWeaponBoolI16Fn)GetProcAddress(standard, "?GetRate@IParameter@core@@QEAAFW4EWeaponParameterType@@_N@Z");

                g_fns.getCondStr = (ParamFloatFn)GetProcAddress(standard, "?GetconditionStr@IParameterBase2@core@@QEAAMXZ");
                g_fns.getCondInt = (ParamFloatFn)GetProcAddress(standard, "?GetconditionInt@IParameterBase2@core@@QEAAMXZ");
                g_fns.getCondDex = (ParamFloatFn)GetProcAddress(standard, "?GetconditionDex@IParameterBase2@core@@QEAAMXZ");
                g_fns.getCondWill = (ParamFloatFn)GetProcAddress(standard, "?GetconditionWill@IParameterBase2@core@@QEAAMXZ");
                g_fns.getCondLuck = (ParamFloatFn)GetProcAddress(standard, "?GetconditionLuck@IParameterBase2@core@@QEAAMXZ");

                g_fns.getToxicStr = (ParamFloatFn)GetProcAddress(standard, "?GettoxicStr@IParameterBase2@core@@QEAAMXZ");
                g_fns.getToxicInt = (ParamFloatFn)GetProcAddress(standard, "?GettoxicInt@IParameterBase2@core@@QEAAMXZ");
                g_fns.getToxicDex = (ParamFloatFn)GetProcAddress(standard, "?GettoxicDex@IParameterBase2@core@@QEAAMXZ");
                g_fns.getToxicWill = (ParamFloatFn)GetProcAddress(standard, "?GettoxicWill@IParameterBase2@core@@QEAAMXZ");
                g_fns.getToxicLuck = (ParamFloatFn)GetProcAddress(standard, "?GettoxicLuck@IParameterBase2@core@@QEAAMXZ");

                g_fns.itemGetClassId = (ItemGetClassIdFn)GetProcAddress(standard, "?GetDBClassId@IItem@core@@QEBAKXZ");
                g_fns.itemGetQuality = (ItemGetQualityFn)GetProcAddress(standard, "?GetQuality@IItem@core@@QEBAJXZ");
                g_fns.findItemDbDesc = (FindItemDbDescFn)GetProcAddress(standard, "?stdapi_FindItemDBDesc@core@@YAPEBUSItemDBDesc@@K@Z");
                g_fns.itemDescGetName = (ItemDescStrFn)GetProcAddress(standard,
                    ("?GetName@SItemDBDesc@@QEBAAEBV" + t + "@esl@@XZ").c_str());
                g_fns.itemDescGetImageName = (ItemDescStrFn)GetProcAddress(standard,
                    ("?GetImageName@SItemDBDesc@@QEBAAEBV" + t + "@esl@@XZ").c_str());
            }

            if (skill != nullptr) {
                g_fns.durBerserk = (SkillDurationFn)GetProcAddress(skill,
                    "?_GetDuration@CSkillBerserker@core@@AEBAKAEAUSSkillContext@2@@Z");
                g_fns.durFinalHit = (SkillDurationFn)GetProcAddress(skill,
                    "?get_duration@CSkillInfiniteSlash@core@@AEBAKAEAUSSkillContext@2@@Z");
                g_fns.durFinalShot = (SkillDurationFn)GetProcAddress(skill,
                    "?get_duration@CSkillFinalShot@core@@AEBAKAEAUSSkillContext@2@@Z");
                g_fns.durWindGuard = (SkillDurationFn)GetProcAddress(skill,
                    "?get_duration@CSkillWindBreaker@core@@AEBAKAEAUSSkillContext@2@@Z");
                g_fns.durDemigod = (SkillDurationFn)GetProcAddress(skill,
                    "?get_duration@CSkillDemigodTransform@core@@AEBAKAEBUSSkillContext@2@@Z");
                g_fns.durHailstorm = (SkillDurationFn)GetProcAddress(skill,
                    "?_GetSkillDuration@CSkillBlizzardStrike@core@@AEBAKAEAUSSkillContext@2@@Z");
                g_fns.hailstormGetPrepareTime = (HailstormPrepareTimeFn)GetProcAddress(skill,
                    "?_GetPrepareTime@CSkillBlizzardStrike@core@@AEBA_KAEAUSSkillContext@2@@Z");
                g_fns.hailstormGetCurrentPhase = (HailstormPhaseFn)GetProcAddress(skill,
                    "?_GetCurrentPhase@CSkillBlizzardStrike@core@@AEBAEAEAUSSkillContext@2@@Z");
                g_fns.hailstormGetMaxPhase = (HailstormPhaseFn)GetProcAddress(skill,
                    "?_GetMaxPhase@CSkillBlizzardStrike@core@@AEBAEAEAUSSkillContext@2@@Z");
            }

            if (mint != nullptr) {
                g_fns.msgReadU64 = (MsgReadU64Fn)GetProcAddress(mint, "?ReadU64@CMessage@mint@@QEAA_KXZ");
                g_fns.getObjectId = (GetObjectIdFn)GetProcAddress(mint, "?GetObjectId@CObject@mint@@QEBA_KXZ");
            }
        }

        installFoodHooks();
        installSkillHooks();
        m_restorationCondLoaded = registerCustomCondition(restorationConditionSpec);
        m_musicBuffCondLoaded = registerCustomCondition(musicBuffConditionSpec);
        if (g_fns.getObjectId != nullptr && (m_restorationCondLoaded || m_musicBuffCondLoaded || g_fns.isStatusDead != nullptr)) {
            addCharacterUpdateCallback([this](uintptr_t character) {
                onCharacterUpdate(character);
            });
        }
        loadPersistedTimers();

        m_isReady = g_fns.conditionGetFlag != nullptr && g_fns.isTurnedOn != nullptr && g_fns.findSkill != nullptr;

        log("[BuffIndicators] %s (icons: %s, food hooks: %s/%s/%s, restoration hook: %s, overhead icons: rest=%s music=%s)",
            m_isReady ? "Ready" : "Failed to resolve core functions",
            (g_fns.fileSystem != 0 && g_fns.fileLoad != nullptr) ? "yes" : "no",
            m_useItemDefaultHook ? "yes" : "no",
            m_invPlaySoundHook ? "yes" : "no",
            m_actionPlaySoundHook ? "yes" : "no",
            m_healingProcessHook ? "yes" : "no",
            m_restorationCondLoaded ? "yes" : "no",
            m_musicBuffCondLoaded ? "yes" : "no");

        if (g_fns.itemDescGetImageName == nullptr) {
            log("[BuffIndicators] SItemDBDesc::GetImageName is not exported in this client; item buff icons fall back to their names.");
        }

        return m_isReady;
    }

    void BuffIndicators::loadItemBuffDb() {
        if (m_itemDbLoaded) {
            return;
        }

        m_itemDbLoaded = true;

        const uint8_t* raw = nullptr;
        uint32_t rawSize = 0;

        if (!readGameFileRaw(L"data/db/itemdb.xml", raw, rawSize)) {
            log("[BuffIndicators] Failed to load data/db/itemdb.xml for consumable buffs.");
            return;
        }

        // Convert UTF-16LE if needed, otherwise scan UTF-8 bytes directly without copying the whole file.
        string utf8Owned;
        const char* data = (const char*)raw;
        size_t len = rawSize;

        if (rawSize >= 2 && raw[0] == 0xFF && raw[1] == 0xFE) {
            auto wlen = (int)((rawSize - 2) / 2);
            auto needed = WideCharToMultiByte(CP_UTF8, 0, (const wchar_t*)(raw + 2), wlen, nullptr, 0, nullptr, nullptr);
            if (needed > 0) {
                utf8Owned.resize((size_t)needed);
                WideCharToMultiByte(CP_UTF8, 0, (const wchar_t*)(raw + 2), wlen, utf8Owned.data(), needed, nullptr, nullptr);
                data = utf8Owned.data();
                len = utf8Owned.size();
            }
        }

        const char* end = data + len;
        constexpr const char* itemTag = "<Mabi_Item";
        const size_t itemTagLen = strlen(itemTag);
        const char* cur = data;

        while (cur + itemTagLen < end) {
            const char* tagStart = (const char*)memchr(cur, '<', (size_t)(end - cur - itemTagLen));
            if (tagStart == nullptr) {
                break;
            }
            if (memcmp(tagStart, itemTag, itemTagLen) != 0) {
                cur = tagStart + 1;
                continue;
            }

            const char* tagEnd = (const char*)memchr(tagStart + itemTagLen, '>', (size_t)(end - (tagStart + itemTagLen)));
            if (tagEnd == nullptr) {
                break;
            }
            cur = tagEnd + 1;

            // Fast skip: only items mentioning "duration" (food/buff timers) or "food_toxic" (potion toxicity) matter.
            bool mentionsRelevant = false;
            for (const char* q = tagStart + itemTagLen; q + 8 <= tagEnd; ++q) {
                if ((q[0] == 'd' || q[0] == 'D') &&
                    (q[1] == 'u' || q[1] == 'U') &&
                    (q[2] == 'r' || q[2] == 'R') &&
                    (q[3] == 'a' || q[3] == 'A') &&
                    (q[4] == 't' || q[4] == 'T') &&
                    (q[5] == 'i' || q[5] == 'I') &&
                    (q[6] == 'o' || q[6] == 'O') &&
                    (q[7] == 'n' || q[7] == 'N'))
                {
                    mentionsRelevant = true;
                    break;
                }
                if (q + 10 <= tagEnd &&
                    (q[0] == 'f' || q[0] == 'F') &&
                    (q[1] == 'o' || q[1] == 'O') &&
                    (q[2] == 'o' || q[2] == 'O') &&
                    (q[3] == 'd' || q[3] == 'D') &&
                    q[4] == '_' &&
                    (q[5] == 't' || q[5] == 'T') &&
                    (q[6] == 'o' || q[6] == 'O') &&
                    (q[7] == 'x' || q[7] == 'X') &&
                    (q[8] == 'i' || q[8] == 'I') &&
                    (q[9] == 'c' || q[9] == 'C'))
                {
                    mentionsRelevant = true;
                    break;
                }
            }
            if (!mentionsRelevant) {
                continue;
            }

            string idStr;
            if (!extractXmlAttr(tagStart, tagEnd, "ID", idStr)) {
                continue;
            }

            uint32_t itemId = (uint32_t)strtoul(idStr.c_str(), nullptr, 10);
            if (itemId == 0) {
                continue;
            }

            // 0. Parse item toxicity points: (uint32_t)(Food_Amount * Food_Toxic) (matches Standard.dll 0x10013b1b).
            string toxicStr, amountStr;
            if (extractXmlAttr(tagStart, tagEnd, "Food_Toxic", toxicStr) &&
                extractXmlAttr(tagStart, tagEnd, "Food_Amount", amountStr))
            {
                float foodToxic = (float)atof(toxicStr.c_str());
                float foodAmount = (float)atof(amountStr.c_str());
                if (foodToxic > 0.0f && foodAmount > 0.0f) {
                    uint32_t itemToxic = (uint32_t)(foodAmount * foodToxic);
                    if (itemToxic > 0) {
                        m_itemToxicDb[itemId] = itemToxic;
                    }
                }
            }

            // 1. Parse FoodEffectXML="<food_effect><buffer ...>" if present.
            string foodXmlRaw;
            if (extractXmlAttr(tagStart, tagEnd, "FoodEffectXML", foodXmlRaw) && !foodXmlRaw.empty()) {
                string xml = unescapeXmlAttr(foodXmlRaw);
                string nameStr, imgStr;
                extractXmlAttr(tagStart, tagEnd, "Text_Name0", nameStr);
                extractXmlAttr(tagStart, tagEnd, "File_InvImage", imgStr);

                FoodBuffDbEntry dbEntry{};
                dbEntry.fallbackName = move(nameStr);
                dbEntry.invImage = move(imgStr);

                int curMinQ = 0;
                int curMaxQ = 100;
                bool inBuffer = false;
                FoodBufferBlock curBlock{};

                const char* x = xml.data();
                const char* xEnd = x + xml.size();

                while (x < xEnd) {
                    const char* lt = (const char*)memchr(x, '<', (size_t)(xEnd - x));
                    if (lt == nullptr) break;
                    const char* gt = (const char*)memchr(lt, '>', (size_t)(xEnd - lt));
                    if (gt == nullptr) break;

                    const char* t = lt + 1;
                    while (t < gt && isspace((unsigned char)*t)) ++t;

                    bool closing = false;
                    if (t < gt && *t == '/') {
                        closing = true;
                        ++t;
                    }

                    const char* nameStart = t;
                    while (t < gt && !isspace((unsigned char)*t) && *t != '/') ++t;
                    string tagName(nameStart, t);
                    transform(tagName.begin(), tagName.end(), tagName.begin(), [](unsigned char c) { return (char)tolower(c); });

                    if (tagName == "quality") {
                        if (closing) {
                            curMinQ = 0;
                            curMaxQ = 100;
                        }
                        else {
                            string qval;
                            if (extractXmlAttr(t, gt, "value", qval)) {
                                auto tilde = qval.find('~');
                                if (tilde != string::npos) {
                                    curMinQ = atoi(qval.c_str());
                                    curMaxQ = atoi(qval.c_str() + tilde + 1);
                                }
                                else {
                                    curMinQ = curMaxQ = atoi(qval.c_str());
                                }
                            }
                        }
                    }
                    else if (tagName == "buffer") {
                        if (closing) {
                            if (inBuffer && curBlock.durationSec > 0 && !curBlock.effects.empty()) {
                                dbEntry.blocks.push_back(move(curBlock));
                            }
                            inBuffer = false;
                            curBlock = {};
                        }
                        else {
                            curBlock = {};
                            curBlock.minQuality = curMinQ;
                            curBlock.maxQuality = curMaxQ;
                            string durStr, randStr;
                            if (extractXmlAttr(t, gt, "duration_sec", durStr)) {
                                curBlock.durationSec = (uint32_t)strtoul(durStr.c_str(), nullptr, 10);
                            }
                            if (extractXmlAttr(t, gt, "random", randStr)) {
                                transform(randStr.begin(), randStr.end(), randStr.begin(), [](unsigned char c) { return (char)tolower(c); });
                                curBlock.isRandomPick = (randStr == "true" || randStr == "1");
                            }
                            inBuffer = true;
                        }
                    }
                    else if (tagName == "effect" && inBuffer && !closing) {
                        string paramStr, amtStr;
                        if (extractXmlAttr(t, gt, "param", paramStr) && extractXmlAttr(t, gt, "amount", amtStr)) {
                            transform(paramStr.begin(), paramStr.end(), paramStr.begin(), [](unsigned char c) { return (char)tolower(c); });
                            float amt = (float)atof(amtStr.c_str());
                            if (!paramStr.empty() && amt != 0.0f) {
                                curBlock.effects.push_back({ move(paramStr), amt });
                            }
                        }
                    }

                    x = gt + 1;
                }

                if (!dbEntry.blocks.empty()) {
                    m_foodBuffDb[itemId] = move(dbEntry);
                }
            }

            // 2. Parse XML="<xml duration=... />" or character_condition_duration="..." on usable items/potions.
            string itemXmlRaw, catStr;
            if (extractXmlAttr(tagStart, tagEnd, "Category", catStr) &&
                catStr.find("/usable/") != string::npos &&
                extractXmlAttr(tagStart, tagEnd, "XML", itemXmlRaw) && !itemXmlRaw.empty())
            {
                string xml = unescapeXmlAttr(itemXmlRaw);
                const char* xs = xml.data();
                const char* xe = xs + xml.size();

                float durSec = 0.0f;
                string condName;
                string ccDurStr, durStr;

                string catLower = catStr;
                transform(catLower.begin(), catLower.end(), catLower.begin(), [](unsigned char c) { return (char)tolower(c); });

                if (extractXmlAttr(xs, xe, "character_condition_duration", ccDurStr)) {
                    float ms = (float)atof(ccDurStr.c_str());
                    if (ms > 0.0f) {
                        durSec = ms / 1000.0f;
                    }
                    extractXmlAttr(xs, xe, "character_condition", condName);
                }
                else if (extractXmlAttr(xs, xe, "duration", durStr)) {
                    float val = (float)atof(durStr.c_str());
                    if (val > 0.0f) {
                        // Tendering potions (/combatpower_weaken/) store XML duration in minutes (server multiplies by 60,000 ms).
                        durSec = (catLower.find("/combatpower_weaken/") != string::npos) ? (val * 60.0f) : val;
                    }
                }

                if (durSec > 0.0f) {
                    PotionBuffDbEntry pEntry{};
                    pEntry.durationSec = durSec;
                    pEntry.conditionEngName = move(condName);
                    extractXmlAttr(tagStart, tagEnd, "File_InvImage", pEntry.invImage);
                    pEntry.targetConds = targetCondsForPotionCategory(catLower);
                    m_potionBuffDb[itemId] = move(pEntry);
                }
            }
        }

        freeGameFileRaw(raw);

        // Register timed potions whose durations are hardcoded in server logic (no XML duration attribute in itemdb.xml).
        // Uses try_emplace so any explicit XML duration from itemdb.xml takes precedence.
        auto addBuiltinPotion = [&](uint32_t itemId, float durSec, initializer_list<uint32_t> conds, const char* engName = "") {
            PotionBuffDbEntry entry{};
            entry.durationSec = durSec;
            entry.conditionEngName = engName;
            entry.targetConds.assign(conds.begin(), conds.end());
            m_potionBuffDb.try_emplace(itemId, move(entry));
        };

        // Combat 2x EXP Potions (CC 9 online-time / CC 66 real-time DoubleCombatExp)
        addBuiltinPotion(91034,  300.0f, { 9, 66 }, "DoubleCombatExp"); // 5 min
        addBuiltinPotion(91057, 1800.0f, { 9, 66 }, "DoubleCombatExp"); // 30 min (online)
        addBuiltinPotion(91058, 7200.0f, { 9, 66 }, "DoubleCombatExp"); // 2 hrs (online)
        addBuiltinPotion(91074, 1800.0f, { 66, 9 }, "DoubleCombatExp"); // 30 min (real-time)
        addBuiltinPotion(91075, 7200.0f, { 66, 9 }, "DoubleCombatExp"); // 2 hrs (real-time)
        addBuiltinPotion(91159,  600.0f, { 9, 66 }, "DoubleCombatExp"); // Hong Bao (10 min)

        // Tendering Potions without XML duration (CC 31 Weaken)
        addBuiltinPotion(63059,  300.0f, { 31 }, "Weaken"); // 5 min
        addBuiltinPotion(63060,  300.0f, { 31 }, "Weaken"); // 5 min
        addBuiltinPotion(63706,  300.0f, { 31 }, "Weaken"); // 5 min
        addBuiltinPotion(63707,  300.0f, { 31 }, "Weaken"); // 5 min
        addBuiltinPotion(91005, 2160.0f, { 31 }, "Weaken"); // 36 min

        // High Gathering Speed Potions (CC 51 Fast Collect)
        addBuiltinPotion(63068,  300.0f, { 51 }, "Fast Collect"); // 5 min
        addBuiltinPotion(85032,  300.0f, { 51 }, "Fast Collect"); // 5 min
        addBuiltinPotion(85532,  300.0f, { 51 }, "Fast Collect"); // 5 min

        loadCustomPotions();

        log("[BuffIndicators] Loaded %u food, %u timed potion, and %u toxic item definitions from data/db/itemdb.xml",
            (unsigned)m_foodBuffDb.size(), (unsigned)m_potionBuffDb.size(), (unsigned)m_itemToxicDb.size());
    }

    string BuffIndicators::customPotionsPath() const {
        if (g_kanan == nullptr) {
            return {};
        }

        auto base = g_kanan->getPath();
        if (base.empty()) {
            return {};
        }

        return base + "\\KananBuffPotions.json";
    }

    // Optional user override file (KananBuffPotions.json) for server-scripted custom potions whose durations
    // aren't in client itemdb.xml, e.g.:
    //   [ { "itemId": 541400, "durationSec": 1800, "conditionId": 65 } ]
    void BuffIndicators::loadCustomPotions() {
        auto path = customPotionsPath();
        if (path.empty()) {
            return;
        }

        ifstream in(path, ios::binary);
        if (!in.is_open()) {
            return;
        }

        string content((istreambuf_iterator<char>(in)), istreambuf_iterator<char>());
        if (content.empty()) {
            return;
        }

        size_t pos = 0;
        size_t count = 0;

        while (pos < content.size()) {
            auto objStart = content.find('{', pos);
            if (objStart == string::npos) break;
            auto objEnd = content.find('}', objStart);
            if (objEnd == string::npos) break;

            string obj = content.substr(objStart, objEnd - objStart + 1);
            int64_t itemId64 = 0;
            float durSec = 0.0f;
            int64_t condId64 = -1;
            string condName;

            extractJsonInt64(obj, "itemId", itemId64);
            extractJsonFloat(obj, "durationSec", durSec);
            extractJsonInt64(obj, "conditionId", condId64);
            extractJsonString(obj, "conditionName", condName);

            if (itemId64 > 0 && durSec > 0.0f) {
                PotionBuffDbEntry entry{};
                entry.durationSec = durSec;
                entry.conditionEngName = move(condName);
                if (condId64 >= 0 && condId64 < (int64_t)conditionCount) {
                    entry.targetConds.push_back((uint32_t)condId64);
                }
                m_potionBuffDb[(uint32_t)itemId64] = move(entry);
                ++count;
            }

            pos = objEnd + 1;
        }

        if (count > 0) {
            log("[BuffIndicators] Loaded %u custom potion override(s) from KananBuffPotions.json", (unsigned)count);
        }
    }

    string BuffIndicators::timerStorePath() const {
        if (g_kanan == nullptr) {
            return {};
        }

        auto base = g_kanan->getPath();
        if (base.empty()) {
            return {};
        }

        return base + "\\KananBuffTimers.json";
    }

    void BuffIndicators::loadPersistedTimers() {
        if (m_timersLoaded) {
            return;
        }
        m_timersLoaded = true;

        auto path = timerStorePath();
        if (path.empty()) {
            return;
        }

        ifstream in(path, ios::binary);
        if (!in.is_open()) {
            return;
        }

        string content((istreambuf_iterator<char>(in)), istreambuf_iterator<char>());
        if (content.empty()) {
            return;
        }

        const int64_t nowEpoch = nowEpochSec();
        size_t pos = 0;
        size_t loadedCount = 0;
        size_t loadedToxicCount = 0;

        // Parse each character object:
        //   { "characterId": "...", "characterName": "...", "toxic": { ... }, "timers": [ { ... }, ... ] }
        while (true) {
            auto cidKey = content.find("\"characterId\"", pos);
            if (cidKey == string::npos) break;

            auto timersKey = content.find("\"timers\"", cidKey);
            if (timersKey == string::npos) break;

            auto arrStart = content.find('[', timersKey);
            if (arrStart == string::npos) break;
            auto arrEnd = content.find(']', arrStart);
            if (arrEnd == string::npos) break;

            string charHeader = content.substr(cidKey, timersKey - cidKey);
            string charIdStr;
            uint64_t charId = 0;
            if (extractJsonString(charHeader, "characterId", charIdStr)) {
                charId = strtoull(charIdStr.c_str(), nullptr, 10);
            }

            if (charId != 0) {
                string charName;
                if (extractJsonString(charHeader, "characterName", charName) && !charName.empty()) {
                    m_characterNames[charId] = move(charName);
                }

                // Parse optional per-character potion toxicity state.
                auto toxicKey = charHeader.find("\"toxic\"");
                if (toxicKey != string::npos) {
                    auto tObjStart = charHeader.find('{', toxicKey);
                    auto tObjEnd = (tObjStart != string::npos) ? charHeader.find('}', tObjStart) : string::npos;
                    if (tObjStart != string::npos && tObjEnd != string::npos) {
                        string tObj = charHeader.substr(tObjStart, tObjEnd - tObjStart + 1);
                        PersistedToxicState pt{};
                        extractJsonFloat(tObj, "value", pt.toxic);
                        extractJsonFloat(tObj, "secToNextTick", pt.secToNextTick);
                        extractJsonBool(tObj, "wasPoisoned", pt.wasPoisoned);
                        extractJsonBool(tObj, "estimated", pt.isEstimated);
                        extractJsonBool(tObj, "sawFastRecovery", pt.sawFastRecovery);
                        extractJsonInt64(tObj, "lastDrinkEpochSec", pt.lastDrinkEpochSec);

                        if (pt.toxic > 0.01f || pt.wasPoisoned) {
                            pt.toxic = max(0.0f, pt.toxic);
                            pt.secToNextTick = clamp(pt.secToNextTick, 1.0f, 60.0f);
                            m_persistedToxic[charId] = pt;
                            ++loadedToxicCount;
                        }
                    }
                }

                size_t cur = arrStart + 1;
                while (cur < arrEnd) {
                    auto objStart = content.find('{', cur);
                    if (objStart == string::npos || objStart >= arrEnd) break;
                    auto objEnd = content.find('}', objStart);
                    if (objEnd == string::npos || objEnd > arrEnd) break;

                    string obj = content.substr(objStart, objEnd - objStart + 1);
                    int64_t condId64 = -1;
                    float durSec = 0.0f;
                    int64_t endEpoch = 0;
                    float remSec = 0.0f;
                    string modeStr;
                    string nameStr;
                    string invImgStr;

                    extractJsonInt64(obj, "conditionId", condId64);
                    extractJsonFloat(obj, "durationSec", durSec);
                    extractJsonInt64(obj, "endEpochSec", endEpoch);
                    extractJsonFloat(obj, "remainingSec", remSec);
                    extractJsonString(obj, "mode", modeStr);
                    extractJsonString(obj, "name", nameStr);
                    extractJsonString(obj, "invImage", invImgStr);

                    if (condId64 >= 0 && condId64 < (int64_t)conditionCount && condId64 != 130 && durSec > 0.0f) {
                        bool isRealTime = (modeStr != "online");
                        bool stillValid = isRealTime ? (endEpoch > nowEpoch) : (remSec > 1.0f);

                        if (stillValid) {
                            PersistedCondTimer pt{};
                            pt.name = move(nameStr);
                            pt.invImage = move(invImgStr);
                            pt.isRealTime = isRealTime;
                            pt.durationSec = durSec;
                            pt.endEpochSec = endEpoch;
                            pt.remainingSec = isRealTime ? (float)(endEpoch - nowEpoch) : remSec;
                            pt.hasSteadyStart = false;
                            m_persistedCondTimers[charId][(uint32_t)condId64] = move(pt);
                            ++loadedCount;
                        }
                    }

                    cur = objEnd + 1;
                }
            }

            pos = arrEnd + 1;
        }

        if (loadedCount > 0 || loadedToxicCount > 0) {
            log("[BuffIndicators] Restored %u buff timer(s) and %u toxic state(s) from KananBuffTimers.json",
                (unsigned)loadedCount, (unsigned)loadedToxicCount);
        }
    }

    void BuffIndicators::savePersistedTimers() {
        auto path = timerStorePath();
        if (path.empty()) {
            return;
        }

        const int64_t nowEpoch = nowEpochSec();

        // Prune expired timers before writing (leaves other characters' online timers intact).
        for (auto cit = m_persistedCondTimers.begin(); cit != m_persistedCondTimers.end(); ) {
            auto& tmap = cit->second;
            for (auto tit = tmap.begin(); tit != tmap.end(); ) {
                const auto& pt = tit->second;
                bool expired = pt.isRealTime ? (pt.endEpochSec <= nowEpoch) : (pt.remainingSec <= 1.0f);
                if (expired || pt.durationSec <= 0.0f) {
                    tit = tmap.erase(tit);
                }
                else {
                    ++tit;
                }
            }

            if (tmap.empty()) {
                cit = m_persistedCondTimers.erase(cit);
            }
            else {
                ++cit;
            }
        }

        // Prune cleared toxic states.
        for (auto tit = m_persistedToxic.begin(); tit != m_persistedToxic.end(); ) {
            if (tit->second.toxic <= 0.01f && !tit->second.wasPoisoned) {
                tit = m_persistedToxic.erase(tit);
            }
            else {
                ++tit;
            }
        }

        // Union of all character IDs that have either saved timers or saved potion toxicity.
        vector<uint64_t> charIds;
        charIds.reserve(m_persistedCondTimers.size() + m_persistedToxic.size());
        for (const auto& [cid, _] : m_persistedCondTimers) {
            charIds.push_back(cid);
        }
        for (const auto& [cid, _] : m_persistedToxic) {
            charIds.push_back(cid);
        }
        sort(charIds.begin(), charIds.end());
        charIds.erase(unique(charIds.begin(), charIds.end()), charIds.end());

        ofstream out(path, ios::binary | ios::trunc);
        if (!out.is_open()) {
            return;
        }

        out << "{\n";
        out << "  \"version\": 2,\n";
        out << "  \"characters\": [\n";

        for (size_t cIdx = 0; cIdx < charIds.size(); ++cIdx) {
            const uint64_t charId = charIds[cIdx];
            out << "    {\n";
            out << "      \"characterId\": \"" << charId << "\",\n";

            if (auto nit = m_characterNames.find(charId); nit != m_characterNames.end() && !nit->second.empty()) {
                out << "      \"characterName\": \"" << escapeJsonString(nit->second) << "\",\n";
            }

            if (auto toxIt = m_persistedToxic.find(charId); toxIt != m_persistedToxic.end()) {
                const auto& tx = toxIt->second;
                char vbuf[32]{};
                char sbuf[32]{};
                snprintf(vbuf, sizeof(vbuf), "%.1f", max(0.0f, tx.toxic));
                snprintf(sbuf, sizeof(sbuf), "%.1f", clamp(tx.secToNextTick, 1.0f, 60.0f));
                out << "      \"toxic\": {\n";
                out << "        \"value\": " << vbuf << ",\n";
                out << "        \"secToNextTick\": " << sbuf << ",\n";
                out << "        \"wasPoisoned\": " << (tx.wasPoisoned ? "true" : "false") << ",\n";
                out << "        \"estimated\": " << (tx.isEstimated ? "true" : "false") << ",\n";
                out << "        \"sawFastRecovery\": " << (tx.sawFastRecovery ? "true" : "false") << ",\n";
                out << "        \"lastDrinkEpochSec\": " << tx.lastDrinkEpochSec << "\n";
                out << "      },\n";
            }

            out << "      \"timers\": [\n";

            if (auto cmapIt = m_persistedCondTimers.find(charId); cmapIt != m_persistedCondTimers.end()) {
                const auto& tmap = cmapIt->second;
                size_t tIdx = 0;
                for (const auto& [condId, pt] : tmap) {
                    float rem = pt.isRealTime
                        ? (float)max<int64_t>(0, pt.endEpochSec - nowEpoch)
                        : max(0.0f, pt.remainingSec);

                    out << "        {\n";
                    out << "          \"conditionId\": " << condId << ",\n";
                    out << "          \"name\": \"" << escapeJsonString(pt.name) << "\",\n";
                    if (!pt.invImage.empty()) {
                        out << "          \"invImage\": \"" << escapeJsonString(pt.invImage) << "\",\n";
                    }
                    out << "          \"mode\": \"" << (pt.isRealTime ? "realtime" : "online") << "\",\n";
                    out << "          \"durationSec\": " << (int)roundf(pt.durationSec) << ",\n";
                    if (pt.isRealTime) {
                        out << "          \"endEpochSec\": " << pt.endEpochSec << ",\n";
                    }
                    out << "          \"remainingSec\": " << (int)roundf(rem) << "\n";
                    out << "        }" << (++tIdx < tmap.size() ? "," : "") << "\n";
                }
            }

            out << "      ]\n";
            out << "    }" << (cIdx + 1 < charIds.size() ? "," : "") << "\n";
        }

        out << "  ]\n";
        out << "}\n";
        m_lastTimerSave = Clock::now();
    }

    void BuffIndicators::syncPersistedToxic(uint64_t characterId, Clock::time_point now) {
        if (characterId == 0) {
            return;
        }

        if (m_potionToxic.toxic <= 0.01f && !m_potionToxic.active) {
            m_persistedToxic.erase(characterId);
            return;
        }

        PersistedToxicState pt{};
        pt.toxic = max(0.0f, m_potionToxic.toxic);
        pt.wasPoisoned = m_potionToxic.active;
        pt.isEstimated = m_potionToxic.isEstimated;
        pt.sawFastRecovery = m_potionToxic.sawFastRecovery;

        if (m_potionToxic.hasDecayAnchor) {
            float elapsed = chrono::duration<float>(now - m_potionToxic.lastDecayTick).count();
            pt.secToNextTick = clamp(60.0f - elapsed, 1.0f, 60.0f);
        }
        else {
            pt.secToNextTick = 60.0f;
        }

        if (m_potionToxic.hasLastDrink) {
            int64_t ago = (int64_t)llround(max(0.0f, chrono::duration<float>(now - m_potionToxic.lastDrink).count()));
            if (ago < 200) {
                pt.lastDrinkEpochSec = nowEpochSec() - ago;
            }
        }

        m_persistedToxic[characterId] = pt;
    }

    void BuffIndicators::snapshotOnlineTimers(uint64_t characterId, Clock::time_point now) {
        if (characterId == 0) {
            return;
        }

        // Snapshot this character's online potion toxicity alongside online condition timers.
        if (m_potionToxic.hasTrackedToxic || m_potionToxic.active) {
            syncPersistedToxic(characterId, now);
        }

        auto charIt = m_persistedCondTimers.find(characterId);
        if (charIt == m_persistedCondTimers.end()) {
            return;
        }

        for (auto& [condId, pt] : charIt->second) {
            if (pt.isRealTime) {
                continue;
            }
            auto tit = m_conditionTimers.find(condId);
            if (tit != m_conditionTimers.end() && tit->second.active && tit->second.startKnown &&
                tit->second.durationSec > 0.0f)
            {
                float elapsed = chrono::duration<float>(now - tit->second.start).count();
                pt.remainingSec = max(0.0f, tit->second.durationSec - elapsed);
                pt.hasSteadyStart = false;
            }
        }
    }

    void BuffIndicators::recordPersistedTimer(uint64_t characterId, uint32_t condId, const string& name,
        bool isRealTime, Clock::time_point start, float durationSec, const string& invImage)
    {
        if (characterId == 0 || durationSec <= 0.0f) {
            return;
        }

        const auto now = Clock::now();
        float elapsed = max(0.0f, chrono::duration<float>(now - start).count());
        float rem = max(0.0f, durationSec - elapsed);
        if (rem <= 1.0f) {
            return;
        }

        PersistedCondTimer pt{};
        pt.name = name;
        pt.invImage = invImage;
        pt.isRealTime = isRealTime;
        pt.durationSec = durationSec;
        pt.remainingSec = rem;
        pt.endEpochSec = isRealTime ? (nowEpochSec() + (int64_t)llround(rem)) : 0;
        pt.start = start;
        pt.hasSteadyStart = true;

        m_persistedCondTimers[characterId][condId] = move(pt);
        savePersistedTimers();
        log("[BuffIndicators] Saved %s timer for CC %u (%s, %ds)",
            isRealTime ? "realtime" : "online", condId, name.c_str(), (int)llround(rem));
    }

    void BuffIndicators::onItemUseStarting(uint32_t itemClassId, int quality) {
        if (!m_isEnabled || itemClassId == 0 || m_characterId == 0 || ground::localId() != m_characterId) {
            return;
        }

        const auto now = Clock::now();
        m_pendingFoodUse.valid = true;
        m_pendingFoodUse.itemClassId = itemClassId;
        m_pendingFoodUse.quality = clamp(quality, 0, 100);
        m_pendingFoodUse.at = now;

        string invImg = resolveItemInvImage(itemClassId);
        if (!invImg.empty()) {
            m_recentItemUse.valid = true;
            m_recentItemUse.itemClassId = itemClassId;
            m_recentItemUse.invImage = invImg;
            m_recentItemUse.at = now;
        }

        // Also stage an unconfirmed pending potion entry so scripted potions that bypass PlayItemSound
        // still attach their duration when the matching condition transitions from OFF -> ON.
        loadItemBuffDb();
        auto pit = m_potionBuffDb.find(itemClassId);
        if (pit != m_potionBuffDb.end() && pit->second.durationSec > 0.0f) {
            m_pendingPotionBuff.valid = true;
            m_pendingPotionBuff.confirmed = false;
            m_pendingPotionBuff.itemClassId = itemClassId;
            m_pendingPotionBuff.durationSec = pit->second.durationSec;
            m_pendingPotionBuff.conditionEngName = pit->second.conditionEngName;
            m_pendingPotionBuff.invImage = !invImg.empty() ? invImg : pit->second.invImage;
            m_pendingPotionBuff.targetConds = pit->second.targetConds;
            m_pendingPotionBuff.consumedAt = now;
        }
    }

    void BuffIndicators::onItemConsumed(uint32_t itemClassId, bool fromShared) {
        if (!m_isEnabled || itemClassId == 0 || m_characterId == 0 || ground::localId() != m_characterId) {
            return;
        }

        loadItemBuffDb();
        m_pollDirty.store(true, memory_order_release);

        const auto now = Clock::now();

        // 0. Track potion toxicity accumulation (exact CalcToxicRate formula from Standard.dll).
        if (!fromShared) {
            auto toxIt = m_itemToxicDb.find(itemClassId);
            if (toxIt != m_itemToxicDb.end() && toxIt->second > 0) {
                uint32_t elapsedMs = 200000u;
                if (m_potionToxic.hasLastDrink) {
                    double ms = chrono::duration<double, milli>(now - m_potionToxic.lastDrink).count();
                    elapsedMs = (uint32_t)min(200000.0, max(0.0, ms));
                }

                m_potionToxic.toxic = calcToxicRate(m_potionToxic.toxic, elapsedMs, toxIt->second);
                m_potionToxic.hasTrackedToxic = true;
                m_potionToxic.hasLastDrink = true;
                m_potionToxic.lastDrink = now;
                if (!m_potionToxic.hasDecayAnchor) {
                    m_potionToxic.hasDecayAnchor = true;
                    m_potionToxic.lastDecayTick = now;
                }
                if (m_potionToxic.toxic >= 500.0f) {
                    m_potionToxic.sawFastRecovery = false;
                }

                syncPersistedToxic(m_characterId, now);
                savePersistedTimers();
            }
        }

        // 1. Check timed buff potions (Magic Speed Potion, Physical Power Potion, Drop/EXP/Tendering potions, etc.).
        if (!fromShared) {
            string invImg = resolveItemInvImage(itemClassId);
            if (!invImg.empty()) {
                m_recentItemUse.valid = true;
                m_recentItemUse.itemClassId = itemClassId;
                m_recentItemUse.invImage = invImg;
                m_recentItemUse.at = now;
            }

            auto pit = m_potionBuffDb.find(itemClassId);
            if (pit != m_potionBuffDb.end() && pit->second.durationSec > 0.0f) {
                const auto& pEntry = pit->second;
                const string potionImg = !invImg.empty() ? invImg : pEntry.invImage;
                bool appliedImmediately = false;

                // If the target condition is already active (packet arrived before UseItemR, or refreshing an active buff),
                // apply the new duration immediately.
                for (uint32_t cid : pEntry.targetConds) {
                    auto tit = m_conditionTimers.find(cid);
                    if (tit != m_conditionTimers.end() && tit->second.active) {
                        tit->second.start = now;
                        tit->second.startKnown = true;
                        tit->second.durationSec = pEntry.durationSec;
                        tit->second.sourceItemId = itemClassId;
                        if (!potionImg.empty()) {
                            tit->second.invImage = potionImg;
                        }

                        RawConditionInfo cinfo{};
                        if (m_characterId != 0 && readConditionDescSafe(cid, cinfo) &&
                            (cinfo.durationType == 2 || cinfo.durationType == 4))
                        {
                            recordPersistedTimer(m_characterId, cid, conditionNameFromDesc(cinfo, cid),
                                cinfo.durationType == 4, now, pEntry.durationSec, tit->second.invImage);
                        }
                        appliedImmediately = true;
                        break;
                    }
                }

                if (!appliedImmediately && !pEntry.conditionEngName.empty()) {
                    for (auto& [cid, tr] : m_conditionTimers) {
                        if (!tr.active) continue;
                        RawConditionInfo cinfo{};
                        if (readConditionDescSafe(cid, cinfo) && cinfo.engName != nullptr &&
                            equalsIgnoreCase(wideToUtf8(cinfo.engName), pEntry.conditionEngName))
                        {
                            tr.start = now;
                            tr.startKnown = true;
                            tr.durationSec = pEntry.durationSec;
                            tr.sourceItemId = itemClassId;
                            if (!potionImg.empty()) {
                                tr.invImage = potionImg;
                            }

                            if (m_characterId != 0 && (cinfo.durationType == 2 || cinfo.durationType == 4)) {
                                recordPersistedTimer(m_characterId, cid, conditionNameFromDesc(cinfo, cid),
                                    cinfo.durationType == 4, now, pEntry.durationSec, tr.invImage);
                            }
                            appliedImmediately = true;
                            break;
                        }
                    }
                }

                if (!appliedImmediately) {
                    m_pendingPotionBuff.valid = true;
                    m_pendingPotionBuff.confirmed = true;
                    m_pendingPotionBuff.itemClassId = itemClassId;
                    m_pendingPotionBuff.durationSec = pEntry.durationSec;
                    m_pendingPotionBuff.conditionEngName = pEntry.conditionEngName;
                    m_pendingPotionBuff.invImage = potionImg;
                    m_pendingPotionBuff.targetConds = pEntry.targetConds;
                    m_pendingPotionBuff.consumedAt = now;
                }
                else if (m_pendingPotionBuff.valid && m_pendingPotionBuff.itemClassId == itemClassId) {
                    m_pendingPotionBuff.valid = false;
                }
            }
        }

        // 2. Check food buffs (<food_effect><buffer>).
        auto it = m_foodBuffDb.find(itemClassId);
        if (it == m_foodBuffDb.end() || it->second.blocks.empty()) {
            return;
        }

        const auto& dbEntry = it->second;

        bool hasQuality = false;
        int quality = 50;

        if (!fromShared && m_pendingFoodUse.valid && m_pendingFoodUse.itemClassId == itemClassId) {
            float ageSec = chrono::duration<float>(now - m_pendingFoodUse.at).count();
            if (ageSec >= 0.0f && ageSec <= 5.0f) {
                hasQuality = true;
                quality = m_pendingFoodUse.quality;
            }
            m_pendingFoodUse.valid = false;
        }

        // Select the <buffer> block matching quality (or first timed block as fallback).
        const FoodBufferBlock* chosen = nullptr;
        for (const auto& blk : dbEntry.blocks) {
            if (quality >= blk.minQuality && quality <= blk.maxQuality && blk.durationSec > 0) {
                chosen = &blk;
                break;
            }
        }
        if (chosen == nullptr) {
            for (const auto& blk : dbEntry.blocks) {
                if (blk.durationSec > 0) {
                    chosen = &blk;
                    break;
                }
            }
        }
        if (chosen == nullptr) {
            return;
        }

        // Resolve localized item name and inventory image name from live SItemDBDesc (with XML fallback).
        string foodName;
        string invImg;
        const wchar_t* wname = nullptr;
        const wchar_t* wimg = nullptr;

        if (readItemDbNameAndImageSafe(itemClassId, wname, wimg)) {
            if (wname != nullptr && wname[0] != L'\0') {
                foodName = wideToUtf8(wname);
            }
            if (wimg != nullptr && wimg[0] != L'\0') {
                invImg = wideToUtf8(wimg);
            }
        }

        if (foodName.empty()) {
            foodName = !dbEntry.fallbackName.empty() ? dbEntry.fallbackName : ("Food #" + to_string(itemClassId));
        }
        if (invImg.empty()) {
            invImg = dbEntry.invImage;
        }

        // Format tooltip details matching server scaling: int(base * (quality + 100) / 200.0), one stat per line.
        vector<TooltipLine> foodLines;
        if (hasQuality) {
            addLine(foodLines, "Food Buff (Quality " + to_string(quality) + ")", LineTone::Neutral);
        }
        else {
            addLine(foodLines, fromShared ? "Shared Food Buff (base stats)" : "Food Buff (base stats)", LineTone::Neutral);
        }

        const double scale = hasQuality ? ((double)(quality + 100) / 200.0) : 1.0;

        for (const auto& fx : chosen->effects) {
            int val = hasQuality ? (int)(fx.amount * scale) : (int)roundf(fx.amount);
            addSignedStatLine(foodLines, foodParamDisplayName(fx.param), val);
        }

        if (chosen->isRandomPick) {
            addLine(foodLines, "(One random effect applied)", LineTone::Neutral);
        }

        // Eating a new food replaces any previous food buffer on the server.
        m_activeFood.active = true;
        m_activeFood.itemClassId = itemClassId;
        m_activeFood.name = move(foodName);
        m_activeFood.invImage = move(invImg);
        m_activeFood.detailLines = move(foodLines);
        m_activeFood.start = now;
        m_activeFood.durationSec = (float)chosen->durationSec;
        m_pollDirty.store(true, memory_order_release);
    }

    void BuffIndicators::onRestorationCast(void* caster, uint64_t targetId) {
        if ((!m_isEnabled && !m_showRestorationOverhead) || caster == nullptr || targetId == 0) {
            return;
        }

        auto localId = ground::localId();
        if (localId == 0 || (m_characterId != 0 && localId != m_characterId)) {
            return;
        }

        auto skillMgr = readPtrSafe(caster, characterSkillMgr);
        float vars[14]{};
        if (!readSkillVarsSafe(caster, skillMgr, restorationSkillId, vars)) {
            return;
        }

        // Healing_Alpha (30001): Var1 = Instant Heal, Var2 = Tick Interval (ms),
        // Var3 = Heal per tick, Var4 = Buff duration (ms, 10s..40s by rank).
        float durationSec = vars[3] / 1000.0f;
        if (durationSec <= 0.0f) {
            return;
        }

        const bool isSelf = (targetId == localId);
        string targetName;
        if (!isSelf) {
            if (auto targetChar = ground::findCharacter(targetId)) {
                targetName = wideToUtf8(readCharacterNameSafe(targetChar));
            }
        }

        const auto now = Clock::now();
        ActiveRestorationBuff entry{};
        entry.targetId = targetId;
        entry.isSelf = isSelf;
        entry.targetName = move(targetName);
        entry.start = now;
        entry.durationSec = durationSec;
        entry.instantHeal = vars[0];
        entry.tickIntervalSec = vars[1] > 0.0f ? (vars[1] / 1000.0f) : 1.0f;
        entry.healPerTick = vars[2];

        for (auto& existing : m_restorationBuffs) {
            if (existing.targetId == targetId) {
                if (entry.targetName.empty() && !existing.targetName.empty()) {
                    entry.targetName = existing.targetName;
                }
                existing = move(entry);
                {
                    scoped_lock<mutex> _{ m_restorationOverheadMutex };
                    m_restorationTargetIds.insert(targetId);
                    m_hasRestorationWork.store(true, memory_order_release);
                }
                m_pollDirty.store(true, memory_order_release);
                return;
            }
        }

        m_restorationBuffs.push_back(move(entry));
        {
            scoped_lock<mutex> _{ m_restorationOverheadMutex };
            m_restorationTargetIds.insert(targetId);
            m_hasRestorationWork.store(true, memory_order_release);
        }
        m_pollDirty.store(true, memory_order_release);
    }

    void BuffIndicators::syncMusicOverheadTargets() {
        auto* musicTracker = MusicBuffTracker::instance();
        vector<uint64_t> activeIds;
        if (musicTracker != nullptr && m_showMusicBuffOverhead && m_musicBuffCondLoaded) {
            musicTracker->copyActiveOverheadTargets(activeIds);
        }

        scoped_lock<mutex> _{ m_restorationOverheadMutex };
        m_musicOverheadTargetIds.clear();
        for (uint64_t tid : activeIds) {
            m_musicOverheadTargetIds.insert(tid);
        }
        if (!m_musicOverheadTargetIds.empty() || !m_musicOverheadShown.empty()) {
            m_hasMusicOverheadWork.store(true, memory_order_release);
        }
        else {
            m_hasMusicOverheadWork.store(false, memory_order_release);
        }
    }

    void BuffIndicators::onCharacterUpdate(uintptr_t character) {
        const bool doRest = m_hasRestorationWork.load(memory_order_acquire);
        const bool doMusic = m_hasMusicOverheadWork.load(memory_order_acquire);
        if (character == 0 || (!doRest && !doMusic)) {
            return;
        }

        scoped_lock<mutex> _{ m_restorationOverheadMutex };

        uint64_t objId = 0;
        bool objIdLoaded = false;
        auto getObjId = [&]() -> uint64_t {
            if (!objIdLoaded) {
                objId = getObjectIdSafe((const void*)character);
                objIdLoaded = true;
            }
            return objId;
        };

        bool deadChecked = false;
        bool isDead = false;
        auto checkDead = [&]() -> bool {
            if (!deadChecked) {
                isDead = isCharacterDeadSafe((void*)character);
                deadChecked = true;
            }
            return isDead;
        };

        uintptr_t renderEntry = 0;
        bool renderEntryLoaded = false;
        auto getRenderEntry = [&]() -> uintptr_t {
            if (!renderEntryLoaded) {
                renderEntry = (uintptr_t)readPtrSafe((void*)character, characterRenderEntryOffset);
                renderEntryLoaded = true;
            }
            return renderEntry;
        };

        // 1. Restoration overhead condition icon (ID 163).
        if (doRest) {
            const bool hasActiveTargets = (m_isEnabled || m_showRestorationOverhead) && !m_restorationTargetIds.empty();
            if (!hasActiveTargets && m_restorationOverheadShown.empty()) {
                m_hasRestorationWork.store(false, memory_order_release);
            }
            else {
                const uint64_t cid = hasActiveTargets ? getObjId() : 0;
                bool isTracked = hasActiveTargets && cid != 0 && m_restorationTargetIds.count(cid) != 0;

                if (isTracked && checkDead()) {
                    m_restorationTargetIds.erase(cid);
                    isTracked = false;
                    m_pollDirty.store(true, memory_order_release);
                }

                if (!m_restorationCondLoaded) {
                    if (m_restorationTargetIds.empty() && m_restorationOverheadShown.empty()) {
                        m_hasRestorationWork.store(false, memory_order_release);
                    }
                }
                else if (const uintptr_t re = getRenderEntry(); re != 0) {
                    const bool shouldShow = m_showRestorationOverhead && isTracked &&
                        !isIgnoredConditionId(restorationConditionId) && !isIgnoredConditionName("Restoration");
                    const bool wasShown = m_restorationOverheadShown.count(re) != 0;

                    if (shouldShow || wasShown) {
                        setCustomConditionVisible(character, re, restorationConditionId, shouldShow);
                        if (shouldShow) {
                            m_restorationOverheadShown.insert(re);
                        }
                        else {
                            m_restorationOverheadShown.erase(re);
                            if (m_restorationTargetIds.empty() && m_restorationOverheadShown.empty()) {
                                m_hasRestorationWork.store(false, memory_order_release);
                            }
                        }
                    }
                }
            }
        }

        // 2. Music Buff overhead condition icon (ID 164).
        if (doMusic) {
            const bool hasActiveMusic = m_showMusicBuffOverhead && m_musicBuffCondLoaded && !m_musicOverheadTargetIds.empty();
            if (!hasActiveMusic && m_musicOverheadShown.empty()) {
                m_hasMusicOverheadWork.store(false, memory_order_release);
            }
            else {
                const uint64_t cid = hasActiveMusic ? getObjId() : 0;
                bool isTracked = hasActiveMusic && cid != 0 && m_musicOverheadTargetIds.count(cid) != 0;

                if (isTracked && checkDead()) {
                    m_musicOverheadTargetIds.erase(cid);
                    if (auto* mt = MusicBuffTracker::instance(); mt != nullptr) {
                        mt->markTargetDead(cid);
                    }
                    isTracked = false;
                    m_pollDirty.store(true, memory_order_release);
                }

                if (const uintptr_t re = getRenderEntry(); re != 0) {
                    const bool shouldShow = m_showMusicBuffOverhead && m_musicBuffCondLoaded && isTracked &&
                        !isIgnoredConditionId(musicBuffConditionId) && !isIgnoredConditionName("Music Buff");
                    const bool wasShown = m_musicOverheadShown.count(re) != 0;

                    if (shouldShow || wasShown) {
                        setCustomConditionVisible(character, re, musicBuffConditionId, shouldShow);
                        if (shouldShow) {
                            m_musicOverheadShown.insert(re);
                        }
                        else {
                            m_musicOverheadShown.erase(re);
                            if (m_musicOverheadTargetIds.empty() && m_musicOverheadShown.empty()) {
                                m_hasMusicOverheadWork.store(false, memory_order_release);
                            }
                        }
                    }
                }
            }
        }
    }

    void BuffIndicators::releaseTextures() {
        for (auto& [path, sheet] : m_sheets) {
            if (sheet.texture != nullptr) {
                sheet.texture->Release();
                sheet.texture = nullptr;
            }
        }

        m_sheets.clear();
        m_device = nullptr;
    }

    BuffIndicators::IconSheet* BuffIndicators::getIconSheet(const string& path) {
        if (path.empty() || g_kanan == nullptr || g_kanan->getD3D9Hook() == nullptr) {
            return nullptr;
        }

        auto device = g_kanan->getD3D9Hook()->getDevice();

        if (device == nullptr) {
            return nullptr;
        }

        if (device != m_device) {
            releaseTextures();
            m_device = device;
        }

        auto norm = normalizeGamePath(path);
        auto& sheet = m_sheets[norm];

        if (sheet.attempted) {
            return sheet.texture != nullptr ? &sheet : nullptr;
        }

        sheet.attempted = true;

        auto wpath = utf8ToWide(norm);
        const uint8_t* raw = nullptr;
        uint32_t rawSize = 0;

        if (!readGameFileRaw(wpath.c_str(), raw, rawSize)) {
            return nullptr;
        }

        DecodedDdsInfo info{};
        sheet.texture = createTextureFromDds(device, raw, rawSize, info);
        sheet.width = info.width;
        sheet.height = info.height;
        sheet.contentMinX = info.minX;
        sheet.contentMinY = info.minY;
        sheet.contentMaxX = info.maxX;
        sheet.contentMaxY = info.maxY;
        sheet.hasContentBounds = info.hasBounds;
        freeGameFileRaw(raw);

        return sheet.texture != nullptr ? &sheet : nullptr;
    }

    void BuffIndicators::resetCharacterState() {
        m_conditionTimers.clear();
        m_skillTimers.clear();
        m_potionToxic = {};
        m_pendingFoodUse = {};
        m_activeFood = {};
        m_restorationBuffs.clear();
        {
            scoped_lock<mutex> _{ m_restorationOverheadMutex };
            m_restorationTargetIds.clear();
            m_restorationOverheadShown.clear();
            m_hasRestorationWork.store(false, memory_order_release);
            m_musicOverheadTargetIds.clear();
            m_musicOverheadShown.clear();
            m_hasMusicOverheadWork.store(false, memory_order_release);
        }
        pruneStaleCustomConditions();
        m_pendingPotionBuff = {};
        m_recentItemUse = {};
        m_statHistory.clear();
        m_lastStatSample = {};
        m_transformStats = {};
        m_berserkCondStats = {};
        m_weaknessCondStats = {};
        m_entries.clear();
        m_isFirstPoll = true;
    }

    void BuffIndicators::updatePotionToxicity(void* character, bool isCond2On, Clock::time_point now,
        bool isFirstPoll, bool inEnterGrace, bool& outPersistedDirty)
    {
        // 1. Restore this character's persisted toxicity state once on login / character switch.
        if (!m_potionToxic.restoredFromDisk && m_characterId != 0) {
            m_potionToxic.restoredFromDisk = true;
            if (auto it = m_persistedToxic.find(m_characterId); it != m_persistedToxic.end()) {
                const auto& pt = it->second;
                if (pt.toxic > 0.01f) {
                    m_potionToxic.toxic = pt.toxic;
                    m_potionToxic.hasTrackedToxic = true;
                    m_potionToxic.isEstimated = pt.isEstimated;
                    m_potionToxic.sawFastRecovery = pt.sawFastRecovery;
                    const float clampedNext = clamp(pt.secToNextTick, 1.0f, 60.0f);
                    m_potionToxic.hasDecayAnchor = true;
                    m_potionToxic.lastDecayTick = now - chrono::duration_cast<Clock::duration>(
                        chrono::duration<float>(60.0f - clampedNext));

                    if (pt.lastDrinkEpochSec > 0) {
                        int64_t ago = nowEpochSec() - pt.lastDrinkEpochSec;
                        if (ago >= 0 && ago < 200) {
                            m_potionToxic.hasLastDrink = true;
                            m_potionToxic.lastDrink = now - chrono::seconds(ago);
                        }
                    }
                }
            }
        }

        // 2. Always read live toxic* stat penalties: Standard.dll!GetToxicPenalty starts applying
        //    stat debuffs as soon as Toxic > 500, whereas GameSystemD.dll only sets CC 2 at Toxic >= 800.
        float pens[5]{};
        bool gotStats = readToxicPenaltiesSafe(character, pens);
        float curStr = 0.0f, curInt = 0.0f, curDex = 0.0f, curWill = 0.0f, curLuck = 0.0f, maxPen = 0.0f;
        if (gotStats) {
            curStr  = pens[0] < 0.0f ? -pens[0] : 0.0f;
            curInt  = pens[1] < 0.0f ? -pens[1] : 0.0f;
            curDex  = pens[2] < 0.0f ? -pens[2] : 0.0f;
            curWill = pens[3] < 0.0f ? -pens[3] : 0.0f;
            curLuck = pens[4] < 0.0f ? -pens[4] : 0.0f;
            maxPen  = max({ curStr, curInt, curDex, curWill, curLuck });
        }

        const bool hasStatPenalties = gotStats && (maxPen > 0.05f);
        const bool isEffectiveActive = isCond2On || hasStatPenalties;

        // 3. Simulate the server's 1-minute online-only Toxic decay (-60/min), even below Toxic 500.
        if (m_potionToxic.toxic > 0.01f) {
            if (!m_potionToxic.hasDecayAnchor) {
                m_potionToxic.hasDecayAnchor = true;
                m_potionToxic.lastDecayTick = now;
            }

            while (chrono::duration<float>(now - m_potionToxic.lastDecayTick).count() >= 60.0f) {
                m_potionToxic.toxic = max(0.0f, m_potionToxic.toxic - 60.0f);
                m_potionToxic.lastDecayTick += chrono::seconds(60);
                outPersistedDirty = true;

                if (m_potionToxic.toxic <= 0.01f) {
                    m_potionToxic.toxic = 0.0f;
                    if (!isEffectiveActive) {
                        m_potionToxic.hasTrackedToxic = false;
                        m_potionToxic.hasDecayAnchor = false;
                        if (m_characterId != 0) {
                            m_persistedToxic.erase(m_characterId);
                        }
                    }
                    break;
                }
            }

            if (outPersistedDirty && m_characterId != 0 && (m_potionToxic.toxic > 0.01f || isEffectiveActive)) {
                syncPersistedToxic(m_characterId, now);
            }
        }

        // 4. Handle inactive state (neither CC 2 nor any toxic* stat penalty is active).
        if (!isEffectiveActive) {
            if (m_potionToxic.active) {
                // Full cure if CC 2 cleared (server requires Toxic <= 0) OR a large stat penalty vanished
                // in one frame (hot spring 10s pulse). Mild natural recovery (prevMaxPen <= 2.5 -> 0 with
                // CC 2 never active) hides the icon while preserving remaining sub-500 Toxic decay.
                const bool fullCure = m_potionToxic.cond2Active || (m_potionToxic.prevMaxPen > 2.5f);

                m_potionToxic.active = false;
                m_potionToxic.cond2Active = false;
                m_potionToxic.startKnown = false;
                m_potionToxic.strPen = 0.0f;
                m_potionToxic.intPen = 0.0f;
                m_potionToxic.dexPen = 0.0f;
                m_potionToxic.willPen = 0.0f;
                m_potionToxic.luckPen = 0.0f;
                m_potionToxic.prevMaxPen = 0.0f;
                m_potionToxic.peakRemSec = 0.0f;

                if (fullCure) {
                    m_potionToxic.toxic = 0.0f;
                    m_potionToxic.hasTrackedToxic = false;
                    m_potionToxic.isEstimated = false;
                    m_potionToxic.hasDecayAnchor = false;
                    m_potionToxic.sawFastRecovery = false;
                    m_potionToxic.sawSlowRecovery = false;
                    m_potionToxic.hasTickTime = false;
                    if (m_characterId != 0 && m_persistedToxic.erase(m_characterId) > 0) {
                        outPersistedDirty = true;
                    }
                }
                else {
                    // Mild stat penalties finished recovering on a 1-minute tick: align tick phase and persist.
                    if (m_potionToxic.hasTrackedToxic && m_potionToxic.hasDecayAnchor &&
                        chrono::duration<float>(now - m_potionToxic.lastDecayTick).count() >= 30.0f)
                    {
                        m_potionToxic.toxic = max(0.0f, m_potionToxic.toxic - 60.0f);
                    }
                    m_potionToxic.lastDecayTick = now;
                    m_potionToxic.lastTick = now;
                    m_potionToxic.hasTickTime = true;
                    if (m_characterId != 0) {
                        syncPersistedToxic(m_characterId, now);
                        outPersistedDirty = true;
                    }
                }
            }
            else if (m_characterId != 0 && !inEnterGrace) {
                // If disk thought this character was poisoned/penalized but both CC 2 and toxic* stay clear
                // after enter-world grace (e.g. cured elsewhere), prune after 3 consecutive seconds OFF.
                auto it = m_persistedToxic.find(m_characterId);
                if (it != m_persistedToxic.end() && it->second.wasPoisoned) {
                    if (!it->second.missing) {
                        it->second.missing = true;
                        it->second.missingSince = now;
                    }
                    else if (chrono::duration<float>(now - it->second.missingSince).count() >= 3.0f) {
                        m_persistedToxic.erase(it);
                        m_potionToxic.toxic = 0.0f;
                        m_potionToxic.hasTrackedToxic = false;
                        m_potionToxic.hasDecayAnchor = false;
                        m_potionToxic.sawFastRecovery = false;
                        outPersistedDirty = true;
                    }
                }
            }
            return;
        }

        // 5. Potion Poisoning is active (either mild Toxic 500-799 stat debuffs OR official CC 2 at Toxic >= 800).
        if (m_characterId != 0) {
            if (auto it = m_persistedToxic.find(m_characterId); it != m_persistedToxic.end()) {
                it->second.missing = false;
            }
        }

        const bool wasCond2 = m_potionToxic.cond2Active;
        m_potionToxic.cond2Active = isCond2On;

        if (!m_potionToxic.active) {
            m_potionToxic.active = true;
            m_potionToxic.startKnown = !isFirstPoll;
            m_potionToxic.start = now;
            m_potionToxic.prevMaxPen = 0.0f;
            m_potionToxic.peakRemSec = 0.0f;
            m_potionToxic.estimatedTotalSec = 14 * 60;
            if (!m_potionToxic.hasDecayAnchor) {
                m_potionToxic.hasDecayAnchor = true;
                m_potionToxic.lastDecayTick = now;
            }
            if (m_characterId != 0) {
                syncPersistedToxic(m_characterId, now);
                outPersistedDirty = true;
            }
        }

        // Seed an initial estimate from server-synced toxic* penalties / CC 2 when logging into an
        // already-poisoned character that had no prior JSON state (or an invalid pre-fix low value).
        const bool staleLowRestore = m_potionToxic.hasTrackedToxic && !m_potionToxic.sawFastRecovery &&
            m_potionToxic.toxic < 100.0f && maxPen >= 3.0f && (isFirstPoll || inEnterGrace);
        if (!m_potionToxic.hasTrackedToxic || staleLowRestore) {
            m_potionToxic.toxic = estimateToxicFromServerState(isCond2On, maxPen);
            m_potionToxic.hasTrackedToxic = true;
            m_potionToxic.isEstimated = true;
            if (m_characterId != 0) {
                syncPersistedToxic(m_characterId, now);
                outPersistedDirty = true;
            }
        }

        // Exact server threshold calibration on live transitions (not on initial enter-world login,
        // where CC 2 may still be active while Toxic has already decayed below 800):
        // - CC 2 turns ON at Toxic >= 800 (GameSystemD.dll @ 0x67ffe3f1).
        // - toxic* stat penalties start/increase at Toxic > 500 (Standard.dll!GetToxicPenalty @ 0x1003098f).
        if (isCond2On && !wasCond2 && !isFirstPoll && !inEnterGrace && m_potionToxic.toxic < 800.0f) {
            m_potionToxic.toxic = 800.0f;
            m_potionToxic.hasTrackedToxic = true;
            m_potionToxic.sawFastRecovery = false;
            if (m_characterId != 0) {
                syncPersistedToxic(m_characterId, now);
                outPersistedDirty = true;
            }
        }

        if (gotStats) {
            m_potionToxic.strPen = curStr;
            m_potionToxic.intPen = curInt;
            m_potionToxic.dexPen = curDex;
            m_potionToxic.willPen = curWill;
            m_potionToxic.luckPen = curLuck;

            if (hasStatPenalties && maxPen > m_potionToxic.prevMaxPen + 0.05f &&
                !isFirstPoll && !inEnterGrace && m_potionToxic.toxic < 501.0f)
            {
                m_potionToxic.toxic = 501.0f;
                m_potionToxic.hasTrackedToxic = true;
                m_potionToxic.sawFastRecovery = false;
                if (m_characterId != 0) {
                    syncPersistedToxic(m_characterId, now);
                    outPersistedDirty = true;
                }
            }

            if (m_potionToxic.prevMaxPen > 0.0f && maxPen < m_potionToxic.prevMaxPen - 0.1f) {
                float drop = m_potionToxic.prevMaxPen - maxPen;

                // Server just ran its 1-minute tick: if our client timer hadn't subtracted 60 recently, do it now
                // and lock our 60s phase to the server's exact tick moment.
                if (m_potionToxic.hasTrackedToxic && m_potionToxic.hasDecayAnchor &&
                    chrono::duration<float>(now - m_potionToxic.lastDecayTick).count() >= 30.0f)
                {
                    m_potionToxic.toxic = max(0.0f, m_potionToxic.toxic - 60.0f);
                }

                m_potionToxic.hasTickTime = true;
                m_potionToxic.lastTick = now;
                m_potionToxic.hasDecayAnchor = true;
                m_potionToxic.lastDecayTick = now;

                // Self-calibrate against the exact server threshold (GameSystemD.dll: +2/min if Toxic < 500 else +1/min).
                if (drop >= 1.5f) {
                    m_potionToxic.sawFastRecovery = true;
                    if (m_potionToxic.sawSlowRecovery) {
                        // Exact +1/min -> +2/min crossing: Toxic is guaranteed in [440, 499] (within 1 tick of exact!).
                        m_potionToxic.toxic = 470.0f;
                        m_potionToxic.sawSlowRecovery = false;
                    }
                    else if (m_potionToxic.hasTrackedToxic && m_potionToxic.toxic >= 500.0f) {
                        m_potionToxic.toxic = 470.0f;
                    }
                }
                else {
                    m_potionToxic.sawSlowRecovery = true;
                    m_potionToxic.sawFastRecovery = false;
                    if (m_potionToxic.toxic < 500.0f) {
                        m_potionToxic.toxic = 500.0f;
                        m_potionToxic.hasTrackedToxic = true;
                    }
                }

                if (m_characterId != 0 && m_potionToxic.hasTrackedToxic) {
                    syncPersistedToxic(m_characterId, now);
                    outPersistedDirty = true;
                }
            }

            m_potionToxic.prevMaxPen = maxPen;
        }
    }

    void BuffIndicators::poll() {
        auto id = ground::localId();
        auto character = ground::localCharacter();

        if (id == 0 || character == nullptr) {
            if (m_characterId != 0) {
                snapshotOnlineTimers(m_characterId, Clock::now());
                savePersistedTimers();
                m_characterId = 0;
                resetCharacterState();
            }
            return;
        }

        if (id != m_characterId) {
            if (m_characterId != 0) {
                snapshotOnlineTimers(m_characterId, Clock::now());
                savePersistedTimers();
            }
            m_characterId = id;
            m_characterEnterAt = Clock::now();
            if (auto charIt = m_persistedCondTimers.find(id); charIt != m_persistedCondTimers.end()) {
                for (auto& [cid, pt] : charIt->second) {
                    pt.missing = false;
                }
            }
            if (auto toxIt = m_persistedToxic.find(id); toxIt != m_persistedToxic.end()) {
                toxIt->second.missing = false;
            }
            resetCharacterState();
        }

        if (m_characterId != 0 && m_characterNames.find(m_characterId) == m_characterNames.end()) {
            if (auto wname = readCharacterNameSafe(character); wname != nullptr && wname[0] != L'\0') {
                string cname = wideToUtf8(wname);
                if (!cname.empty()) {
                    m_characterNames[m_characterId] = move(cname);
                }
            }
        }

        auto condMgr = conditionMgrOf(character);
        auto skillMgr = skillMgrOf(character);
        auto race = raceOfSafe(character);
        auto now = Clock::now();

        uint64_t condWords[3]{};
        bool hasConds = readConditionFlagsSafe(condMgr, condWords);
        auto isCondOn = [&](uint32_t cid) -> bool {
            return hasConds && cid < conditionCount && ((condWords[cid / 64] >> (cid % 64)) & 1ull) != 0;
        };

        auto curPrimary = currentSkillSafe(skillMgr, 0);
        auto curAlt = currentSkillSafe(skillMgr, 1);

        // Track live stats before and during racial transformations (Paladin / Dark Knight / Falcon / Beast).
        uint16_t activeTransformId = 0;
        for (uint16_t tid : { (uint16_t)40001, (uint16_t)41001, (uint16_t)43001, (uint16_t)44001 }) {
            if (isSkillTurnedOnSafe(skillMgr, tid)) {
                activeTransformId = tid;
                break;
            }
        }

        RawLiveStats curStats{};
        bool gotLiveStats = readLiveStatsSafe(character, curStats);
        const bool cond7On = isCondOn(7);
        const bool cond17On = isCondOn(17);

        if (activeTransformId == 0) {
            m_transformStats = {};
            if (!cond7On && !cond17On && gotLiveStats && (m_statHistory.empty() ||
                chrono::duration<float>(now - m_lastStatSample).count() >= 0.25f))
            {
                m_lastStatSample = now;
                StatSnapshot snap{};
                snap.at = now;
                snap.lifeMax = curStats.lifeMax;
                snap.manaMax = curStats.manaMax;
                snap.staminaMax = curStats.staminaMax;
                snap.str = curStats.str;
                snap.intel = curStats.intel;
                snap.dex = curStats.dex;
                snap.will = curStats.will;
                snap.luck = curStats.luck;
                snap.def = curStats.def;
                snap.prot = curStats.prot;
                snap.minAtk = curStats.minAtk;
                snap.maxAtk = curStats.maxAtk;
                snap.crit = curStats.crit;
                snap.balance = curStats.balance;
                m_statHistory.push_back(snap);
                if (m_statHistory.size() > 8) {
                    m_statHistory.erase(m_statHistory.begin());
                }
            }
        }
        else {
            if (!m_transformStats.active || m_transformStats.skillId != activeTransformId) {
                m_transformStats = {};
                m_transformStats.active = true;
                m_transformStats.skillId = activeTransformId;
                m_transformStats.startedAt = now;
                if (!m_isFirstPoll && !m_statHistory.empty()) {
                    // Use the oldest snapshot (~1-2s before transform) so parameter packets arriving
                    // slightly before IsTurnedOn don't pollute the pre-transform baseline.
                    m_transformStats.hasBaseline = true;
                    m_transformStats.baseline = m_statHistory.front();
                }
            }

            if (m_transformStats.hasBaseline && !m_transformStats.settled && gotLiveStats) {
                StatSnapshot d{};
                d.lifeMax = curStats.lifeMax - m_transformStats.baseline.lifeMax;
                d.manaMax = curStats.manaMax - m_transformStats.baseline.manaMax;
                d.staminaMax = curStats.staminaMax - m_transformStats.baseline.staminaMax;
                d.str = curStats.str - m_transformStats.baseline.str;
                d.intel = curStats.intel - m_transformStats.baseline.intel;
                d.dex = curStats.dex - m_transformStats.baseline.dex;
                d.will = curStats.will - m_transformStats.baseline.will;
                d.luck = curStats.luck - m_transformStats.baseline.luck;
                d.def = curStats.def - m_transformStats.baseline.def;
                d.prot = curStats.prot - m_transformStats.baseline.prot;
                d.minAtk = curStats.minAtk - m_transformStats.baseline.minAtk;
                d.maxAtk = curStats.maxAtk - m_transformStats.baseline.maxAtk;
                d.crit = curStats.crit - m_transformStats.baseline.crit;
                d.balance = curStats.balance - m_transformStats.baseline.balance;

                bool anyChange =
                    fabsf(d.lifeMax) >= 0.5f || fabsf(d.manaMax) >= 0.5f || fabsf(d.staminaMax) >= 0.5f ||
                    fabsf(d.str) >= 0.5f || fabsf(d.intel) >= 0.5f || fabsf(d.dex) >= 0.5f ||
                    fabsf(d.will) >= 0.5f || fabsf(d.luck) >= 0.5f || d.def != 0 || fabsf(d.prot) >= 0.5f;

                if (anyChange) {
                    m_transformStats.delta = d;
                    m_transformStats.hasDelta = true;
                }

                if (chrono::duration<float>(now - m_transformStats.startedAt).count() >= 1.5f) {
                    m_transformStats.settled = true;
                }
            }
        }

        // Track live stat deltas for music-applied Berserk (CC 7) and Weakness (CC 17).
        auto updateCondStatDelta = [&](bool isActive, CondStatDeltaState& state) {
            if (!isActive) {
                state = {};
                return;
            }
            if (!state.active) {
                state = {};
                state.active = true;
                state.startedAt = now;
                if (!m_isFirstPoll && !m_statHistory.empty()) {
                    state.hasBaseline = true;
                    state.baseline = m_statHistory.front();
                }
            }
            if (state.hasBaseline && !state.settled && gotLiveStats) {
                StatSnapshot d{};
                d.lifeMax = curStats.lifeMax - state.baseline.lifeMax;
                d.manaMax = curStats.manaMax - state.baseline.manaMax;
                d.staminaMax = curStats.staminaMax - state.baseline.staminaMax;
                d.str = curStats.str - state.baseline.str;
                d.intel = curStats.intel - state.baseline.intel;
                d.dex = curStats.dex - state.baseline.dex;
                d.will = curStats.will - state.baseline.will;
                d.luck = curStats.luck - state.baseline.luck;
                d.def = curStats.def - state.baseline.def;
                d.prot = curStats.prot - state.baseline.prot;
                d.minAtk = curStats.minAtk - state.baseline.minAtk;
                d.maxAtk = curStats.maxAtk - state.baseline.maxAtk;
                d.crit = curStats.crit - state.baseline.crit;
                d.balance = curStats.balance - state.baseline.balance;

                bool anyChange =
                    d.minAtk != 0 || d.maxAtk != 0 || d.def != 0 || fabsf(d.prot) >= 0.5f ||
                    fabsf(d.crit) >= 0.5f || d.balance != 0 ||
                    fabsf(d.str) >= 0.5f || fabsf(d.intel) >= 0.5f || fabsf(d.dex) >= 0.5f ||
                    fabsf(d.will) >= 0.5f || fabsf(d.luck) >= 0.5f ||
                    fabsf(d.lifeMax) >= 0.5f || fabsf(d.manaMax) >= 0.5f || fabsf(d.staminaMax) >= 0.5f;

                if (anyChange) {
                    state.delta = d;
                    state.hasDelta = true;
                }
                if (chrono::duration<float>(now - state.startedAt).count() >= 1.2f) {
                    state.settled = true;
                }
            }
        };
        updateCondStatDelta(cond7On, m_berserkCondStats);
        updateCondStatDelta(cond17On, m_weaknessCondStats);

        bool suppressedCond[conditionCount]{};
        m_entries.clear();

        // 1. Tracked combat buffs and persistent toggles.
        for (const auto& spec : trackedSkills) {
            bool active = false;

            if (spec.isToggle && isSkillTurnedOnSafe(skillMgr, spec.skillId)) {
                active = true;
            }
            if (spec.isActiveSlot && (curPrimary == spec.skillId || curAlt == spec.skillId)) {
                if (spec.skillId == hailstormSkillId) {
                    // Hailstorm's rank duration only begins after OnLeavePreparing (Waiting=2 / Processing=3),
                    // not during the initial 6.5s Preparing (1) cast bar.
                    int prog = getSkillProgressSafe(skillMgr, hailstormSkillId);
                    if (prog == 2 || prog == 3) {
                        active = true;
                    }
                }
                else {
                    active = true;
                }
            }
            if (!active && spec.suppressesCond >= 0 && !suppressedCond[spec.suppressesCond] &&
                isCondOn((uint32_t)spec.suppressesCond))
            {
                if (spec.skillId == 20013 && isSkillTurnedOnSafe(skillMgr, 20014)) {
                    // Let 20014 (Hidden Berserk) claim CC 130 when it is the active toggle.
                }
                else if ((spec.skillId == 20013 || spec.skillId == 20014) && !hasSkillSafe(skillMgr, spec.skillId)) {
                    // Character does not own this Berserk variant; don't claim CC 130 for it.
                }
                else {
                    active = true;
                }
            }

            auto& tr = m_skillTimers[spec.skillId];

            if (!active) {
                tr.active = false;
                continue;
            }

            if (spec.suppressesCond >= 0 && spec.suppressesCond < (int)conditionCount) {
                suppressedCond[spec.suppressesCond] = true;
            }
            if (spec.skillId == 20013) {
                suppressedCond[7] = true;
            }

            if (!tr.active) {
                tr.active = true;
                tr.startKnown = !m_isFirstPoll;
                tr.start = now;
                auto durMs = querySkillDurationMsSafe(character, skillMgr, spec.skillId);
                tr.durationSec = durMs > 0 ? (float)durMs / 1000.0f : 0.0f;
            }

            Category cat = spec.isCombatBuff ? Category::CombatBuff : Category::Toggle;
            if ((cat == Category::CombatBuff && !m_showCombatBuffs) ||
                (cat == Category::Toggle && !m_showToggles))
            {
                continue;
            }

            DisplayEntry e{};
            e.key = "skill:" + to_string(spec.skillId);
            e.category = cat;

            RawSkillInfo sinfo{};
            if (readSkillDescSafe(spec.skillId, race, sinfo)) {
                if (sinfo.localName != nullptr && sinfo.localName[0] != L'\0') {
                    e.name = wideToUtf8(sinfo.localName);
                }
                if (sinfo.imageFile != nullptr && sinfo.imageFile[0] != L'\0') {
                    e.icon.sheetPath = wideToUtf8(sinfo.imageFile);
                    e.icon.cellX = sinfo.xOffset;
                    e.icon.cellY = sinfo.yOffset;
                    e.icon.cellSize = 32;
                }
            }

            if (e.name.empty()) {
                e.name = spec.fallbackName;
            }

            e.fallbackTag = makeFallbackTag(e.name);
            e.isStartKnown = tr.startKnown;
            e.elapsedSec = chrono::duration<float>(now - tr.start).count();

            if (tr.durationSec > 0.0f) {
                // Hailstorm's exact expiry is tracked natively by ISkillMgr::GetStackLimitTime().
                if (spec.skillId == hailstormSkillId) {
                    int alt = (curAlt == hailstormSkillId && curPrimary != hailstormSkillId) ? 1 : 0;
                    float nativeRem = queryHailstormRemainingSecSafe(skillMgr, alt, tr.durationSec);
                    if (nativeRem >= 0.0f) {
                        e.hasTimer = true;
                        e.isStartKnown = true;
                        e.durationSec = tr.durationSec;
                        e.remainingSec = nativeRem;
                        e.elapsedSec = max(0.0f, tr.durationSec - nativeRem);
                    }
                    else {
                        e.hasTimer = true;
                        e.durationSec = tr.durationSec;
                        e.remainingSec = max(0.0f, tr.durationSec - e.elapsedSec);
                    }
                }
                // Dark Knight stays transformed past its safe duration (enters HP drain phase).
                else if (spec.skillId == 41001 && tr.startKnown && e.elapsedSec >= tr.durationSec) {
                    e.hasTimer = false;
                }
                else {
                    e.hasTimer = true;
                    e.durationSec = tr.durationSec;
                    e.remainingSec = max(0.0f, tr.durationSec - e.elapsedSec);
                }
            }

            // Enrich transformation tooltip with live stats gained (one stat per line, blue buffs / red debuffs).
            if (isRacialTransformSkill(spec.skillId)) {
                if (spec.skillId == 41001 && tr.startKnown && tr.durationSec > 0.0f) {
                    if (e.elapsedSec >= tr.durationSec) {
                        addLine(e.detailLines, "HP drain active", LineTone::Debuff);
                    }
                    else {
                        addLine(e.detailLines, "Safe time before HP drain", LineTone::Neutral);
                    }
                }

                if (m_transformStats.active && m_transformStats.skillId == spec.skillId && m_transformStats.hasDelta) {
                    const auto& d = m_transformStats.delta;
                    addSignedStatLine(e.detailLines, "Max HP", (int)roundf(d.lifeMax));
                    addSignedStatLine(e.detailLines, "Max MP", (int)roundf(d.manaMax));
                    addSignedStatLine(e.detailLines, "Max Stamina", (int)roundf(d.staminaMax));
                    addSignedStatLine(e.detailLines, "Str", (int)roundf(d.str));
                    addSignedStatLine(e.detailLines, "Int", (int)roundf(d.intel));
                    addSignedStatLine(e.detailLines, "Dex", (int)roundf(d.dex));
                    addSignedStatLine(e.detailLines, "Will", (int)roundf(d.will));
                    addSignedStatLine(e.detailLines, "Luck", (int)roundf(d.luck));
                    addSignedStatLine(e.detailLines, "Defense", d.def);
                    addSignedStatLine(e.detailLines, "Protection", (int)roundf(d.prot));
                }
            }
            else {
                appendSkillEffectLines(e.detailLines, spec.skillId, character, skillMgr, condMgr,
                    hasConds, isCondOn(130), isCondOn(7));
            }

            bool ignoredEntry = isIgnoredConditionName(e.name) || isIgnoredConditionName(spec.fallbackName) ||
                (spec.suppressesCond >= 0 && isIgnoredConditionId((uint32_t)spec.suppressesCond)) ||
                (spec.skillId == 20013 && isIgnoredConditionId(7));
            if (!ignoredEntry) {
                m_entries.push_back(move(e));
            }
        }

        // 2. Magic shields (conditions 46..49 -> skill icons + rank duration from Skill.dll).
        for (const auto& ms : magicShields) {
            bool active = isCondOn(ms.condId);
            auto& tr = m_skillTimers[ms.skillId];

            if (!active) {
                tr.active = false;
                continue;
            }

            suppressedCond[ms.condId] = true;

            if (!tr.active) {
                tr.active = true;
                tr.startKnown = !m_isFirstPoll;
                tr.start = now;
                auto durMs = querySkillDurationMsSafe(character, skillMgr, ms.skillId);
                tr.durationSec = durMs > 0 ? (float)durMs / 1000.0f : 0.0f;
            }

            if (!m_showCombatBuffs) {
                continue;
            }

            DisplayEntry e{};
            e.key = "skill:" + to_string(ms.skillId);
            e.category = Category::CombatBuff;

            RawSkillInfo sinfo{};
            if (readSkillDescSafe(ms.skillId, race, sinfo)) {
                if (sinfo.localName != nullptr && sinfo.localName[0] != L'\0') {
                    e.name = wideToUtf8(sinfo.localName);
                }
                if (sinfo.imageFile != nullptr && sinfo.imageFile[0] != L'\0') {
                    e.icon.sheetPath = wideToUtf8(sinfo.imageFile);
                    e.icon.cellX = sinfo.xOffset;
                    e.icon.cellY = sinfo.yOffset;
                    e.icon.cellSize = 32;
                }
            }

            if (e.name.empty()) {
                e.name = ms.name;
            }

            const bool ignoredEntry = isIgnoredConditionId(ms.condId) ||
                isIgnoredConditionName(e.name) || isIgnoredConditionName(ms.name);

            e.fallbackTag = makeFallbackTag(e.name);
            e.isStartKnown = tr.startKnown;
            e.elapsedSec = chrono::duration<float>(now - tr.start).count();

            if (tr.durationSec > 0.0f) {
                e.hasTimer = true;
                e.durationSec = tr.durationSec;
                e.remainingSec = max(0.0f, tr.durationSec - e.elapsedSec);
            }

            appendSkillEffectLines(e.detailLines, ms.skillId, character, skillMgr, condMgr, false, false, false);

            if (!ignoredEntry) {
                m_entries.push_back(move(e));
            }
        }

        // 2b. Restoration (30001) HoT indicators for buffs cast by the local player (on self or allies).
        if (!m_restorationBuffs.empty()) {
            RawSkillInfo restInfo{};
            bool hasRestInfo = readSkillDescSafe(restorationSkillId, race, restInfo);
            string baseRestName = (hasRestInfo && restInfo.localName != nullptr && restInfo.localName[0] != L'\0')
                ? wideToUtf8(restInfo.localName)
                : string("Restoration");
            const bool ignoredRestoration = isIgnoredConditionId(restorationConditionId) ||
                isIgnoredConditionName(baseRestName) || isIgnoredConditionName("Restoration");

            for (auto it = m_restorationBuffs.begin(); it != m_restorationBuffs.end(); ) {
                float elapsed = chrono::duration<float>(now - it->start).count();
                void* targetChar = it->isSelf ? character : ground::findCharacter(it->targetId);

                bool stillTracked = true;
                {
                    scoped_lock<mutex> _{ m_restorationOverheadMutex };
                    stillTracked = m_restorationTargetIds.count(it->targetId) != 0;
                }

                bool targetDead = targetChar != nullptr && isCharacterDeadSafe(targetChar);
                if (elapsed >= it->durationSec || !stillTracked || targetDead) {
                    {
                        scoped_lock<mutex> _{ m_restorationOverheadMutex };
                        m_restorationTargetIds.erase(it->targetId);
                    }
                    it = m_restorationBuffs.erase(it);
                    continue;
                }

                if (!it->isSelf && it->targetName.empty() && targetChar != nullptr) {
                    it->targetName = wideToUtf8(readCharacterNameSafe(targetChar));
                }

                if (m_showCombatBuffs && !ignoredRestoration) {
                    DisplayEntry e{};
                    e.key = "restoration:" + to_string(it->targetId);
                    e.category = Category::CombatBuff;

                    if (it->isSelf) {
                        e.name = baseRestName;
                    }
                    else {
                        string label = !it->targetName.empty() ? it->targetName : string("Ally");
                        e.name = baseRestName + " (" + label + ")";
                        e.badgeText = makeTargetBadge(it->targetName);
                    }

                    if (hasRestInfo && restInfo.imageFile != nullptr && restInfo.imageFile[0] != L'\0') {
                        e.icon.sheetPath = wideToUtf8(restInfo.imageFile);
                        e.icon.cellX = restInfo.xOffset;
                        e.icon.cellY = restInfo.yOffset;
                        e.icon.cellSize = 32;
                    }

                    e.fallbackTag = makeFallbackTag(baseRestName);
                    e.hasTimer = true;
                    e.isStartKnown = true;
                    e.durationSec = it->durationSec;
                    e.elapsedSec = elapsed;
                    e.remainingSec = max(0.0f, it->durationSec - elapsed);

                    char buf[128]{};
                    if (it->isSelf) {
                        addLine(e.detailLines, "Target: Self", LineTone::Neutral);
                    }
                    else {
                        snprintf(buf, sizeof(buf), "Target: %s",
                            !it->targetName.empty() ? it->targetName.c_str() : "Other Player");
                        addLine(e.detailLines, buf, LineTone::Neutral);
                    }
                    if (it->healPerTick > 0.0f) {
                        if (fabsf(it->tickIntervalSec - 1.0f) < 0.05f) {
                            snprintf(buf, sizeof(buf), "Heal over Time: +%.0f HP/sec", it->healPerTick);
                        }
                        else {
                            snprintf(buf, sizeof(buf), "Heal over Time: +%.0f HP / %.1fs", it->healPerTick, it->tickIntervalSec);
                        }
                        addLine(e.detailLines, buf, LineTone::Buff);
                    }
                    if (it->instantHeal > 0.0f) {
                        snprintf(buf, sizeof(buf), "Initial Heal: +%.0f HP", it->instantHeal);
                        addLine(e.detailLines, buf, LineTone::Neutral);
                    }

                    m_entries.push_back(move(e));
                }

                ++it;
            }
        }

        // 3. Active Food Buff (from eating foods with <food_effect><buffer>).
        if (m_activeFood.active) {
            float elapsed = chrono::duration<float>(now - m_activeFood.start).count();
            if (elapsed >= m_activeFood.durationSec) {
                m_activeFood = {};
            }
            else if (m_showFoodBuffs && !isIgnoredConditionName(m_activeFood.name)) {
                DisplayEntry e{};
                e.key = "food:" + to_string(m_activeFood.itemClassId);
                e.name = m_activeFood.name;
                e.detailLines = m_activeFood.detailLines;
                e.category = Category::Food;
                e.fallbackTag = makeFallbackTag(e.name);
                e.hasTimer = true;
                e.isStartKnown = true;
                e.durationSec = m_activeFood.durationSec;
                e.elapsedSec = elapsed;
                e.remainingSec = max(0.0f, m_activeFood.durationSec - elapsed);

                if (!m_activeFood.invImage.empty()) {
                    e.icon.sheetPath = "data/gfx/image/" + m_activeFood.invImage + ".dds";
                    e.icon.isFullImage = true;
                }

                // Fallback to Cooking skill icon if the food's own DDS isn't available.
                RawSkillInfo cookInfo{};
                if (readSkillDescSafe(cookingSkillId, race, cookInfo) &&
                    cookInfo.imageFile != nullptr && cookInfo.imageFile[0] != L'\0')
                {
                    e.fallbackIcon.sheetPath = wideToUtf8(cookInfo.imageFile);
                    e.fallbackIcon.cellX = cookInfo.xOffset;
                    e.fallbackIcon.cellY = cookInfo.yOffset;
                    e.fallbackIcon.cellSize = 32;
                }

                m_entries.push_back(move(e));
            }
        }

        bool persistedDirty = false;
        bool hasActiveOnlinePersisted = false;

        // Grace period after entering the world / changing channels so initial empty condition
        // flags (before the server's enter-world packet arrives) never wipe persisted timers.
        const bool inEnterGrace = chrono::duration<float>(now - m_characterEnterAt).count() < 5.0f;

        // 4. Update Potion Poisoning (mild stat debuffs at Toxic > 500 AND official CC 2 at Toxic >= 800).
        updatePotionToxicity(character, isCondOn(2), now, m_isFirstPoll, inEnterGrace, persistedDirty);
        suppressedCond[2] = true;

        if (m_potionToxic.active && m_showDebuffs) {
            DisplayEntry e{};
            e.key = "cond:2";
            e.category = Category::Debuff;

            bool ignoredCond = isIgnoredConditionId(2);
            RawConditionInfo cinfo{};
            if (readConditionDescSafe(2, cinfo)) {
                if (cinfo.localName != nullptr && cinfo.localName[0] != L'\0') {
                    e.name = wideToUtf8(cinfo.localName);
                    ignoredCond = ignoredCond || isIgnoredConditionName(e.name);
                }
                else if (cinfo.engName != nullptr && cinfo.engName[0] != L'\0') {
                    e.name = wideToUtf8(cinfo.engName);
                    ignoredCond = ignoredCond || isIgnoredConditionName(e.name);
                }
                if (!ignoredCond && cinfo.localName != nullptr && cinfo.localName[0] != L'\0') {
                    ignoredCond = isIgnoredConditionName(wideToUtf8(cinfo.localName));
                }
                if (!ignoredCond && cinfo.engName != nullptr && cinfo.engName[0] != L'\0') {
                    ignoredCond = isIgnoredConditionName(wideToUtf8(cinfo.engName));
                }

                if (cinfo.imageFile != nullptr && cinfo.imageFile[0] != L'\0' &&
                    (cinfo.posX != 0 || cinfo.posY != 0))
                {
                    e.icon.sheetPath = wideToUtf8(cinfo.imageFile);
                    e.icon.cellX = (uint32_t)cinfo.posX;
                    e.icon.cellY = (uint32_t)cinfo.posY;
                    e.icon.cellSize = 16;
                }
            }

            if (e.name.empty()) {
                e.name = "Potion Poisoning";
            }
            ignoredCond = ignoredCond || isIgnoredConditionName(e.name);
            if (!m_potionToxic.cond2Active) {
                e.name += " (Mild)";
            }
            ignoredCond = ignoredCond || isIgnoredConditionName(e.name);

            e.fallbackTag = makeFallbackTag(e.name);
            e.isStartKnown = true;
            e.elapsedSec = chrono::duration<float>(now - m_potionToxic.start).count();

            float maxPen = max({ m_potionToxic.strPen, m_potionToxic.intPen, m_potionToxic.dexPen,
                m_potionToxic.willPen, m_potionToxic.luckPen });
            float secToNext = m_potionToxic.hasDecayAnchor
                ? clamp(60.0f - chrono::duration<float>(now - m_potionToxic.lastDecayTick).count(), 0.0f, 60.0f)
                : 60.0f;

            const bool waitForZeroToxic = m_potionToxic.cond2Active;
            e.hasTimer = true;

            if (m_potionToxic.hasTrackedToxic) {
                float remSec = computeToxicRemainingSec(m_potionToxic.toxic, maxPen, secToNext, waitForZeroToxic);
                m_potionToxic.peakRemSec = max(m_potionToxic.peakRemSec, remSec);
                e.durationSec = max(m_potionToxic.peakRemSec, max(remSec, 60.0f));
                e.remainingSec = remSec;
                // Exact once tick-synced AND either tracked from clean 0 or in mild +2/min recovery.
                const bool exactMild = !m_potionToxic.cond2Active && m_potionToxic.sawFastRecovery && m_potionToxic.hasTickTime;
                const bool exactFull = !m_potionToxic.isEstimated && m_potionToxic.hasTickTime;
                e.isEstimate = !(exactMild || exactFull);
            }
            else if (m_potionToxic.sawFastRecovery && maxPen > 0.0f) {
                float remSec = computeToxicRemainingSec(0.0f, maxPen, secToNext, false);
                m_potionToxic.peakRemSec = max(m_potionToxic.peakRemSec, remSec);
                e.durationSec = max(m_potionToxic.peakRemSec, max(remSec, 8.0f * 60.0f));
                e.remainingSec = remSec;
                e.isEstimate = true;
            }
            else if (maxPen > 0.0f) {
                float minRem = computeToxicRemainingSec(0.0f, maxPen, secToNext, false);
                m_potionToxic.peakRemSec = max(m_potionToxic.peakRemSec, minRem);
                e.durationSec = max(m_potionToxic.peakRemSec, max(minRem, 14.0f * 60.0f));
                e.remainingSec = minRem;
                e.isEstimate = true;
            }
            else {
                e.hasTimer = false;
            }

            if (maxPen > 0.0f) {
                addSignedStatLine(e.detailLines, "Str", -(int)roundf(m_potionToxic.strPen));
                addSignedStatLine(e.detailLines, "Int", -(int)roundf(m_potionToxic.intPen));
                addSignedStatLine(e.detailLines, "Dex", -(int)roundf(m_potionToxic.dexPen));
                addSignedStatLine(e.detailLines, "Will", -(int)roundf(m_potionToxic.willPen));
                addSignedStatLine(e.detailLines, "Luck", -(int)roundf(m_potionToxic.luckPen));
            }

            if (!m_potionToxic.cond2Active) {
                addLine(e.detailLines, "Early stat debuff stage (full status at 800)", LineTone::Debuff);
            }

            if (m_potionToxic.hasTrackedToxic) {
                const bool fastNext = (max(0.0f, m_potionToxic.toxic - 60.0f) < 500.0f) || m_potionToxic.sawFastRecovery;
                if (fastNext) {
                    addLine(e.detailLines, "Recovering +2/min (Toxic < 500)", LineTone::Buff);
                }
                else {
                    addLine(e.detailLines, "Recovering +1/min (Toxic >= 500)", LineTone::Debuff);
                }
                char tbuf[80]{};
                if (m_potionToxic.isEstimated) {
                    snprintf(tbuf, sizeof(tbuf), "Est. Toxicity: ~%d (-60/min online)", (int)roundf(m_potionToxic.toxic));
                }
                else {
                    snprintf(tbuf, sizeof(tbuf), "Tracked Toxicity: %d (-60/min online)", (int)roundf(m_potionToxic.toxic));
                }
                addLine(e.detailLines, tbuf, LineTone::Neutral);
            }
            else if (m_potionToxic.sawFastRecovery) {
                addLine(e.detailLines, "Recovering +2/min (Toxic < 500)", LineTone::Buff);
            }

            addLine(e.detailLines, "Pauses while offline; sit in a hot spring 10s to cure", LineTone::Neutral);
            if (!ignoredCond) {
                m_entries.push_back(move(e));
            }
        }

        // 4b. Rain Casting in-range buff (Condition 74 / SkillCloudy) and separate caster cloud timer.
        {
            const bool cond74On = isCondOn(RainCloudTracker::rainCloudConditionId);
            suppressedCond[RainCloudTracker::rainCloudConditionId] = true;

            string cond74Meta;
            if (cond74On) {
                wchar_t metaBuf[256]{};
                if (readConditionMetaSafe(condMgr, RainCloudTracker::rainCloudConditionId, metaBuf, 256)) {
                    cond74Meta = wideToUtf8(metaBuf);
                }
            }

            float myX = 0.0f;
            float myY = 0.0f;
            float myZ = 0.0f;
            const bool hasMyPos = ground::feetPosition(character, myX, myY, myZ);
            const int localRainLevel = readSkillLevelSafe(skillMgr, RainCloudTracker::rainCastingSkillId);

            auto* tracker = RainCloudTracker::instance();
            if (tracker != nullptr && hasMyPos) {
                tracker->syncWithWorld(character, id, 0, myX, myY, myZ, localRainLevel, cond74On, cond74Meta);
            }

            auto fillRainSkillIcon = [&](IconRef& iconRef) {
                RawSkillInfo sinfo{};
                if (readSkillDescSafe(RainCloudTracker::rainCastingSkillId, race, sinfo) &&
                    sinfo.imageFile != nullptr && sinfo.imageFile[0] != L'\0')
                {
                    iconRef.sheetPath = wideToUtf8(sinfo.imageFile);
                    iconRef.cellX = sinfo.xOffset;
                    iconRef.cellY = sinfo.yOffset;
                    iconRef.cellSize = 32;
                }
            };

            auto checkCond74Ignored = [&]() -> bool {
                if (isIgnoredConditionId(RainCloudTracker::rainCloudConditionId)) {
                    return true;
                }
                if (isIgnoredConditionName("Rain Casting") ||
                    isIgnoredConditionName("SkillCloudy") ||
                    isIgnoredConditionName("Cloud - Alchemy"))
                {
                    return true;
                }
                RawConditionInfo cinfo{};
                if (readConditionDescSafe(RainCloudTracker::rainCloudConditionId, cinfo)) {
                    if (cinfo.engName != nullptr && isIgnoredConditionName(wideToUtf8(cinfo.engName))) {
                        return true;
                    }
                    if (cinfo.localName != nullptr && isIgnoredConditionName(wideToUtf8(cinfo.localName))) {
                        return true;
                    }
                }
                return false;
            };

            bool insideOwnCloud = false;
            const bool rainIgnored = checkCond74Ignored();

            if (cond74On) {
                RainCloudTracker::ActiveCloud covering{};
                bool foundCloud = (tracker != nullptr && hasMyPos) &&
                    tracker->findCoveringCloud(myX, myZ, id, cond74Meta, covering);

                bool isOwnCloud = foundCloud && (covering.isLocalCaster || (id != 0 && covering.casterId == id));
                if (!isOwnCloud && id != 0 && !cond74Meta.empty()) {
                    char* endPtr = nullptr;
                    long long parsed = _strtoi64(cond74Meta.c_str(), &endPtr, 10);
                    if (endPtr != cond74Meta.c_str() &&
                        (static_cast<uint64_t>(parsed) == id ||
                         static_cast<int32_t>(parsed) == static_cast<int32_t>(id & 0xFFFFFFFFull)))
                    {
                        isOwnCloud = true;
                    }
                }
                insideOwnCloud = isOwnCloud;

                if (m_showBoosts && !rainIgnored) {
                    DisplayEntry e{};
                    e.key = "cond:74";
                    e.name = "Rain Casting";
                    e.category = Category::Boost;
                    e.fallbackTag = "RC";
                    fillRainSkillIcon(e.icon);

                    if (foundCloud) {
                        e.hasTimer = true;
                        e.isStartKnown = true;
                        e.durationSec = static_cast<float>(covering.durationMs) / 1000.0f;
                        e.remainingSec = max(0.0f, chrono::duration<float>(covering.expiresAt - now).count());
                        e.elapsedSec = max(0.0f, chrono::duration<float>(now - covering.createdAt).count());
                    }

                    auto benefits = RainCloudTracker::computeBenefits(
                        foundCloud ? covering.effect : "",
                        foundCloud ? covering.radius : 0.0f,
                        isOwnCloud ? localRainLevel : -1);

                    appendRainCloudTooltipLines(e.detailLines, benefits, isOwnCloud, true,
                        foundCloud ? covering.radius : 0.0f, -1.0f, foundCloud || isOwnCloud);

                    m_entries.push_back(move(e));
                }
            }

            // Separate caster cloud timer: shown whenever your own Rain Casting cloud is still active
            // and you aren't currently inside your own cloud (when inside, the buff tile above already
            // displays your cloud's exact remaining timer and benefits).
            if (tracker != nullptr && m_showRainCasterTimer && m_showBoosts && !rainIgnored && !insideOwnCloud) {
                RainCloudTracker::LocalCasterCloud myCloud{};
                if (tracker->getLocalCasterCloud(myCloud)) {
                    DisplayEntry ce{};
                    ce.key = "raincloud:caster";
                    ce.name = "Rain Casting (Your Cloud)";
                    ce.badgeText = "Cloud";
                    ce.category = Category::Boost;
                    ce.fallbackTag = "RC";
                    fillRainSkillIcon(ce.icon);

                    ce.hasTimer = true;
                    ce.isStartKnown = true;
                    ce.durationSec = static_cast<float>(myCloud.durationMs) / 1000.0f;
                    ce.remainingSec = max(0.0f, chrono::duration<float>(myCloud.expiresAt - now).count());
                    ce.elapsedSec = max(0.0f, chrono::duration<float>(now - myCloud.createdAt).count());

                    float dist = -1.0f;
                    if (hasMyPos && myCloud.hasPos) {
                        float dx = myX - myCloud.x;
                        float dz = myZ - myCloud.z;
                        dist = sqrtf(dx * dx + dz * dz);
                    }

                    int rankForBenefits = myCloud.knownSkillLevel >= 0 ? myCloud.knownSkillLevel : localRainLevel;
                    auto benefits = RainCloudTracker::computeBenefits(myCloud.effect, myCloud.radius, rankForBenefits);
                    appendRainCloudTooltipLines(ce.detailLines, benefits, true, false, myCloud.radius, dist, true);

                    m_entries.push_back(move(ce));
                }
            }
        }

        // 4c. Music buffs received from Playing Instrument (Bard's Songs V1 & V2).
        auto* musicTracker = MusicBuffTracker::instance();
        if (musicTracker != nullptr) {
            musicTracker->syncWithLocal(id, isCharacterDeadSafe(character), hasConds ? condWords[0] : 0ull, hasConds);
            syncMusicOverheadTargets();

            MusicBuffTracker::ActiveMusicStatBuff mb{};
            if (m_showMusicBuffs && musicTracker->getActiveStatBuff(mb)) {
                const Category mbCat = mb.isDebuffOnly ? Category::Debuff : Category::CombatBuff;
                const bool catVisible = (mbCat == Category::Debuff) ? m_showDebuffs : m_showCombatBuffs;
                const bool ignoredMusic = isIgnoredConditionName("Music Buff") ||
                    isIgnoredConditionName("Playing Instrument") ||
                    isIgnoredConditionName(mb.songName);

                if (catVisible && !ignoredMusic) {
                    DisplayEntry e{};
                    e.key = "music:" + to_string(mb.songId) + ":" + mb.songName;
                    e.name = mb.songName;
                    e.badgeText = mb.badgeText;
                    e.category = mbCat;
                    e.fallbackTag = !mb.badgeText.empty() ? mb.badgeText : makeFallbackTag(mb.songName);

                    RawSkillInfo playInfo{};
                    if (readSkillDescSafe(MusicBuffTracker::playingInstrumentSkillId, race, playInfo) &&
                        playInfo.imageFile != nullptr && playInfo.imageFile[0] != L'\0')
                    {
                        e.icon.sheetPath = wideToUtf8(playInfo.imageFile);
                        e.icon.cellX = playInfo.xOffset;
                        e.icon.cellY = playInfo.yOffset;
                        e.icon.cellSize = 32;
                    }

                    if (!mb.bardName.empty()) {
                        addLine(e.detailLines, "Played by " + mb.bardName, LineTone::Neutral);
                    }
                    else {
                        addLine(e.detailLines, "Music Buff (Playing Instrument)", LineTone::Neutral);
                    }

                    for (const auto& ef : mb.effects) {
                        LineTone tone = (ef.tone == MusicBuffTracker::EffectTone::Debuff)
                            ? LineTone::Debuff
                            : (ef.tone == MusicBuffTracker::EffectTone::Buff ? LineTone::Buff : LineTone::Neutral);
                        addLine(e.detailLines, ef.text, tone);
                    }

                    if (mb.bardStillPlaying) {
                        addLine(e.detailLines, "Refreshing every 10s while bard plays", LineTone::Neutral);
                    }

                    if (mb.durationSec > 0.0f) {
                        e.hasTimer = true;
                        e.isStartKnown = true;
                        e.isEstimate = mb.isEstimate;
                        e.durationSec = mb.durationSec;
                        e.remainingSec = max(0.0f, chrono::duration<float>(mb.expiresAt - now).count());
                        e.elapsedSec = max(0.0f, chrono::duration<float>(now - mb.startedAt).count());
                    }

                    m_entries.push_back(move(e));
                }
            }
        }

        // Expire stale pending potion / recent item windows (4 seconds).
        if (m_pendingPotionBuff.valid &&
            chrono::duration<float>(now - m_pendingPotionBuff.consumedAt).count() > 4.0f)
        {
            m_pendingPotionBuff.valid = false;
        }
        if (m_recentItemUse.valid &&
            chrono::duration<float>(now - m_recentItemUse.at).count() > 4.0f)
        {
            m_recentItemUse.valid = false;
        }

        // 5. Active character conditions (boosts, buffs, debuffs).

        if (hasConds) {
            for (uint32_t cid = 0; cid < conditionCount; ++cid) {
                bool on = isCondOn(cid);
                auto& tr = m_conditionTimers[cid];

                if (!on) {
                    if (m_characterId != 0 && !inEnterGrace) {
                        auto charIt = m_persistedCondTimers.find(m_characterId);
                        if (charIt != m_persistedCondTimers.end()) {
                            auto condIt = charIt->second.find(cid);
                            if (condIt != charIt->second.end()) {
                                auto& pt = condIt->second;
                                if (!pt.missing) {
                                    pt.missing = true;
                                    pt.missingSince = now;
                                }
                                else if (chrono::duration<float>(now - pt.missingSince).count() >= 3.0f) {
                                    charIt->second.erase(condIt);
                                    persistedDirty = true;
                                }
                            }
                        }
                    }
                    tr.active = false;
                    continue;
                }

                // Clear any pending OFF-debounce for this active condition.
                if (m_characterId != 0) {
                    auto charIt = m_persistedCondTimers.find(m_characterId);
                    if (charIt != m_persistedCondTimers.end()) {
                        auto condIt = charIt->second.find(cid);
                        if (condIt != charIt->second.end()) {
                            condIt->second.missing = false;
                        }
                    }
                }

                if (suppressedCond[cid]) {
                    tr.active = true;
                    continue;
                }

                bool passive = isPassiveOrInternalCondition(cid);
                if (passive && !m_showPassiveConditions) {
                    continue;
                }

                bool debuff = isDebuffCondition(cid);
                bool combat = !debuff && isCombatCondition(cid);
                Category cat = debuff ? Category::Debuff : (combat ? Category::CombatBuff : Category::Boost);

                if ((cat == Category::Debuff && !m_showDebuffs) ||
                    (cat == Category::CombatBuff && !m_showCombatBuffs) ||
                    (cat == Category::Boost && !m_showBoosts))
                {
                    continue;
                }

                RawConditionInfo cinfo{};
                bool hasDesc = readConditionDescSafe(cid, cinfo);

                bool ignoredCond = isIgnoredConditionId(cid);
                if (!ignoredCond && hasDesc) {
                    if (cinfo.engName != nullptr) {
                        ignoredCond = isIgnoredConditionName(wideToUtf8(cinfo.engName));
                    }
                    if (!ignoredCond && cinfo.localName != nullptr) {
                        ignoredCond = isIgnoredConditionName(wideToUtf8(cinfo.localName));
                    }
                }

                // Match a recently consumed timed buff potion onto its target condition.
                bool matchedPotion = false;
                if (m_pendingPotionBuff.valid) {
                    bool exactMatch = find(m_pendingPotionBuff.targetConds.begin(),
                        m_pendingPotionBuff.targetConds.end(), cid) != m_pendingPotionBuff.targetConds.end();

                    if (!exactMatch && !m_pendingPotionBuff.conditionEngName.empty() &&
                        hasDesc && cinfo.engName != nullptr)
                    {
                        exactMatch = equalsIgnoreCase(wideToUtf8(cinfo.engName), m_pendingPotionBuff.conditionEngName);
                    }

                    bool fallbackMatch = m_pendingPotionBuff.confirmed && !tr.active &&
                        m_pendingPotionBuff.targetConds.empty() &&
                        m_pendingPotionBuff.conditionEngName.empty() &&
                        (!hasDesc || cinfo.defaultDurationSec == 0);

                    // Unconfirmed UseItemDefault fallback only attaches to a newly-activated condition
                    // so failed item uses while already buffed never reset an active timer.
                    bool canMatch = m_pendingPotionBuff.confirmed ? (exactMatch || fallbackMatch) : (exactMatch && !tr.active);

                    if (canMatch) {
                        tr.active = true;
                        tr.startKnown = true;
                        tr.start = m_pendingPotionBuff.consumedAt;
                        tr.durationSec = m_pendingPotionBuff.durationSec;
                        tr.sourceItemId = m_pendingPotionBuff.itemClassId;
                        if (!m_pendingPotionBuff.invImage.empty()) {
                            tr.invImage = m_pendingPotionBuff.invImage;
                        }

                        if (m_characterId != 0 && hasDesc && (cinfo.durationType == 2 || cinfo.durationType == 4)) {
                            recordPersistedTimer(m_characterId, cid, conditionNameFromDesc(cinfo, cid),
                                cinfo.durationType == 4, tr.start, tr.durationSec, tr.invImage);
                        }

                        m_pendingPotionBuff.valid = false;
                        matchedPotion = true;
                    }
                }

                if (!matchedPotion && !tr.active) {
                    tr.active = true;
                    tr.startKnown = !m_isFirstPoll;
                    tr.start = now;
                    tr.durationSec = hasDesc ? defaultConditionDurationSec(cid, cinfo) : 0.0f;
                    tr.sourceItemId = 0;
                    tr.invImage.clear();

                    // Restore persisted timer from KananBuffTimers.json / session cache.
                    // - DurationType == 4 (realtime): keeps ticking while offline via endEpochSec.
                    // - DurationType == 2 (online): pauses while offline via remainingSec.
                    bool restored = false;
                    if (m_characterId != 0 && hasDesc && (cinfo.durationType == 2 || cinfo.durationType == 4)) {
                        auto charIt = m_persistedCondTimers.find(m_characterId);
                        if (charIt != m_persistedCondTimers.end()) {
                            auto condIt = charIt->second.find(cid);
                            if (condIt != charIt->second.end()) {
                                auto& pt = condIt->second;
                                float rem = 0.0f;

                                if (pt.isRealTime) {
                                    if (pt.hasSteadyStart) {
                                        rem = pt.durationSec - chrono::duration<float>(now - pt.start).count();
                                    }
                                    else {
                                        rem = (float)(pt.endEpochSec - nowEpochSec());
                                    }
                                }
                                else {
                                    rem = pt.remainingSec;
                                }

                                if (rem > 1.0f && pt.durationSec > 0.0f) {
                                    float clampedRem = min(rem, pt.durationSec);
                                    float elapsed = pt.durationSec - clampedRem;
                                    tr.durationSec = pt.durationSec;
                                    tr.start = now - chrono::duration_cast<Clock::duration>(chrono::duration<float>(elapsed));
                                    tr.startKnown = true;
                                    tr.invImage = pt.invImage;
                                    pt.start = tr.start;
                                    pt.hasSteadyStart = true;
                                    restored = true;
                                }
                                else {
                                    charIt->second.erase(condIt);
                                    persistedDirty = true;
                                }
                            }
                        }

                        // Capture recently consumed custom/scripted item icon for newly-activated blank-icon conditions.
                        if (!restored && m_recentItemUse.valid && !m_recentItemUse.invImage.empty() &&
                            hasDesc && cinfo.posX == 0 && cinfo.posY == 0 &&
                            fallbackSkillIdForCondition(cid) == 0)
                        {
                            tr.invImage = m_recentItemUse.invImage;
                        }

                        // Persist newly observed long-running timed conditions (>= 60s) too (except Frenzy).
                        if (!restored && cid != 130 && tr.startKnown && tr.durationSec >= 60.0f) {
                            recordPersistedTimer(m_characterId, cid, conditionNameFromDesc(cinfo, cid),
                                cinfo.durationType == 4, tr.start, tr.durationSec, tr.invImage);
                        }
                    }
                    else if (m_recentItemUse.valid && !m_recentItemUse.invImage.empty() &&
                        hasDesc && cinfo.posX == 0 && cinfo.posY == 0 &&
                        fallbackSkillIdForCondition(cid) == 0)
                    {
                        tr.invImage = m_recentItemUse.invImage;
                    }
                }

                if (m_characterId != 0 && hasDesc && cinfo.durationType == 2 && tr.active && tr.startKnown && tr.durationSec >= 60.0f) {
                    auto charIt = m_persistedCondTimers.find(m_characterId);
                    if (charIt != m_persistedCondTimers.end() && charIt->second.find(cid) != charIt->second.end()) {
                        hasActiveOnlinePersisted = true;
                    }
                }

                if (ignoredCond) {
                    continue;
                }

                DisplayEntry e{};
                e.key = "cond:" + to_string(cid);
                e.category = cat;

                if (hasDesc) {
                    if (cinfo.localName != nullptr && cinfo.localName[0] != L'\0') {
                        e.name = wideToUtf8(cinfo.localName);
                    }
                    else if (cinfo.engName != nullptr && cinfo.engName[0] != L'\0') {
                        e.name = wideToUtf8(cinfo.engName);
                    }

                    if (cinfo.imageFile != nullptr && cinfo.imageFile[0] != L'\0' &&
                        (cinfo.posX != 0 || cinfo.posY != 0))
                    {
                        e.icon.sheetPath = wideToUtf8(cinfo.imageFile);
                        e.icon.cellX = (uint32_t)cinfo.posX;
                        e.icon.cellY = (uint32_t)cinfo.posY;
                        e.icon.cellSize = 16;
                    }
                }

                // Icon fallbacks for conditions with no sprite (0,0) in gui_condition_change.dds:
                // 1. Mapped combat skill icons (Frenzy -> Berserk, ArmorBearRoar -> Roar).
                // 2. Consumed item's inventory DDS icon (or representative potion item fallback).
                if (e.icon.sheetPath.empty()) {
                    if (uint16_t fbSkill = fallbackSkillIdForCondition(cid)) {
                        RawSkillInfo sinfo{};
                        if (readSkillDescSafe(fbSkill, race, sinfo) &&
                            sinfo.imageFile != nullptr && sinfo.imageFile[0] != L'\0')
                        {
                            e.icon.sheetPath = wideToUtf8(sinfo.imageFile);
                            e.icon.cellX = sinfo.xOffset;
                            e.icon.cellY = sinfo.yOffset;
                            e.icon.cellSize = 32;
                        }
                    }

                    if (e.icon.sheetPath.empty()) {
                        if (tr.invImage.empty()) {
                            if (uint32_t fbItem = fallbackPotionItemIdForCondition(cid)) {
                                tr.invImage = resolveItemInvImage(fbItem);
                            }
                        }
                        if (!tr.invImage.empty()) {
                            e.icon.sheetPath = "data/gfx/image/" + tr.invImage + ".dds";
                            e.icon.isFullImage = true;
                        }
                    }
                }

                appendConditionEffectLines(e.detailLines, cid, cinfo, hasDesc, debuff, condMgr, tr.sourceItemId);

                // Populate live numeric stat changes for Outraged/Berserk (CC 7) & Weakness (CC 17)
                // directly from IParameterBase2::Getcondition* and observed pre/post stat deltas.
                if (cid == 7 || cid == 17) {
                    if (cid == 7 && equalsIgnoreCase(e.name, "Outraged")) {
                        e.name = "Outraged (Berserk)";
                    }

                    const auto& deltaState = (cid == 7) ? m_berserkCondStats : m_weaknessCondStats;
                    float condMods[5]{};
                    const bool gotCondMods = readConditionStatModsSafe(character, condMods);
                    const bool hasDelta = deltaState.active && deltaState.hasDelta;

                    vector<TooltipLine> statLines;
                    auto pickStat = [&](float condVal, float deltaVal) -> int {
                        if (gotCondMods && fabsf(condVal) >= 0.5f) {
                            return (int)roundf(condVal);
                        }
                        if (hasDelta && fabsf(deltaVal) >= 0.5f) {
                            return (int)roundf(deltaVal);
                        }
                        return 0;
                    };

                    if (hasDelta) {
                        const auto& d = deltaState.delta;
                        if (d.minAtk != 0) {
                            addSignedStatLine(statLines, "Min Damage", d.minAtk);
                        }
                        if (d.maxAtk != 0) {
                            addSignedStatLine(statLines, "Max Damage", d.maxAtk);
                        }
                    }

                    const int dStr = pickStat(condMods[0], hasDelta ? deltaState.delta.str : 0.0f);
                    const int dInt = pickStat(condMods[1], hasDelta ? deltaState.delta.intel : 0.0f);
                    const int dDex = pickStat(condMods[2], hasDelta ? deltaState.delta.dex : 0.0f);
                    const int dWill = pickStat(condMods[3], hasDelta ? deltaState.delta.will : 0.0f);
                    const int dLuck = pickStat(condMods[4], hasDelta ? deltaState.delta.luck : 0.0f);

                    if (dStr != 0) addSignedStatLine(statLines, "Str", dStr);
                    if (dInt != 0) addSignedStatLine(statLines, "Int", dInt);
                    if (dDex != 0) addSignedStatLine(statLines, "Dex", dDex);
                    if (dWill != 0) addSignedStatLine(statLines, "Will", dWill);
                    if (dLuck != 0) addSignedStatLine(statLines, "Luck", dLuck);

                    if (hasDelta) {
                        const auto& d = deltaState.delta;
                        if (d.def != 0) addSignedStatLine(statLines, "Defense", d.def);
                        if (fabsf(d.prot) >= 0.5f) addSignedStatLine(statLines, "Protection", (int)roundf(d.prot));
                        if (fabsf(d.crit) >= 0.5f) addSignedStatLine(statLines, "Critical", (int)roundf(d.crit), "%");
                        if (d.balance != 0) addSignedStatLine(statLines, "Balance", d.balance, "%");
                        if (fabsf(d.lifeMax) >= 0.5f) addSignedStatLine(statLines, "Max HP", (int)roundf(d.lifeMax));
                        if (fabsf(d.manaMax) >= 0.5f) addSignedStatLine(statLines, "Max MP", (int)roundf(d.manaMax));
                        if (fabsf(d.staminaMax) >= 0.5f) addSignedStatLine(statLines, "Max Stamina", (int)roundf(d.staminaMax));
                    }

                    if (!statLines.empty()) {
                        e.detailLines.clear();
                        for (auto& sl : statLines) {
                            e.detailLines.push_back(move(sl));
                        }
                        if (cid == 7) {
                            addLine(e.detailLines, "Defense skill locked", LineTone::Debuff);
                        }
                    }
                }

                if (e.name.empty()) {
                    char buf[32]{};
                    snprintf(buf, sizeof(buf), "Condition %u", cid);
                    e.name = buf;
                }

                e.fallbackTag = makeFallbackTag(e.name);
                e.isStartKnown = tr.startKnown;
                e.elapsedSec = chrono::duration<float>(now - tr.start).count();

                if (tr.durationSec > 0.0f) {
                    e.hasTimer = true;
                    e.durationSec = tr.durationSec;
                    e.remainingSec = max(0.0f, tr.durationSec - e.elapsedSec);
                }

                // Enrich music-applied conditions (Sharp Aiming=29, Fast Casting=30, Berserk=7, Weakness=17)
                // with bard attribution and live pulse countdown timer.
                if (musicTracker != nullptr && (cid == 29 || cid == 30 || cid == 7 || cid == 17)) {
                    MusicBuffTracker::ActiveMusicCondBuff mcb{};
                    if (musicTracker->getActiveCondBuff(cid, mcb)) {
                        if (!mcb.bardName.empty()) {
                            e.detailLines.insert(e.detailLines.begin(),
                                TooltipLine{ "Played by " + mcb.bardName, LineTone::Neutral });
                        }
                        if (mcb.bardStillPlaying) {
                            addLine(e.detailLines, "Refreshing every 10s while bard plays", LineTone::Neutral);
                        }
                        if (mcb.durationSec > 0.0f) {
                            e.hasTimer = true;
                            e.isStartKnown = true;
                            e.isEstimate = mcb.isEstimate;
                            e.durationSec = mcb.durationSec;
                            e.remainingSec = max(0.0f, chrono::duration<float>(mcb.expiresAt - now).count());
                            e.elapsedSec = max(0.0f, chrono::duration<float>(now - mcb.startedAt).count());
                        }
                    }
                }

                m_entries.push_back(move(e));
            }
        }

        if (persistedDirty) {
            savePersistedTimers();
        }
        else if ((hasActiveOnlinePersisted || m_potionToxic.toxic > 0.01f) &&
            chrono::duration<float>(now - m_lastTimerSave).count() >= 15.0f)
        {
            snapshotOnlineTimers(m_characterId, now);
            savePersistedTimers();
        }

        // Stable MapleStory-style sort: category first, then timed before untimed, then name.
        sort(m_entries.begin(), m_entries.end(), [](const DisplayEntry& a, const DisplayEntry& b) {
            if (a.category != b.category) {
                return (int)a.category < (int)b.category;
            }
            if (a.hasTimer != b.hasTimer) {
                return a.hasTimer;
            }
            return a.name < b.name;
        });

        m_isFirstPoll = false;
    }

    void BuffIndicators::onFrame() {
        auto pruneStaleRestorationOverhead = [&]() {
            if (!m_hasRestorationWork.load(memory_order_acquire) &&
                !m_hasMusicOverheadWork.load(memory_order_acquire))
            {
                return;
            }
            static DWORD s_lastRestPrune = 0;
            const DWORD nowTick = GetTickCount();
            if (s_lastRestPrune != 0 && (nowTick - s_lastRestPrune) < 5000u) {
                return;
            }
            s_lastRestPrune = nowTick;
            pruneStaleCustomConditions();

            ground::CharacterEntry liveChars[256]{};
            const int liveCount = ground::listCharacters(liveChars, 256);
            unordered_set<uintptr_t> liveEntries;
            liveEntries.reserve(static_cast<size_t>(liveCount) + 1u);
            for (int i = 0; i < liveCount; ++i) {
                if (auto re = reinterpret_cast<uintptr_t>(readPtrSafe(liveChars[i].character, characterRenderEntryOffset)); re != 0) {
                    liveEntries.insert(re);
                }
            }
            if (auto local = ground::localCharacter(); local != nullptr) {
                if (auto re = reinterpret_cast<uintptr_t>(readPtrSafe(local, characterRenderEntryOffset)); re != 0) {
                    liveEntries.insert(re);
                }
            }

            scoped_lock<mutex> _{ m_restorationOverheadMutex };
            for (auto it = m_restorationOverheadShown.begin(); it != m_restorationOverheadShown.end(); ) {
                if (liveEntries.count(*it) == 0) {
                    it = m_restorationOverheadShown.erase(it);
                }
                else {
                    ++it;
                }
            }
            if (m_restorationTargetIds.empty() && m_restorationOverheadShown.empty()) {
                m_hasRestorationWork.store(false, memory_order_release);
            }

            for (auto it = m_musicOverheadShown.begin(); it != m_musicOverheadShown.end(); ) {
                if (liveEntries.count(*it) == 0) {
                    it = m_musicOverheadShown.erase(it);
                }
                else {
                    ++it;
                }
            }
            if (m_musicOverheadTargetIds.empty() && m_musicOverheadShown.empty()) {
                m_hasMusicOverheadWork.store(false, memory_order_release);
            }
        };

        if (!m_isEnabled) {
            // Still support standalone Restoration & Music Buff under-name icons even when the Buff Bar is off.
            const bool needStandaloneRest = m_showRestorationOverhead || m_hasRestorationWork.load(memory_order_acquire);
            const bool needStandaloneMusic = m_showMusicBuffOverhead || m_hasMusicOverheadWork.load(memory_order_acquire);
            if (needStandaloneRest || needStandaloneMusic) {
                if (ensureInit()) {
                    const auto now = Clock::now();
                    if (needStandaloneRest && !m_restorationBuffs.empty()) {
                        for (auto it = m_restorationBuffs.begin(); it != m_restorationBuffs.end(); ) {
                            float elapsed = chrono::duration<float>(now - it->start).count();
                            void* targetChar = it->isSelf ? ground::localCharacter() : ground::findCharacter(it->targetId);
                            bool targetDead = targetChar != nullptr && isCharacterDeadSafe(targetChar);
                            if (elapsed >= it->durationSec || targetDead) {
                                {
                                    scoped_lock<mutex> _{ m_restorationOverheadMutex };
                                    m_restorationTargetIds.erase(it->targetId);
                                }
                                it = m_restorationBuffs.erase(it);
                            }
                            else {
                                ++it;
                            }
                        }
                    }

                    if (needStandaloneMusic) {
                        auto* musicTracker = MusicBuffTracker::instance();
                        static Clock::time_point s_lastStandaloneMusicSync{};
                        const bool musicDirty = (musicTracker != nullptr && musicTracker->consumeDirty());
                        if (musicDirty || s_lastStandaloneMusicSync == Clock::time_point{} ||
                            chrono::duration<float>(now - s_lastStandaloneMusicSync).count() >= 0.1f)
                        {
                            s_lastStandaloneMusicSync = now;
                            if (musicTracker != nullptr) {
                                void* local = ground::localCharacter();
                                const uint64_t localId = (local != nullptr) ? getObjectIdSafe(local) : 0;
                                const bool localDead = (local != nullptr) && isCharacterDeadSafe(local);
                                musicTracker->syncWithLocal(localId, localDead);
                            }
                            syncMusicOverheadTargets();
                        }
                    }

                    pruneStaleRestorationOverhead();
                }
            }
            return;
        }

        if (!ensureInit()) {
            return;
        }

        pruneStaleRestorationOverhead();

        const auto now = Clock::now();
        const float frameDt = m_hasPolled
            ? clamp(chrono::duration<float>(now - m_lastFrameTick).count(), 0.0f, 1.0f)
            : 0.0f;
        m_lastFrameTick = now;

        // Full state/descriptor/tooltip rebuild at 20 Hz (every 50 ms), or immediately when dirty.
        // Between polls, advance timers in place so cooldown sweeps stay full-framerate smooth
        // without rebuilding std::strings and descriptors on every frame.
        bool needPoll = !m_hasPolled ||
            m_pollDirty.exchange(false, memory_order_acq_rel) ||
            (MusicBuffTracker::instance() != nullptr && MusicBuffTracker::instance()->consumeDirty()) ||
            chrono::duration<float>(now - m_lastPoll).count() >= 0.05f;

        if (!needPoll && frameDt > 0.0f) {
            for (auto& e : m_entries) {
                if (!e.hasTimer) {
                    continue;
                }
                e.elapsedSec += frameDt;
                if (e.isStartKnown && e.durationSec > 0.0f) {
                    e.remainingSec = max(0.0f, e.remainingSec - frameDt);
                    if (e.remainingSec <= 0.0f) {
                        needPoll = true;
                    }
                }
            }
        }

        if (needPoll) {
            poll();
            m_lastPoll = now;
            m_hasPolled = true;
        }
    }

    vector<BuffIndicators::DisplayEntry> BuffIndicators::buildPreviewEntries() const {
        vector<DisplayEntry> out;
        auto addSample = [&](const char* name, Category cat, float dur, float rem, const char* fullImgPath = nullptr) {
            DisplayEntry e{};
            e.key = string("preview:") + name;
            e.name = name;
            e.category = cat;
            e.fallbackTag = makeFallbackTag(name);
            if (fullImgPath != nullptr) {
                e.icon.sheetPath = fullImgPath;
                e.icon.isFullImage = true;
            }
            if (dur > 0.0f) {
                e.hasTimer = true;
                e.isStartKnown = true;
                e.durationSec = dur;
                e.remainingSec = rem;
            }
            addLine(e.detailLines, "Preview entry (drag left/right in Horizontal or top/bottom in Vertical)", LineTone::Neutral);
            out.push_back(move(e));
        };

        addSample("Final Hit", Category::CombatBuff, 30.0f, 18.0f);
        addSample("Berserk", Category::CombatBuff, 30.0f, 4.2f);
        addSample("Demigod", Category::CombatBuff, 120.0f, 84.0f);
        addSample("Mana Shield", Category::Toggle, 0.0f, 0.0f);
        addSample("Egg Salad", Category::Food, 1200.0f, 945.0f, "data/gfx/image/food_eggsalad.dds");
        addSample("Skill EXP Boost", Category::Boost, 600.0f, 412.0f);
        addSample("Poison", Category::Debuff, 30.0f, 11.0f);

        return out;
    }

    void BuffIndicators::drawIconTile(const DisplayEntry& entry, float x, float y, float size, bool isLocked,
        bool& outHovered, const DisplayEntry*& hoveredEntry)
    {
        auto* dl = ImGui::GetWindowDrawList();
        const ImVec2 p0{ x, y };
        const ImVec2 p1{ x + size, y + size };

        // Low-duration MapleStory blink/pulse for active timed buffs & debuffs.
        float alphaMul = 1.0f;
        if (m_blinkExpiring && entry.hasTimer && entry.isStartKnown &&
            entry.remainingSec > 0.0f && entry.remainingSec <= m_blinkSeconds)
        {
            float t = (float)ImGui::GetTime();
            alphaMul = 0.35f + 0.65f * (0.5f + 0.5f * sinf(t * 14.0f));
        }

        const ImU32 tint = IM_COL32(255, 255, 255, (int)(255.0f * alphaMul));

        // Tile background.
        dl->AddRectFilled(p0, p1, IM_COL32(18, 20, 26, (int)(220.0f * alphaMul)), 3.0f);

        // Draw primary game DDS icon, or fallback icon, or crisp initials badge.
        const IconRef* activeRef = nullptr;
        IconSheet* sheet = nullptr;

        if (!entry.icon.sheetPath.empty()) {
            sheet = getIconSheet(entry.icon.sheetPath);
            if (sheet != nullptr && sheet->texture != nullptr && sheet->width > 0 && sheet->height > 0) {
                activeRef = &entry.icon;
            }
        }

        if (activeRef == nullptr && !entry.fallbackIcon.sheetPath.empty()) {
            sheet = getIconSheet(entry.fallbackIcon.sheetPath);
            if (sheet != nullptr && sheet->texture != nullptr && sheet->width > 0 && sheet->height > 0) {
                activeRef = &entry.fallbackIcon;
            }
        }

        if (activeRef != nullptr && sheet != nullptr) {
            if (activeRef->isFullImage) {
                // Crop to non-transparent artwork bounds and aspect-fit centered inside the square tile.
                float sx0 = sheet->hasContentBounds ? (float)sheet->contentMinX : 0.0f;
                float sy0 = sheet->hasContentBounds ? (float)sheet->contentMinY : 0.0f;
                float sx1 = sheet->hasContentBounds ? (float)(sheet->contentMaxX + 1) : (float)sheet->width;
                float sy1 = sheet->hasContentBounds ? (float)(sheet->contentMaxY + 1) : (float)sheet->height;

                float u0 = sx0 / (float)sheet->width;
                float v0 = sy0 / (float)sheet->height;
                float u1 = sx1 / (float)sheet->width;
                float v1 = sy1 / (float)sheet->height;

                float srcW = max(1.0f, sx1 - sx0);
                float srcH = max(1.0f, sy1 - sy0);
                float avail = max(4.0f, size - 4.0f);
                float scale = min(avail / srcW, avail / srcH);
                float drawW = srcW * scale;
                float drawH = srcH * scale;
                float ox = p0.x + (size - drawW) * 0.5f;
                float oy = p0.y + (size - drawH) * 0.5f;

                dl->AddImage((ImTextureID)sheet->texture, ImVec2{ ox, oy }, ImVec2{ ox + drawW, oy + drawH },
                    ImVec2{ u0, v0 }, ImVec2{ u1, v1 }, tint);
            }
            else {
                float u0 = (float)(activeRef->cellX * activeRef->cellSize) / (float)sheet->width;
                float v0 = (float)(activeRef->cellY * activeRef->cellSize) / (float)sheet->height;
                float u1 = (float)((activeRef->cellX + 1) * activeRef->cellSize) / (float)sheet->width;
                float v1 = (float)((activeRef->cellY + 1) * activeRef->cellSize) / (float)sheet->height;

                dl->AddImage((ImTextureID)sheet->texture, ImVec2{ p0.x + 1.0f, p0.y + 1.0f },
                    ImVec2{ p1.x - 1.0f, p1.y - 1.0f }, ImVec2{ u0, v0 }, ImVec2{ u1, v1 }, tint);
            }
        }
        else {
            ImU32 bg = IM_COL32(55, 85, 130, (int)(210.0f * alphaMul));
            if (entry.category == Category::Debuff)          bg = IM_COL32(130, 42, 42, (int)(210.0f * alphaMul));
            else if (entry.category == Category::Food)       bg = IM_COL32(145, 92, 34, (int)(210.0f * alphaMul));
            else if (entry.category == Category::Boost)      bg = IM_COL32(45, 110, 62, (int)(210.0f * alphaMul));
            else if (entry.category == Category::CombatBuff) bg = IM_COL32(135, 98, 36, (int)(210.0f * alphaMul));

            dl->AddRectFilled(ImVec2{ p0.x + 1.0f, p0.y + 1.0f }, ImVec2{ p1.x - 1.0f, p1.y - 1.0f }, bg, 2.0f);
            auto ts = ImGui::CalcTextSize(entry.fallbackTag.c_str());
            ImVec2 tp{ p0.x + (size - ts.x) * 0.5f, p0.y + (size - ts.y) * 0.42f };
            dl->AddText(ImVec2{ tp.x + 1.0f, tp.y + 1.0f }, IM_COL32(0, 0, 0, 220), entry.fallbackTag.c_str());
            dl->AddText(tp, IM_COL32(245, 245, 245, (int)(255.0f * alphaMul)), entry.fallbackTag.c_str());
        }

        // MapleStory-style top-down dark fill sweep showing elapsed portion.
        if (entry.hasTimer && entry.isStartKnown && entry.durationSec > 0.0f) {
            float frac = clamp(entry.remainingSec / entry.durationSec, 0.0f, 1.0f);
            float coverFrac = 1.0f - frac;

            if (coverFrac > 0.01f) {
                float sweepY = p0.y + 1.0f + (size - 2.0f) * coverFrac;
                dl->AddRectFilled(ImVec2{ p0.x + 1.0f, p0.y + 1.0f }, ImVec2{ p1.x - 1.0f, sweepY },
                    IM_COL32(0, 0, 0, 155));
            }
        }

        // Category border.
        ImU32 border = IM_COL32(190, 190, 200, (int)(220.0f * alphaMul));
        switch (entry.category) {
        case Category::CombatBuff: border = IM_COL32(245, 200, 75, (int)(240.0f * alphaMul)); break;
        case Category::Toggle:     border = IM_COL32(95, 210, 245, (int)(235.0f * alphaMul)); break;
        case Category::Food:       border = IM_COL32(245, 155, 65, (int)(240.0f * alphaMul)); break;
        case Category::Boost:      border = IM_COL32(105, 220, 125, (int)(230.0f * alphaMul)); break;
        case Category::Debuff:     border = IM_COL32(235, 75, 75, (int)(245.0f * alphaMul)); break;
        }
        dl->AddRect(p0, p1, border, 3.0f, 0, 1.5f);

        // Optional compact target badge at top of icon (e.g., ally name on cast Restoration buffs).
        if (!entry.badgeText.empty()) {
            float badgeFontSize = clamp(size * 0.27f, 9.0f, 13.0f);
            auto* font = ImGui::GetFont();
            auto bts = font->CalcTextSizeA(badgeFontSize, FLT_MAX, 0.0f, entry.badgeText.c_str());
            float stripBot = p0.y + bts.y + 2.0f;

            dl->AddRectFilled(ImVec2{ p0.x + 1.0f, p0.y + 1.0f }, ImVec2{ p1.x - 1.0f, stripBot },
                IM_COL32(0, 0, 0, 175));

            dl->PushClipRect(ImVec2{ p0.x + 2.0f, p0.y + 1.0f }, ImVec2{ p1.x - 2.0f, stripBot }, true);
            float bx = (bts.x <= size - 4.0f) ? (p0.x + (size - bts.x) * 0.5f) : (p0.x + 2.0f);
            ImVec2 bp{ bx, p0.y + 1.0f };
            dl->AddText(font, badgeFontSize, ImVec2{ bp.x + 1.0f, bp.y + 1.0f }, IM_COL32(0, 0, 0, 240), entry.badgeText.c_str());
            dl->AddText(font, badgeFontSize, bp, IM_COL32(155, 231, 255, (int)(255.0f * alphaMul)), entry.badgeText.c_str());
            dl->PopClipRect();
        }

        // Compact MapleStory timer text at bottom of icon.
        if (m_showTimerText && entry.hasTimer && entry.isStartKnown) {
            auto txt = formatShortTime(entry.remainingSec, entry.isEstimate);
            float fontSize = clamp(size * 0.34f, 10.0f, 16.0f);
            auto* font = ImGui::GetFont();
            auto ts = font->CalcTextSizeA(fontSize, FLT_MAX, 0.0f, txt.c_str());
            float stripTop = p1.y - ts.y - 2.0f;

            dl->AddRectFilled(ImVec2{ p0.x + 1.0f, stripTop }, ImVec2{ p1.x - 1.0f, p1.y - 1.0f },
                IM_COL32(0, 0, 0, 165));

            ImVec2 tp{ p0.x + (size - ts.x) * 0.5f, p1.y - ts.y - 1.0f };
            ImU32 txtCol = (entry.remainingSec <= m_blinkSeconds)
                ? IM_COL32(255, 120, 95, 255)
                : IM_COL32(255, 255, 255, 255);

            dl->AddText(font, fontSize, ImVec2{ tp.x + 1.0f, tp.y + 1.0f }, IM_COL32(0, 0, 0, 240), txt.c_str());
            dl->AddText(font, fontSize, tp, txtCol, txt.c_str());
        }

        // Hover check works both unlocked and locked (so locked bars stay click-through AND show tooltips).
        if (m_showTooltips) {
            auto mp = ImGui::GetIO().MousePos;
            bool inside = mp.x >= p0.x && mp.x <= p1.x && mp.y >= p0.y && mp.y <= p1.y;
            if (inside && (!isLocked || !ImGui::GetIO().WantCaptureMouse)) {
                outHovered = true;
                hoveredEntry = &entry;
            }
        }
    }

    void BuffIndicators::drawTooltip(const DisplayEntry& entry) const {
        const auto display = ImGui::GetIO().DisplaySize;
        const bool hasDisplay = display.x > 0.0f && display.y > 0.0f;
        const auto& style = ImGui::GetStyle();

        // Build status string so we can measure exact width across every line (no cramped wrapping).
        string statusText;
        ImVec4 statusCol{ 0.55f, 0.88f, 1.0f, 1.0f };
        if (entry.hasTimer) {
            if (entry.isStartKnown) {
                statusText = "Remaining: " + formatLongTime(entry.remainingSec, entry.isEstimate);
                statusCol = ImVec4{ 0.98f, 0.86f, 0.45f, 1.0f };
            }
            else {
                statusText = "Active (started before Kanan saw it)";
                statusCol = ImVec4{ 0.65f, 0.68f, 0.74f, 1.0f };
            }
        }
        else {
            statusText = "Active";
        }

        float maxTextW = max(ImGui::CalcTextSize(entry.name.c_str()).x,
            ImGui::CalcTextSize(statusText.c_str()).x);
        for (const auto& line : entry.detailLines) {
            maxTextW = max(maxTextW, ImGui::CalcTextSize(line.text.c_str()).x);
        }

        const float padX = style.WindowPadding.x;
        const float maxAllowedW = hasDisplay ? max(120.0f, display.x - 16.0f) : 640.0f;
        const float targetW = min(maxTextW + padX * 2.0f + 4.0f, maxAllowedW);

        // Estimate tooltip height so we can pre-clamp its position strictly inside the game window.
        const float lineH = ImGui::GetTextLineHeightWithSpacing();
        const float estH = style.WindowPadding.y * 2.0f + lineH * (2.0f + (float)entry.detailLines.size()) +
            (entry.detailLines.empty() ? 0.0f : 8.0f);

        if (hasDisplay) {
            auto mp = ImGui::GetIO().MousePos;
            float tx = mp.x + 16.0f;
            float ty = mp.y + 16.0f;
            if (tx + targetW > display.x - 4.0f) {
                tx = mp.x - targetW - 12.0f;
            }
            if (ty + estH > display.y - 4.0f) {
                ty = mp.y - estH - 12.0f;
            }
            tx = clamp(tx, 4.0f, max(4.0f, display.x - targetW - 4.0f));
            ty = clamp(ty, 4.0f, max(4.0f, display.y - estH - 4.0f));
            ImGui::SetNextWindowPos(ImVec2{ tx, ty }, ImGuiCond_Always);
        }
        ImGui::SetNextWindowSizeConstraints(ImVec2{ targetW, 0.0f }, ImVec2{ maxAllowedW, hasDisplay ? max(80.0f, display.y - 8.0f) : 800.0f });

        ImGui::BeginTooltip();

        // Final in-window bounds clamp using actual realized tooltip size.
        if (hasDisplay) {
            auto wp = ImGui::GetWindowPos();
            auto ws = ImGui::GetWindowSize();
            float cx = clamp(wp.x, 4.0f, max(4.0f, display.x - ws.x - 4.0f));
            float cy = clamp(wp.y, 4.0f, max(4.0f, display.y - ws.y - 4.0f));
            if (fabsf(cx - wp.x) > 0.5f || fabsf(cy - wp.y) > 0.5f) {
                ImGui::SetWindowPos(ImVec2{ cx, cy });
            }
        }

        ImGui::TextUnformatted(entry.name.c_str());
        ImGui::TextColored(statusCol, "%s", statusText.c_str());

        if (!entry.detailLines.empty()) {
            ImGui::Separator();

            const ImVec4 buffCol{ 0.45f, 0.78f, 1.00f, 1.0f };    // Blue for positive stat buffs
            const ImVec4 debuffCol{ 1.00f, 0.42f, 0.42f, 1.0f };  // Red for stat debuffs / penalties
            const ImVec4 neutralCol{ 0.80f, 0.82f, 0.86f, 1.0f }; // Light gray for neutral notes

            const float wrapW = maxAllowedW - padX * 2.0f;
            for (const auto& line : entry.detailLines) {
                const ImVec4& col = line.tone == LineTone::Buff ? buffCol :
                                    line.tone == LineTone::Debuff ? debuffCol : neutralCol;
                ImGui::PushStyleColor(ImGuiCol_Text, col);
                if (ImGui::CalcTextSize(line.text.c_str()).x > wrapW) {
                    ImGui::PushTextWrapPos(wrapW);
                    ImGui::TextUnformatted(line.text.c_str());
                    ImGui::PopTextWrapPos();
                }
                else {
                    ImGui::TextUnformatted(line.text.c_str());
                }
                ImGui::PopStyleColor();
            }
        }

        ImGui::EndTooltip();
    }

    bool BuffIndicators::drawBar() {
        vector<DisplayEntry> previewEntries;
        const vector<DisplayEntry>* entriesPtr = &m_entries;

        if (m_entries.empty()) {
            if (!m_bar.preview) {
                return false;
            }
            previewEntries = buildPreviewEntries();
            entriesPtr = &previewEntries;
        }

        const auto& entries = *entriesPtr;
        const int count = (int)entries.size();
        const float cell = clamp(m_bar.iconSize, minIconSize, maxIconSize);
        const float step = cell + iconGap;

        const auto display = ImGui::GetIO().DisplaySize;
        const bool hasDisplay = display.x > 0.0f && display.y > 0.0f;

        // Cap mainSlots so the bar can never exceed the game window's own width/height.
        int maxMain = 24;
        if (hasDisplay) {
            const float axisLimit = m_bar.vertical ? display.y : display.x;
            const int maxFit = max(1, (int)floorf((axisLimit - barPad * 2.0f + iconGap) / step));
            maxMain = clamp(maxFit, 1, 24);
        }
        int mainSlots = clamp(m_bar.mainSlots, 1, maxMain);
        m_bar.mainSlots = mainSlots;

        // Cross axis always auto-expands to fit all active buffs:
        // - Horizontal: new rows automatically appear below (or above if bottomToTop) when exceeding mainSlots.
        // - Vertical: new columns automatically extend to the right when exceeding mainSlots.
        auto computeDims = [&](int mSlots, int& outCols, int& outRows, float& outW, float& outH) {
            int autoCross = max(1, (count + mSlots - 1) / mSlots);
            outCols = m_bar.vertical ? autoCross : mSlots;
            outRows = m_bar.vertical ? mSlots : autoCross;
            outW = spanForSlots(outCols, cell);
            outH = spanForSlots(outRows, cell);
        };

        auto clampToDisplay = [&](float& x, float& y, float w, float h) -> bool {
            if (!hasDisplay) {
                return false;
            }
            float maxX = max(0.0f, display.x - w);
            float maxY = max(0.0f, display.y - h);
            float nx = clamp(x, 0.0f, maxX);
            float ny = clamp(y, 0.0f, maxY);
            if (fabsf(nx - x) > 0.01f || fabsf(ny - y) > 0.01f) {
                x = nx;
                y = ny;
                return true;
            }
            return false;
        };

        int cols = 1, rows = 1;
        float barW = 0.0f, barH = 0.0f;
        computeDims(mainSlots, cols, rows, barW, barH);

        // Compute default initial placement if never saved.
        bool forcePos = false;
        if (m_bar.geometryPending) {
            if (m_bar.x < 0.0f || m_bar.y < 0.0f) {
                m_bar.x = max(0.0f, display.x - barW - 16.0f);
                m_bar.y = 16.0f;
            }
            clampToDisplay(m_bar.x, m_bar.y, barW, barH);
            m_bar.lastBarH = barH;
            forcePos = true;
        }
        else if (!m_bar.vertical && m_bar.bottomToTop && m_bar.activeEdge == ResizeEdge::None &&
            m_bar.lastBarH > 0.0f && fabsf(barH - m_bar.lastBarH) > 0.5f)
        {
            // Keep bottom edge anchored when auto-adding/removing horizontal rows in bottom-to-top mode.
            m_bar.y = max(0.0f, m_bar.y - (barH - m_bar.lastBarH));
            forcePos = true;
        }

        const auto mousePos = ImGui::GetIO().MousePos;
        ResizeEdge hoveredEdge = ResizeEdge::None;

        if (m_bar.locked) {
            m_bar.activeEdge = ResizeEdge::None;
            m_bar.interacting = false;
        }
        else if (!m_bar.geometryPending) {
            constexpr float edgeHit = 7.0f;

            // Horizontal: drag Left/Right to change icons per row (new rows auto-wrap below).
            // Vertical: drag Top/Bottom to change icons per column (new columns auto-extend right).
            if (!m_bar.vertical) {
                const bool inY = mousePos.y >= m_bar.y - 2.0f && mousePos.y <= m_bar.y + barH + 2.0f;
                if (inY && fabsf(mousePos.x - m_bar.x) <= edgeHit) {
                    hoveredEdge = ResizeEdge::Left;
                }
                else if (inY && fabsf(mousePos.x - (m_bar.x + barW)) <= edgeHit) {
                    hoveredEdge = ResizeEdge::Right;
                }
            }
            else {
                const bool inX = mousePos.x >= m_bar.x - 2.0f && mousePos.x <= m_bar.x + barW + 2.0f;
                if (inX && fabsf(mousePos.y - m_bar.y) <= edgeHit) {
                    hoveredEdge = ResizeEdge::Top;
                }
                else if (inX && fabsf(mousePos.y - (m_bar.y + barH)) <= edgeHit) {
                    hoveredEdge = ResizeEdge::Bottom;
                }
            }

            if (m_bar.activeEdge == ResizeEdge::None && hoveredEdge != ResizeEdge::None &&
                ImGui::IsMouseClicked(ImGuiMouseButton_Left) && !ImGui::IsAnyItemActive())
            {
                m_bar.activeEdge = hoveredEdge;
                m_bar.interacting = true;
                if (hoveredEdge == ResizeEdge::Top) {
                    m_bar.dragAnchorEdge = m_bar.y + barH;
                }
                else if (hoveredEdge == ResizeEdge::Bottom) {
                    m_bar.dragStartOrigin = m_bar.y;
                }
                else if (hoveredEdge == ResizeEdge::Left) {
                    m_bar.dragAnchorEdge = m_bar.x + barW;
                }
                else if (hoveredEdge == ResizeEdge::Right) {
                    m_bar.dragStartOrigin = m_bar.x;
                }
            }

            if (m_bar.activeEdge != ResizeEdge::None) {
                if (!ImGui::IsMouseDown(ImGuiMouseButton_Left)) {
                    m_bar.activeEdge = ResizeEdge::None;
                }
                else {
                    float prevH = barH;
                    float desiredSpan = 0.0f;
                    if (m_bar.activeEdge == ResizeEdge::Right)       desiredSpan = mousePos.x - m_bar.dragStartOrigin;
                    else if (m_bar.activeEdge == ResizeEdge::Left)   desiredSpan = m_bar.dragAnchorEdge - mousePos.x;
                    else if (m_bar.activeEdge == ResizeEdge::Bottom) desiredSpan = mousePos.y - m_bar.dragStartOrigin;
                    else if (m_bar.activeEdge == ResizeEdge::Top)    desiredSpan = m_bar.dragAnchorEdge - mousePos.y;

                    mainSlots = snapSlotsForSpan(desiredSpan, cell, 1, maxMain);
                    m_bar.mainSlots = mainSlots;
                    computeDims(mainSlots, cols, rows, barW, barH);

                    if (m_bar.activeEdge == ResizeEdge::Left) {
                        m_bar.x = max(0.0f, m_bar.dragAnchorEdge - barW);
                    }
                    else if (m_bar.activeEdge == ResizeEdge::Top) {
                        m_bar.y = max(0.0f, m_bar.dragAnchorEdge - barH);
                    }

                    if (!m_bar.vertical && m_bar.bottomToTop && fabsf(barH - prevH) > 0.5f) {
                        m_bar.y = max(0.0f, m_bar.y - (barH - prevH));
                    }
                    clampToDisplay(m_bar.x, m_bar.y, barW, barH);
                    forcePos = true;
                }
            }

            ResizeEdge cursorEdge = m_bar.activeEdge != ResizeEdge::None ? m_bar.activeEdge : hoveredEdge;
            if (cursorEdge == ResizeEdge::Top || cursorEdge == ResizeEdge::Bottom) {
                ImGui::SetMouseCursor(ImGuiMouseCursor_ResizeNS);
            }
            else if (cursorEdge == ResizeEdge::Left || cursorEdge == ResizeEdge::Right) {
                ImGui::SetMouseCursor(ImGuiMouseCursor_ResizeEW);
            }
        }

        // Always keep the entire buff container strictly inside the game window bounds.
        if (clampToDisplay(m_bar.x, m_bar.y, barW, barH)) {
            forcePos = true;
        }

        // Always snap window size strictly to the allocated slot grid (never pixel-by-pixel).
        ImGui::SetNextWindowSize(ImVec2{ barW, barH }, ImGuiCond_Always);
        if (forcePos) {
            ImGui::SetNextWindowPos(ImVec2{ m_bar.x, m_bar.y }, ImGuiCond_Always);
            m_bar.geometryPending = false;
        }
        m_bar.lastBarH = barH;

        ImGui::SetNextWindowBgAlpha(m_bar.bgOpacity);

        ImGuiWindowFlags flags = ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoCollapse |
            ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse |
            ImGuiWindowFlags_NoFocusOnAppearing | ImGuiWindowFlags_NoNav |
            ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoResize;

        if (m_bar.locked) {
            flags |= ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoInputs;
        }
        else if (m_bar.activeEdge != ResizeEdge::None || hoveredEdge != ResizeEdge::None) {
            flags |= ImGuiWindowFlags_NoMove;
        }

        constexpr float hoverPad = 7.0f;
        const bool mouseNearBar = (barW > 0.0f && barH > 0.0f) &&
            mousePos.x >= m_bar.x - hoverPad && mousePos.x <= m_bar.x + barW + hoverPad &&
            mousePos.y >= m_bar.y - hoverPad && mousePos.y <= m_bar.y + barH + hoverPad;

        const bool showOutline = !m_bar.locked && (!m_bar.outlineOnHover || mouseNearBar || m_bar.interacting);

        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2{ barPad, barPad });
        ImGui::PushStyleVar(ImGuiStyleVar_WindowMinSize, ImVec2{ spanForSlots(1, cell), spanForSlots(1, cell) });
        ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 4.0f);
        ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, showOutline ? 1.5f : 0.0f);
        if (showOutline) {
            ImGui::PushStyleColor(ImGuiCol_Border, ImVec4{ 0.85f, 0.78f, 0.45f, 0.85f });
        }

        bool hovered = false;
        const DisplayEntry* hoveredEntry = nullptr;

        if (ImGui::Begin("##BuffIndicatorsBar", nullptr, flags)) {
            auto winPos = ImGui::GetWindowPos();
            if (clampToDisplay(winPos.x, winPos.y, barW, barH)) {
                ImGui::SetWindowPos(winPos);
            }
            if (m_bar.activeEdge == ResizeEdge::None) {
                m_bar.x = winPos.x;
                m_bar.y = winPos.y;
            }

            if (!m_bar.locked) {
                bool winHovered = ImGui::IsWindowHovered(ImGuiHoveredFlags_AllowWhenBlockedByActiveItem);
                if ((winHovered || hoveredEdge != ResizeEdge::None) && ImGui::IsMouseDown(ImGuiMouseButton_Left)) {
                    m_bar.interacting = true;
                }
                else if (!ImGui::IsMouseDown(ImGuiMouseButton_Left)) {
                    m_bar.interacting = false;
                }
            }

            // While unlocked & showing outline, draw faint slot outlines so allocated space for future buffs is clear.
            if (showOutline) {
                auto* dl = ImGui::GetWindowDrawList();
                const ImU32 slotCol = IM_COL32(255, 255, 255, 34);
                for (int r = 0; r < rows; ++r) {
                    for (int c = 0; c < cols; ++c) {
                        float sx = winPos.x + barPad + c * step;
                        float sy = winPos.y + barPad + r * step;
                        dl->AddRect(ImVec2{ sx, sy }, ImVec2{ sx + cell, sy + cell }, slotCol, 3.0f, 0, 1.0f);
                    }
                }
            }

            // Horizontal: fills row-by-row (top-to-bottom, or bottom-to-top if enabled), left-to-right or right-to-left.
            // Vertical: fills column-by-column from the left extending right (top-to-bottom, or bottom-to-top if enabled).
            for (int i = 0; i < count; ++i) {
                float ix = 0.0f;
                float iy = 0.0f;

                if (!m_bar.vertical) {
                    int col = i % cols;
                    int row = i / cols;
                    ix = m_bar.rightToLeft
                        ? (winPos.x + barW - barPad - (col + 1) * cell - col * iconGap)
                        : (winPos.x + barPad + col * step);
                    iy = m_bar.bottomToTop
                        ? (winPos.y + barH - barPad - (row + 1) * cell - row * iconGap)
                        : (winPos.y + barPad + row * step);
                }
                else {
                    int row = i % rows;
                    int col = i / rows;
                    ix = winPos.x + barPad + col * step;
                    iy = m_bar.bottomToTop
                        ? (winPos.y + barH - barPad - (row + 1) * cell - row * iconGap)
                        : (winPos.y + barPad + row * step);
                }

                drawIconTile(entries[i], ix, iy, cell, m_bar.locked, hovered, hoveredEntry);
            }

            // Draw subtle edge grip bars on the resizable sides (Left/Right in Horizontal, Top/Bottom in Vertical).
            if (showOutline) {
                auto* dl = ImGui::GetWindowDrawList();
                const ImU32 idleGrip = IM_COL32(235, 215, 130, 175);
                const ImU32 hotGrip = IM_COL32(255, 240, 165, 255);

                if (!m_bar.vertical) {
                    float gripH = min(36.0f, max(14.0f, barH * 0.45f));
                    float gy0 = winPos.y + (barH - gripH) * 0.5f;
                    float gy1 = gy0 + gripH;
                    ImU32 leftCol = (m_bar.activeEdge == ResizeEdge::Left || hoveredEdge == ResizeEdge::Left) ? hotGrip : idleGrip;
                    ImU32 rightCol = (m_bar.activeEdge == ResizeEdge::Right || hoveredEdge == ResizeEdge::Right) ? hotGrip : idleGrip;
                    dl->AddLine(ImVec2{ winPos.x + 2.0f, gy0 }, ImVec2{ winPos.x + 2.0f, gy1 }, leftCol, 2.0f);
                    dl->AddLine(ImVec2{ winPos.x + barW - 2.0f, gy0 }, ImVec2{ winPos.x + barW - 2.0f, gy1 }, rightCol, 2.0f);
                }
                else {
                    float gripW = min(36.0f, max(14.0f, barW * 0.45f));
                    float gx0 = winPos.x + (barW - gripW) * 0.5f;
                    float gx1 = gx0 + gripW;
                    ImU32 topCol = (m_bar.activeEdge == ResizeEdge::Top || hoveredEdge == ResizeEdge::Top) ? hotGrip : idleGrip;
                    ImU32 botCol = (m_bar.activeEdge == ResizeEdge::Bottom || hoveredEdge == ResizeEdge::Bottom) ? hotGrip : idleGrip;
                    dl->AddLine(ImVec2{ gx0, winPos.y + 2.0f }, ImVec2{ gx1, winPos.y + 2.0f }, topCol, 2.0f);
                    dl->AddLine(ImVec2{ gx0, winPos.y + barH - 2.0f }, ImVec2{ gx1, winPos.y + barH - 2.0f }, botCol, 2.0f);
                }
            }
        }

        ImGui::End();

        if (showOutline) {
            ImGui::PopStyleColor();
        }
        ImGui::PopStyleVar(4);

        if (hovered && hoveredEntry != nullptr) {
            drawTooltip(*hoveredEntry);
        }

        return !m_bar.locked;
    }

    bool BuffIndicators::onWindow() {
        if (!m_isEnabled) {
            return false;
        }

        return drawBar();
    }

    void BuffIndicators::onUI() {
        if (!ImGui::TreeNode(getName().c_str())) {
            return;
        }

        ImGui::TextWrapped(
            "Shows active combat buffs, toggles, food buffs, boosts, and debuffs in a movable, "
            "slot-snapped MapleStory-style icon bar. Drag left/right (Horizontal) or top/bottom (Vertical) "
            "to resize in whole icon-size steps; overflow wraps automatically.");
        ImGui::Dummy(ImVec2{ 0.0f, 4.0f });

        if (ImGui::Checkbox("Enable Buff Indicators##BuffInd", &m_isEnabled)) {
            m_pollDirty.store(true, memory_order_release);
        }
        ImGui::BeginDisabled(!m_isEnabled);

        ImGui::Checkbox("Lock position & size##BuffIndLock", &m_bar.locked);
        ImGui::SameLine();
        ImGui::Checkbox("Preview##BuffIndPrev", &m_bar.preview);

        ImGui::TextDisabled("Orientation:");
        ImGui::SameLine();
        if (ImGui::RadioButton("Horizontal##BuffIndOrientH", !m_bar.vertical)) {
            m_bar.vertical = false;
            m_bar.activeEdge = ResizeEdge::None;
        }
        ImGui::SameLine();
        if (ImGui::RadioButton("Vertical##BuffIndOrientV", m_bar.vertical)) {
            m_bar.vertical = true;
            m_bar.activeEdge = ResizeEdge::None;
        }

        if (!m_bar.vertical) {
            ImGui::TextDisabled("Length: %d per row (drag left/right edge; wraps below)", m_bar.mainSlots);
        }
        else {
            ImGui::TextDisabled("Length: %d per column (drag top/bottom edge; extends right)", m_bar.mainSlots);
        }

        ImGui::SliderFloat("Icon size##BuffIndSize", &m_bar.iconSize, minIconSize, maxIconSize, "%.0f px");
        ImGui::SliderFloat("Background##BuffIndBg", &m_bar.bgOpacity, 0.0f, 0.9f, "%.2f");
        if (!m_bar.vertical) {
            ImGui::Checkbox("Flow right-to-left##BuffIndRTL", &m_bar.rightToLeft);
            ImGui::SameLine();
        }
        ImGui::Checkbox("Flow bottom-to-top##BuffIndBTT", &m_bar.bottomToTop);
        ImGui::Checkbox("Show outline only on hover##BuffIndHoverOutline", &m_bar.outlineOnHover);

        ImGui::Separator();

        ImGui::Checkbox("Show timer text##BuffInd", &m_showTimerText);
        ImGui::SameLine();
        ImGui::Checkbox("Show hover tooltips##BuffInd", &m_showTooltips);
        ImGui::Checkbox("Blink when expiring soon##BuffInd", &m_blinkExpiring);
        if (m_blinkExpiring) {
            ImGui::SameLine();
            ImGui::SetNextItemWidth(90.0f);
            ImGui::SliderFloat("sec##BuffIndBlink", &m_blinkSeconds, 2.0f, 15.0f, "%.0f s");
        }
        if (ImGui::Checkbox("Show own Rain Casting cloud timer##BuffIndRainCaster", &m_showRainCasterTimer)) {
            m_pollDirty.store(true, memory_order_release);
        }
        if (ImGui::IsItemHovered()) {
            ImGui::SetTooltip("Shows a countdown indicator for your active Rain Casting cloud even when you step outside its radius.");
        }
        if (ImGui::Checkbox("Show music buffs (Playing Instrument)##BuffIndMusic", &m_showMusicBuffs)) {
            m_pollDirty.store(true, memory_order_release);
        }
        if (ImGui::IsItemHovered()) {
            ImGui::SetTooltip("Shows music buffs received from Playing Instrument (song type, bard name, exact stat bonuses, and duration).");
        }

        ImGui::Separator();

        ImGui::TextDisabled("Categories:");
        bool catChanged = false;
        catChanged |= ImGui::Checkbox("Combat buffs##BuffIndCatCombat", &m_showCombatBuffs);
        ImGui::SameLine();
        catChanged |= ImGui::Checkbox("Toggles##BuffIndCatToggle", &m_showToggles);
        ImGui::SameLine();
        catChanged |= ImGui::Checkbox("Food##BuffIndCatFood", &m_showFoodBuffs);
        catChanged |= ImGui::Checkbox("Boosts##BuffIndCatBoost", &m_showBoosts);
        ImGui::SameLine();
        catChanged |= ImGui::Checkbox("Debuffs##BuffIndCatDebuff", &m_showDebuffs);
        catChanged |= ImGui::Checkbox("Include passive & set-effect conditions##BuffIndCatPassive", &m_showPassiveConditions);
        if (catChanged) {
            m_pollDirty.store(true, memory_order_release);
        }

        ImGui::Separator();

        ensureIgnoreCatalog();

        ImGui::TextDisabled("Ignore conditions & skills:");
        const float comboAvailW = ImGui::GetContentRegionAvail().x;
        const float popupContentW = max(320.0f, comboAvailW - ImGui::GetStyle().WindowPadding.x * 2.0f);
        ImGui::SetNextItemWidth(-1.0f);
        if (ImGui::BeginCombo("##BuffIndIgnorePicker", "Search & select condition to ignore...", ImGuiComboFlags_HeightLarge)) {
            if (ImGui::IsWindowAppearing()) {
                ImGui::SetKeyboardFocusHere();
            }

            const bool hasSearch = m_ignoreSearchBuf[0] != '\0';
            const float clearBtnW = hasSearch
                ? (ImGui::CalcTextSize("Clear").x + ImGui::GetStyle().FramePadding.x * 2.0f + ImGui::GetStyle().ItemSpacing.x)
                : 0.0f;
            ImGui::SetNextItemWidth(max(120.0f, popupContentW - clearBtnW));
            bool enterPressed = ImGui::InputTextWithHint("##BuffIndIgnoreFilter",
                "Type to filter by name or ID...",
                m_ignoreSearchBuf.data(), m_ignoreSearchBuf.size(),
                ImGuiInputTextFlags_EnterReturnsTrue);

            if (hasSearch) {
                ImGui::SameLine();
                if (ImGui::SmallButton("Clear##BuffIndIgnoreFilterClr")) {
                    m_ignoreSearchBuf[0] = '\0';
                }
            }

            ImGui::Separator();

            string filterRaw = trimCopy(m_ignoreSearchBuf.data());
            string filterLower = lowerCopy(filterRaw);

            int firstMatchIdx = -1;
            bool exactMatch = false;
            int matchCount = 0;

            if (ImGui::BeginChild("##BuffIndIgnoreDropdownList", ImVec2(popupContentW, 220.0f), false)) {
                for (int i = 0; i < static_cast<int>(m_ignoreCatalog.size()); ++i) {
                    const auto& item = m_ignoreCatalog[i];
                    if (!filterLower.empty() && item.searchText.find(filterLower) == string::npos) {
                        continue;
                    }

                    if (firstMatchIdx < 0) {
                        firstMatchIdx = i;
                    }
                    if (!filterLower.empty() &&
                        (lowerCopy(item.displayName) == filterLower ||
                         lowerCopy(item.engName) == filterLower ||
                         item.token == filterRaw))
                    {
                        exactMatch = true;
                    }
                    ++matchCount;

                    bool ignored = isCatalogEntryIgnored(item);
                    string rowLabel = (ignored ? "[Ignored] " : "") + item.comboLabel + "##BuffIndCat" + to_string(i);
                    if (ImGui::Selectable(rowLabel.c_str(), ignored, ImGuiSelectableFlags_DontClosePopups)) {
                        if (ignored) {
                            removeIgnoredCatalogEntry(item);
                        }
                        else {
                            addIgnoredToken(item.token);
                        }
                    }
                }

                if (matchCount == 0 && filterRaw.empty()) {
                    ImGui::TextDisabled("Condition list will populate once in-game.");
                }
                else if (matchCount == 0) {
                    ImGui::TextDisabled("No matching conditions.");
                }

                if (!filterRaw.empty() && !exactMatch) {
                    ImGui::Separator();
                    string customLabel = "Add custom ignore: \"" + filterRaw + "\"##BuffIndCustomIgnore";
                    if (ImGui::Selectable(customLabel.c_str(), false, ImGuiSelectableFlags_DontClosePopups)) {
                        addIgnoredToken(filterRaw);
                        m_ignoreSearchBuf[0] = '\0';
                    }
                }
            }
            ImGui::EndChild();

            if (enterPressed && !filterRaw.empty()) {
                if (firstMatchIdx >= 0) {
                    const auto& item = m_ignoreCatalog[firstMatchIdx];
                    if (isCatalogEntryIgnored(item)) {
                        removeIgnoredCatalogEntry(item);
                    }
                    else {
                        addIgnoredToken(item.token);
                    }
                }
                else {
                    addIgnoredToken(filterRaw);
                    m_ignoreSearchBuf[0] = '\0';
                }
            }

            ImGui::EndCombo();
        }
        if (ImGui::IsItemHovered()) {
            ImGui::SetTooltip("Open the dropdown to browse all conditions alphabetically or type to filter. Click any item to toggle ignoring it.");
        }

        char ignoredHeader[64]{};
        snprintf(ignoredHeader, sizeof(ignoredHeader), "Ignored Conditions (%zu)###BuffIndIgnoredList", m_ignoredTokens.size());
        if (ImGui::TreeNode(ignoredHeader)) {
            if (m_ignoredTokens.empty()) {
                ImGui::TextDisabled("No conditions are currently ignored.");
            }
            else {
                size_t removeIdx = static_cast<size_t>(-1);
                for (size_t i = 0; i < m_ignoredTokens.size(); ++i) {
                    char btnLabel[48]{};
                    snprintf(btnLabel, sizeof(btnLabel), "Remove##BuffIndUnignore%zu", i);
                    if (ImGui::SmallButton(btnLabel)) {
                        removeIdx = i;
                    }
                    ImGui::SameLine();
                    string label = friendlyIgnoredLabel(m_ignoredTokens[i]);
                    ImGui::TextUnformatted(label.c_str());
                }

                if (removeIdx != static_cast<size_t>(-1)) {
                    removeIgnoredTokenByIndex(removeIdx);
                }

                if (m_ignoredTokens.size() >= 2) {
                    ImGui::Spacing();
                    if (ImGui::SmallButton("Clear all##BuffIndIgnoreClearAll")) {
                        m_ignoredTokens.clear();
                        syncIgnoredTextFromTokens();
                    }
                }
            }
            ImGui::TreePop();
        }

        if (ImGui::Button("Reset position & size##BuffIndReset")) {
            m_bar.x = -1.0f;
            m_bar.y = -1.0f;
            m_bar.mainSlots = 8;
            m_bar.lastBarH = 0.0f;
            m_bar.activeEdge = ResizeEdge::None;
            m_bar.geometryPending = true;
        }

        ImGui::EndDisabled();

        // Dedicated section for under-name character condition icons (works independently of the Buff Bar).
        ImGui::Spacing();
        ImGui::Separator();
        ImGui::Spacing();

        if (!m_isInitialized) {
            ensureInit();
        }

        const bool medAvail = MeditationTint::isConditionLoaded();
        const bool ccAvail = ChainCylinderTint::isConditionLoaded();
        const bool restAvail = m_restorationCondLoaded;
        const bool musicAvail = m_musicBuffCondLoaded;

        bool medOn = medAvail && MeditationTint::isConditionShown();
        bool ccOn = ccAvail && ChainCylinderTint::isConditionShown();
        bool restOn = restAvail && m_showRestorationOverhead;
        bool musicOn = musicAvail && m_showMusicBuffOverhead;

        const int totalIcons = (medAvail ? 1 : 0) + (ccAvail ? 1 : 0) + (restAvail ? 1 : 0) + (musicAvail ? 1 : 0);
        const int activeIcons = (medOn ? 1 : 0) + (ccOn ? 1 : 0) + (restOn ? 1 : 0) + (musicOn ? 1 : 0);

        char charIconHdr[96]{};
        if (totalIcons > 0) {
            snprintf(charIconHdr, sizeof(charIconHdr), "Character Icons (Under Name)  [%d / %d ON]###BuffIndCharIcons",
                activeIcons, totalIcons);
        }
        else {
            snprintf(charIconHdr, sizeof(charIconHdr), "Character Icons (Under Name)###BuffIndCharIcons");
        }

        if (ImGui::CollapsingHeader(charIconHdr, ImGuiTreeNodeFlags_DefaultOpen)) {
            ImGui::PushStyleColor(ImGuiCol_Text, ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled));
            ImGui::TextWrapped("Shows extra status icons under player names alongside normal game conditions. Works even if the Buff Bar above is disabled.");
            ImGui::PopStyleColor();

            if (totalIcons == 0) {
                ImGui::TextDisabled("Character icons become available once loaded into the game.");
            }
            else {
                ImGui::Spacing();
                if (ImGui::SmallButton("Enable All##BuffIndCharIconsAllOn")) {
                    if (medAvail) MeditationTint::setConditionShown(true);
                    if (ccAvail) ChainCylinderTint::setConditionShown(true);
                    if (restAvail) {
                        m_showRestorationOverhead = true;
                        m_hasRestorationWork.store(true, memory_order_release);
                    }
                    if (musicAvail) {
                        m_showMusicBuffOverhead = true;
                        syncMusicOverheadTargets();
                        m_hasMusicOverheadWork.store(true, memory_order_release);
                    }
                    medOn = medAvail;
                    ccOn = ccAvail;
                    restOn = restAvail;
                    musicOn = musicAvail;
                }
                ImGui::SameLine();
                if (ImGui::SmallButton("Disable All##BuffIndCharIconsAllOff")) {
                    if (medAvail) MeditationTint::setConditionShown(false);
                    if (ccAvail) ChainCylinderTint::setConditionShown(false);
                    if (restAvail) {
                        m_showRestorationOverhead = false;
                        m_hasRestorationWork.store(true, memory_order_release);
                    }
                    if (musicAvail) {
                        m_showMusicBuffOverhead = false;
                        syncMusicOverheadTargets();
                        m_hasMusicOverheadWork.store(true, memory_order_release);
                    }
                    medOn = false;
                    ccOn = false;
                    restOn = false;
                    musicOn = false;
                }

                ImGui::Spacing();

                auto drawCharIconCard = [&](const char* id, const char* title, const char* subtitle,
                    const string& sheetPath, uint32_t cellX, uint32_t cellY, const char* fbTag,
                    bool& value, bool available) -> bool
                {
                    if (!available) {
                        return false;
                    }

                    const float availW = ImGui::GetContentRegionAvail().x;
                    const float cardW = max(180.0f, availW);
                    const float lineH = ImGui::GetTextLineHeight();
                    const float fontSz = ImGui::GetFontSize();
                    ImFont* font = ImGui::GetFont();
                    const float iconSz = 26.0f;
                    const float padX = 10.0f;
                    const float padY = 8.0f;
                    const float pillW = max(44.0f, ImGui::CalcTextSize("OFF").x + 18.0f);
                    const float pillH = max(20.0f, lineH + 4.0f);
                    const float textLeftOff = padX + iconSz + 10.0f;
                    const float textMaxW = max(80.0f, cardW - textLeftOff - pillW - padX - 10.0f);
                    const float subH = ImGui::CalcTextSize(subtitle, nullptr, false, textMaxW).y;
                    const float cardH = max(iconSz + padY * 2.0f, lineH + 3.0f + subH + padY * 2.0f);

                    ImVec2 pos = ImGui::GetCursorScreenPos();
                    ImVec2 pMax(pos.x + cardW, pos.y + cardH);

                    ImGui::PushID(id);
                    bool clicked = ImGui::InvisibleButton("##CharIconCard", ImVec2(cardW, cardH));
                    bool hovered = ImGui::IsItemHovered();
                    if (clicked) {
                        value = !value;
                    }

                    auto* dl = ImGui::GetWindowDrawList();
                    const ImU32 bgCol = value
                        ? (hovered ? IM_COL32(34, 62, 50, 225) : IM_COL32(28, 52, 42, 200))
                        : (hovered ? IM_COL32(46, 52, 66, 210) : IM_COL32(32, 36, 46, 185));
                    const ImU32 borderCol = value
                        ? (hovered ? IM_COL32(95, 215, 145, 240) : IM_COL32(66, 175, 118, 185))
                        : (hovered ? IM_COL32(120, 140, 175, 185) : IM_COL32(72, 82, 102, 130));

                    dl->AddRectFilled(pos, pMax, bgCol, 6.0f);
                    dl->AddRect(pos, pMax, borderCol, 6.0f, 0, 1.0f);

                    // Left: live in-game skill icon (26x26) or crisp fallback badge.
                    const ImVec2 icoMin(pos.x + padX, pos.y + (cardH - iconSz) * 0.5f);
                    const ImVec2 icoMax(icoMin.x + iconSz, icoMin.y + iconSz);
                    dl->AddRectFilled(icoMin, icoMax, IM_COL32(18, 22, 30, 220), 4.0f);

                    bool drewIcon = false;
                    if (!sheetPath.empty()) {
                        if (auto* sheet = getIconSheet(sheetPath); sheet != nullptr && sheet->texture != nullptr &&
                            sheet->width > 0 && sheet->height > 0)
                        {
                            float u0 = (float)(cellX * 32u) / (float)sheet->width;
                            float v0 = (float)(cellY * 32u) / (float)sheet->height;
                            float u1 = (float)((cellX + 1u) * 32u) / (float)sheet->width;
                            float v1 = (float)((cellY + 1u) * 32u) / (float)sheet->height;
                            dl->AddImage((ImTextureID)sheet->texture, icoMin, icoMax, ImVec2(u0, v0), ImVec2(u1, v1),
                                value ? IM_COL32(255, 255, 255, 255) : IM_COL32(175, 180, 192, 200));
                            drewIcon = true;
                        }
                    }
                    if (!drewIcon) {
                        ImVec2 ts = ImGui::CalcTextSize(fbTag);
                        dl->AddText(ImVec2(icoMin.x + (iconSz - ts.x) * 0.5f, icoMin.y + (iconSz - ts.y) * 0.5f),
                            IM_COL32(220, 225, 235, 230), fbTag);
                    }
                    dl->AddRect(icoMin, icoMax, value ? IM_COL32(95, 215, 145, 200) : IM_COL32(90, 100, 120, 140), 4.0f);

                    // Center: title + wrapped subtitle.
                    const float tx = pos.x + textLeftOff;
                    const float ty = pos.y + padY;
                    dl->AddText(font, fontSz, ImVec2(tx, ty),
                        value ? IM_COL32(242, 248, 245, 255) : IM_COL32(195, 202, 215, 225), title);
                    dl->AddText(font, fontSz, ImVec2(tx, ty + lineH + 3.0f),
                        value ? IM_COL32(180, 215, 195, 235) : IM_COL32(138, 146, 162, 210),
                        subtitle, nullptr, textMaxW);

                    // Right: ON / OFF status pill.
                    const ImVec2 pillMin(pMax.x - padX - pillW, pos.y + (cardH - pillH) * 0.5f);
                    const ImVec2 pillMax(pillMin.x + pillW, pillMin.y + pillH);
                    dl->AddRectFilled(pillMin, pillMax,
                        value ? IM_COL32(46, 168, 102, 235) : IM_COL32(62, 68, 82, 200), pillH * 0.5f);
                    const char* pillTxt = value ? "ON" : "OFF";
                    ImVec2 pts = ImGui::CalcTextSize(pillTxt);
                    dl->AddText(ImVec2(pillMin.x + (pillW - pts.x) * 0.5f, pillMin.y + (pillH - pts.y) * 0.5f),
                        value ? IM_COL32(255, 255, 255, 255) : IM_COL32(175, 182, 196, 220), pillTxt);

                    ImGui::PopID();
                    ImGui::Dummy(ImVec2(0.0f, 3.0f));
                    return clicked;
                };

                static const string kMedSheet = "data/gfx/image/gui_icon_skill_000.dds";
                static const string kCcSheet = "data/gfx/image/gui_icon_skill_001.dds";
                static const string kRestSheet = "data/gfx/image/gui_icon_skill_002.dds";

                if (drawCharIconCard("MedIcon", "Meditation",
                    "Shows under character names while meditating.",
                    kMedSheet, 7, 2, "MD", medOn, medAvail))
                {
                    MeditationTint::setConditionShown(medOn);
                }

                if (drawCharIconCard("CCIcon", "Chain Cylinder",
                    "Shows under character names while Chain Cylinder is active.",
                    kCcSheet, 4, 12, "CC", ccOn, ccAvail))
                {
                    ChainCylinderTint::setConditionShown(ccOn);
                }

                if (drawCharIconCard("RestIcon", "Restoration",
                    "Shows under yourself and allies you cast Restoration on.",
                    kRestSheet, 2, 6, "RS", restOn, restAvail))
                {
                    m_showRestorationOverhead = restOn;
                    m_hasRestorationWork.store(true, memory_order_release);
                }

                if (drawCharIconCard("MusicIcon", "Music Buff",
                    "Shows under character names while receiving a Bard's Song music buff.",
                    kMedSheet, 4, 0, "MB", musicOn, musicAvail))
                {
                    m_showMusicBuffOverhead = musicOn;
                    syncMusicOverheadTargets();
                    m_hasMusicOverheadWork.store(true, memory_order_release);
                }
            }
        }

        ImGui::Dummy(ImVec2{ 0.0f, 4.0f });
        ImGui::TreePop();
    }

    void BuffIndicators::onConfigLoad(const Config& cfg) {
        m_isEnabled = cfg.get<bool>("BuffIndicators.Enabled").value_or(false);
        m_showTimerText = cfg.get<bool>("BuffIndicators.ShowTimerText").value_or(true);
        m_showTooltips = cfg.get<bool>("BuffIndicators.ShowTooltips").value_or(true);
        m_blinkExpiring = cfg.get<bool>("BuffIndicators.BlinkExpiring").value_or(true);
        m_blinkSeconds = clamp(cfg.get<float>("BuffIndicators.BlinkSeconds").value_or(5.0f), 2.0f, 15.0f);
        m_showRestorationOverhead = cfg.get<bool>("BuffIndicators.ShowRestorationOverhead").value_or(true);
        m_showMusicBuffOverhead = cfg.get<bool>("BuffIndicators.ShowMusicBuffOverhead").value_or(true);
        m_showRainCasterTimer = cfg.get<bool>("BuffIndicators.ShowRainCasterTimer").value_or(true);
        m_showMusicBuffs = cfg.get<bool>("BuffIndicators.ShowMusicBuffs").value_or(true);

        m_showCombatBuffs = cfg.get<bool>("BuffIndicators.ShowCombatBuffs").value_or(true);
        m_showToggles = cfg.get<bool>("BuffIndicators.ShowToggles").value_or(true);
        m_showFoodBuffs = cfg.get<bool>("BuffIndicators.ShowFoodBuffs").value_or(true);
        m_showBoosts = cfg.get<bool>("BuffIndicators.ShowBoosts").value_or(true);
        m_showDebuffs = cfg.get<bool>("BuffIndicators.ShowDebuffs").value_or(true);
        m_showPassiveConditions = cfg.get<bool>("BuffIndicators.ShowPassiveConditions").value_or(false);

        auto ignoredConditions = cfg.get("BuffIndicators.IgnoredConditions").value_or("");
        strncpy_s(m_ignoredConditions.data(), m_ignoredConditions.size(),
            ignoredConditions.c_str(), _TRUNCATE);
        rebuildIgnoredConditions();

        m_bar.locked = cfg.get<bool>("BuffIndicators.MainBar.Locked").value_or(false);
        m_bar.vertical = cfg.get<bool>("BuffIndicators.MainBar.Vertical").value_or(false);
        m_bar.rightToLeft = cfg.get<bool>("BuffIndicators.MainBar.RightToLeft").value_or(true);
        m_bar.bottomToTop = cfg.get<bool>("BuffIndicators.MainBar.BottomToTop").value_or(false);
        m_bar.outlineOnHover = cfg.get<bool>("BuffIndicators.MainBar.OutlineOnHover").value_or(false);
        m_pollDirty.store(true, memory_order_release);
        m_bar.mainSlots = clamp(cfg.get<int>("BuffIndicators.MainBar.MainSlots").value_or(8), 1, 24);
        m_bar.iconSize = clamp(cfg.get<float>("BuffIndicators.MainBar.IconSize").value_or(36.0f), minIconSize, maxIconSize);
        m_bar.bgOpacity = clamp(cfg.get<float>("BuffIndicators.MainBar.BgOpacity").value_or(0.35f), 0.0f, 0.9f);
        m_bar.x = cfg.get<float>("BuffIndicators.MainBar.X").value_or(-1.0f);
        m_bar.y = cfg.get<float>("BuffIndicators.MainBar.Y").value_or(-1.0f);
        m_bar.lastBarH = 0.0f;
        m_bar.activeEdge = ResizeEdge::None;
        m_bar.geometryPending = true;
    }

    void BuffIndicators::onConfigSave(Config& cfg) {
        cfg.set<bool>("BuffIndicators.Enabled", m_isEnabled);
        cfg.set<bool>("BuffIndicators.ShowTimerText", m_showTimerText);
        cfg.set<bool>("BuffIndicators.ShowTooltips", m_showTooltips);
        cfg.set<bool>("BuffIndicators.BlinkExpiring", m_blinkExpiring);
        cfg.set<float>("BuffIndicators.BlinkSeconds", m_blinkSeconds);
        cfg.set<bool>("BuffIndicators.ShowRestorationOverhead", m_showRestorationOverhead);
        cfg.set<bool>("BuffIndicators.ShowMusicBuffOverhead", m_showMusicBuffOverhead);
        cfg.set<bool>("BuffIndicators.ShowRainCasterTimer", m_showRainCasterTimer);
        cfg.set<bool>("BuffIndicators.ShowMusicBuffs", m_showMusicBuffs);

        cfg.set<bool>("BuffIndicators.ShowCombatBuffs", m_showCombatBuffs);
        cfg.set<bool>("BuffIndicators.ShowToggles", m_showToggles);
        cfg.set<bool>("BuffIndicators.ShowFoodBuffs", m_showFoodBuffs);
        cfg.set<bool>("BuffIndicators.ShowBoosts", m_showBoosts);
        cfg.set<bool>("BuffIndicators.ShowDebuffs", m_showDebuffs);
        cfg.set<bool>("BuffIndicators.ShowPassiveConditions", m_showPassiveConditions);

        string ignoredConditions{ m_ignoredConditions.data() };
        if (trimCopy(ignoredConditions).empty()) {
            cfg.getKeyValues().erase("BuffIndicators.IgnoredConditions");
        }
        else {
            cfg.set("BuffIndicators.IgnoredConditions", ignoredConditions);
        }

        cfg.set<bool>("BuffIndicators.MainBar.Locked", m_bar.locked);
        cfg.set<bool>("BuffIndicators.MainBar.Vertical", m_bar.vertical);
        cfg.set<bool>("BuffIndicators.MainBar.RightToLeft", m_bar.rightToLeft);
        cfg.set<bool>("BuffIndicators.MainBar.BottomToTop", m_bar.bottomToTop);
        cfg.set<bool>("BuffIndicators.MainBar.OutlineOnHover", m_bar.outlineOnHover);
        cfg.set<int>("BuffIndicators.MainBar.MainSlots", m_bar.mainSlots);
        cfg.set<float>("BuffIndicators.MainBar.IconSize", m_bar.iconSize);
        cfg.set<float>("BuffIndicators.MainBar.BgOpacity", m_bar.bgOpacity);
        cfg.set<float>("BuffIndicators.MainBar.X", m_bar.x);
        cfg.set<float>("BuffIndicators.MainBar.Y", m_bar.y);

        if (m_characterId != 0) {
            snapshotOnlineTimers(m_characterId, Clock::now());
        }
        if (m_timersLoaded) {
            savePersistedTimers();
        }
    }
}

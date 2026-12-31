#include <cstdint>

#include <Windows.h>

#include <imgui.h>

#include <Scan.hpp>

#include "GroundDrawing.hpp"
#include "MenuLocalization.hpp"
#include "Kanan.hpp"
#include "Log.hpp"
#include "ShiftPetAttack.hpp"

using namespace std;

namespace kanan {
    static ShiftPetAttack* g_mod{ nullptr };

    // The character controller's handlers in Pleione, 700.2 x64 (all __fastcall on the controller):
    // - using the loaded skill on a target (this, target);
    // - clicking a character (this, target, flag);
    // - the cursor for what's under the mouse (this, pick), which returns the cursor type;
    // - attacking a target (this, target), whose Shift check sends the pet when one is out.
    //   (0x180099c7e / 0x180097226 / 0x1800c1054 / 0x180095af6)
    constexpr auto useSkillOnPattern =
        "55 41 57 41 56 41 55 41 54 56 57 53 48 81 EC A8 00 00 00 48 8D AC 24 80 00 00 00 48 C7 45 20 FE FF FF FF 48 89 55 18 48 89 C8 4C 8B 2D ? ? ? ? 48 8B 1D ? ? ? ? 48 89 C7 48 89 C1 E8 ? ? ? ? 48 85 C0 0F 84 ? ? ? ? 48 89 C6 48 8B 00 48 89 F1 FF 90 90 00 00 00 48 89 C1 BA FF FF FF FF";
    constexpr auto clickCharacterPattern =
        "55 41 57 41 56 41 55 41 54 56 57 53 48 81 EC E8 00 00 00 48 8D AC 24 80 00 00 00 0F 29 75 50 48 C7 45 48 FE FF FF FF 44 88 45 47 48 89 55 18 48 89 CB E8 ? ? ? ? 48 85 C0 0F 84 ? ? ? ? 48 89 C7 4C 8B 2D ? ? ? ?";
    constexpr auto cursorForPattern =
        "55 41 57 41 56 41 54 56 57 53 48 81 EC B0 00 00 00 48 8D AC 24 80 00 00 00 66 0F 29 7D 20 66 0F 29 75 10 48 C7 45 08 FE FF FF FF 49 89 D7 48 89 CE E8 ? ? ? ? 48 85 C0 74 3B 48 89 C7 48 89 F1 E8 ? ? ? ? 48 89 C1 E8 ? ? ? ? 84 C0 74 2B";
    constexpr auto attackTargetPattern =
        "55 41 57 41 56 56 57 53 48 83 EC 68 48 8D 6C 24 60 48 C7 45 00 FE FF FF FF 48 89 D7 48 89 CE 48 8B 51 18 48 8B 0D ? ? ? ? E8 ? ? ? ? 48 85 C0 0F 84 ? ? ? ? 48 89 C3 48 8B 88 B8 00 00 00 66 BA 03 5A FF 15 ? ? ? ? 84 C0";
    // The controller's character getter (Pleione FUN_18009471e, 16 bytes):
    //   mov rdx,[rcx+0x18] / mov rcx,[world] / jmp World::GetCharacter (0x1801b64e4)
    // 700.2 inlined it into attackTarget's `call 0x1801b64e4`, so it is scanned on its own.
    constexpr auto getCharacterPattern = "48 8B 51 18 48 8B 0D ? ? ? ? E9 ? ? ? ? 55 41 57 41 56 56 57 53";

    // The cursor the game shows for Shift+click on an enemy with a pet out.
    constexpr int petAttackCursor = 0x43;
    // DirectInput's left Shift, the key the game checks.
    constexpr uint8_t leftShift = 0x2A;
    // Where the character keeps its skill manager and its summon master (700.2: 0x90 -> 0xB8, 0x114 -> 0x1C0).
    constexpr uintptr_t characterSkillMgr = 0xB8;
    constexpr uintptr_t characterSummonMaster = 0x1C0;
    // What the mouse is over, and its id, in the cursor's pick.
    constexpr uintptr_t pickType = 0x90;
    constexpr uintptr_t pickId = 0x98;
    constexpr uint32_t pickCharacter = 0x10000;
    constexpr uint32_t pickCharacter2 = 0x10010;
    // Assault already sends the pet on Shift+click; Final Shot uses Shift for itself.
    constexpr uint16_t assault = 20011;
    constexpr uint16_t finalShot = 23030;

    using GetCharacterFn = void*(__fastcall*)(void* controller);
    using AttackTargetFn = void(__fastcall*)(void* controller, uint64_t target);
    using GetCurrentSkillFn = uint16_t(__fastcall*)(void* skillMgr, int alternative);
    using GetPetCharacterFn = uint64_t(__fastcall*)(void* summonMaster);
    using IsHittableEnemyFn = bool(__fastcall*)(void* character, uint64_t target);
    using GetKeyStateFn = bool(__fastcall*)(void* console, uint8_t key);

    static GetCharacterFn g_getCharacter{ nullptr };
    static AttackTargetFn g_attackTarget{ nullptr };
    static GetCurrentSkillFn g_getCurrentSkill{ nullptr };
    static GetPetCharacterFn g_getPetCharacter{ nullptr };
    static IsHittableEnemyFn g_isHittableEnemy{ nullptr };
    static GetKeyStateFn g_getKeyState{ nullptr };
    static void* g_console{ nullptr };

    static bool isReady() {
        return g_getCharacter != nullptr && g_attackTarget != nullptr && g_getCurrentSkill != nullptr &&
            g_getPetCharacter != nullptr && g_isHittableEnemy != nullptr && g_getKeyState != nullptr &&
            g_console != nullptr;
    }

    bool ShiftPetAttack::shouldSendPet(void* controller, uint64_t target) {
        if (g_mod == nullptr || !g_mod->m_isEnabled || !isReady() || controller == nullptr || target == 0) {
            return false;
        }

        __try {
            if (!g_getKeyState(g_console, leftShift)) {
                return false;
            }

            auto character = (uint8_t*)g_getCharacter(controller);

            if (character == nullptr) {
                return false;
            }

            // Only with a skill loaded: without one the game already sends the pet.
            auto skillMgr = *(void**)(character + characterSkillMgr);
            auto skill = skillMgr != nullptr ? g_getCurrentSkill(skillMgr, -1) : 0;

            if (skill == 0 || skill == assault || skill == finalShot) {
                return false;
            }

            auto summonMaster = *(void**)(character + characterSummonMaster);
            auto pet = summonMaster != nullptr ? g_getPetCharacter(summonMaster) : 0;

            if (pet == 0 || pet == target) {
                return false;
            }

            return g_isHittableEnemy(character, target);
        }
        __except (EXCEPTION_EXECUTE_HANDLER) {
            return false;
        }
    }

    // Whether a controller is your character's (your pet has its own, and uses its skills through it).
    static bool isMine(void* controller) {
        if (g_getCharacter == nullptr || controller == nullptr) {
            return false;
        }

        __try {
            auto character = g_getCharacter(controller);

            return character != nullptr && character == ground::localCharacter();
        }
        __except (EXCEPTION_EXECUTE_HANDLER) {
            return false;
        }
    }

    void __fastcall ShiftPetAttack::useSkillOn(void* self, uint64_t target) {
        if (shouldSendPet(self, target)) {
            g_attackTarget(self, target);
            return;
        }

        // What your loaded skill was used on (a character or a spot on the ground), for Effect Areas;
        // not your pet's skills.
        if (isMine(self)) {
            ground::setSkillUse(target);
        }

        auto original = (decltype(useSkillOn)*)g_mod->m_useSkillHook->getOriginal();

        original(self, target);
    }

    void __fastcall ShiftPetAttack::clickCharacter(void* self, uint64_t target, uint8_t flag) {
        if (shouldSendPet(self, target)) {
            g_attackTarget(self, target);
            return;
        }

        auto original = (decltype(clickCharacter)*)g_mod->m_clickHook->getOriginal();

        original(self, target, flag);
    }

    int __fastcall ShiftPetAttack::cursorFor(void* self, void* pick) {
        auto original = (decltype(cursorFor)*)g_mod->m_cursorHook->getOriginal();

        if (pick != nullptr) {
            uint32_t type{};
            uint64_t target{};

            __try {
                type = *(uint32_t*)((uintptr_t)pick + pickType);
                target = *(uint64_t*)((uintptr_t)pick + pickId);
            }
            __except (EXCEPTION_EXECUTE_HANDLER) {
                type = 0;
            }

            auto isCharacter = type == pickCharacter || type == pickCharacter2;

            // Who's under the mouse, for Effect Areas (whether or not this mod is on).
            ground::setHoveredCharacter(isCharacter ? target : 0);

            if (isCharacter && shouldSendPet(self, target)) {
                return petAttackCursor;
            }
        }

        return original(self, pick);
    }

    ShiftPetAttack::ShiftPetAttack()
        : m_isEnabled{ false },
        m_useSkillHook{},
        m_clickHook{},
        m_cursorHook{}
    {
        g_mod = this;

        // 700.2 x64 export mangling (old x86: ...@@QBEG.../@@QBE_K.../@@QAE_N_K...).
        if (auto standard = GetModuleHandleA("Standard.dll")) {
            g_getCurrentSkill = (GetCurrentSkillFn)GetProcAddress(standard,
                "?GetCurrentSkill@ISkillMgr@core@@QEBAGW4ESkillAlternativeType@2@@Z");
            g_getPetCharacter = (GetPetCharacterFn)GetProcAddress(standard, "?GetPetCharacter@ISummonMaster@core@@QEBA_KXZ");
            g_isHittableEnemy = (IsHittableEnemyFn)GetProcAddress(standard, "?IsHittableEnemy@ICharacter@core@@QEAA_N_K@Z");
        }

        if (auto exl = GetModuleHandleA("EXL.dll")) {
            g_getKeyState = (GetKeyStateFn)GetProcAddress(exl, "?GetKeyState@CConsole@esl@@QEAA_NE@Z");
            g_console = (void*)GetProcAddress(exl, "?g_cConsoleBlock@esl@@3PAEA");
        }

        if (auto attack = scan("Pleione.dll", attackTargetPattern)) {
            g_attackTarget = (AttackTargetFn)*attack;
        }

        if (auto getCharacter = scan("Pleione.dll", getCharacterPattern)) {
            g_getCharacter = (GetCharacterFn)*getCharacter;
        }

        if (!isReady()) {
            log("[ShiftPetAttack] Failed to find the game's functions (attack %d, character %d, skill %d, pet %d, hittable %d, key %d, console %d)",
                g_attackTarget != nullptr, g_getCharacter != nullptr, g_getCurrentSkill != nullptr,
                g_getPetCharacter != nullptr, g_isHittableEnemy != nullptr, g_getKeyState != nullptr, g_console != nullptr);
            return;
        }

        if (auto address = scan("Pleione.dll", useSkillOnPattern)) {
            m_useSkillHook = make_unique<FunctionHook>(*address, (uintptr_t)&ShiftPetAttack::useSkillOn);
        }

        if (auto address = scan("Pleione.dll", clickCharacterPattern)) {
            m_clickHook = make_unique<FunctionHook>(*address, (uintptr_t)&ShiftPetAttack::clickCharacter);
        }

        if (auto address = scan("Pleione.dll", cursorForPattern)) {
            m_cursorHook = make_unique<FunctionHook>(*address, (uintptr_t)&ShiftPetAttack::cursorFor);
        }

        log("[ShiftPetAttack] Skill use %s, click %s, cursor %s",
            m_useSkillHook != nullptr && m_useSkillHook->isValid() ? "hooked" : "not hooked",
            m_clickHook != nullptr && m_clickHook->isValid() ? "hooked" : "not hooked",
            m_cursorHook != nullptr && m_cursorHook->isValid() ? "hooked" : "not hooked");

    }

    ShiftPetAttack::~ShiftPetAttack() {
        for (auto hook : { &m_cursorHook, &m_clickHook, &m_useSkillHook }) {
            if (*hook != nullptr) {
                (*hook)->remove();
            }
        }

        g_mod = nullptr;
    }

    void ShiftPetAttack::onPatchUI() {
        auto isHooked = m_useSkillHook != nullptr && m_useSkillHook->isValid() &&
            m_clickHook != nullptr && m_clickHook->isValid();

        if (!isHooked) {
            return;
        }

        drawModToggleCheckbox("Shift-Click Pet Attack", m_isEnabled);
    }

    void ShiftPetAttack::onConfigLoad(const Config& cfg) {
        m_isEnabled = cfg.get<bool>("ShiftPetAttack.Enabled").value_or(false);
    }

    void ShiftPetAttack::onConfigSave(Config& cfg) {
        cfg.set<bool>("ShiftPetAttack.Enabled", m_isEnabled);
    }
}

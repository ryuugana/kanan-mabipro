#include <cstdint>

#include <Windows.h>

#include <imgui.h>

#include <Scan.hpp>

#include "GroundDrawing.hpp"
#include "Kanan.hpp"
#include "Log.hpp"
#include "ShiftPetAttack.hpp"

using namespace std;

namespace kanan {
    static ShiftPetAttack* g_mod{ nullptr };

    // The character controller's handlers in Pleione (all __thiscall on the controller):
    // - using the loaded skill on a target (this, target low, target high);
    // - clicking a character (this, target low, target high, flag);
    // - the cursor for what's under the mouse (this, pick), which returns the cursor type;
    // - attacking a target (this, target), whose Shift check sends the pet when one is out.
    constexpr auto useSkillOnPattern = "6A 2C B8 ? ? ? ? E8 ? ? ? ? 89 4D F0 E8 ? ? ? ? 8B F0 85 F6 0F 84 ? ? ? ? 8B 06 6A FF 8B CE FF 50 60";
    constexpr auto clickCharacterPattern = "6A 58 B8 ? ? ? ? E8 ? ? ? ? 89 4D F0 E8 ? ? ? ? 8B F0 85 F6";
    constexpr auto cursorForPattern = "6A 5C B8 ? ? ? ? E8 ? ? ? ? 8B F9 89 7D E8 E8 ? ? ? ? 8B D8";
    constexpr auto attackTargetPattern =
        "6A 20 B8 ? ? ? ? E8 ? ? ? ? 8B F1 E8 ? ? ? ? 8B D8 85 DB 0F 84 ? ? ? ? 8B 8B 90 00 00 00 68 03 5A 00 00";
    // Where the attack handler calls the controller's character getter.
    constexpr uintptr_t attackTargetGetCharacterCall = 0xE;

    // The cursor the game shows for Shift+click on an enemy with a pet out.
    constexpr int petAttackCursor = 0x43;
    // DirectInput's left Shift, the key the game checks.
    constexpr uint8_t leftShift = 0x2A;
    // Where the character keeps its skill manager and its summon master.
    constexpr uintptr_t characterSkillMgr = 0x90;
    constexpr uintptr_t characterSummonMaster = 0x114;
    // What the mouse is over, and its id, in the cursor's pick.
    constexpr uintptr_t pickType = 0x90;
    constexpr uintptr_t pickId = 0x98;
    constexpr uint32_t pickCharacter = 0x10000;
    constexpr uint32_t pickCharacter2 = 0x10010;
    // Assault already sends the pet on Shift+click; Final Shot uses Shift for itself.
    constexpr uint16_t assault = 20011;
    constexpr uint16_t finalShot = 23030;

    using GetCharacterFn = void*(__thiscall*)(void* controller);
    using AttackTargetFn = void(__thiscall*)(void* controller, uint64_t target);
    using GetCurrentSkillFn = uint16_t(__thiscall*)(void* skillMgr, int alternative);
    using GetPetCharacterFn = uint64_t(__thiscall*)(void* summonMaster);
    using IsHittableEnemyFn = bool(__thiscall*)(void* character, uint64_t target);
    using GetKeyStateFn = bool(__thiscall*)(void* console, uint8_t key);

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

    void __fastcall ShiftPetAttack::useSkillOn(void* self, uintptr_t edx, uint32_t targetLow, uint32_t targetHigh) {
        auto target = ((uint64_t)targetHigh << 32) | targetLow;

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

        original(self, edx, targetLow, targetHigh);
    }

    void __fastcall ShiftPetAttack::clickCharacter(void* self, uintptr_t edx, uint32_t targetLow, uint32_t targetHigh, uint32_t flag) {
        auto target = ((uint64_t)targetHigh << 32) | targetLow;

        if (shouldSendPet(self, target)) {
            g_attackTarget(self, target);
            return;
        }

        auto original = (decltype(clickCharacter)*)g_mod->m_clickHook->getOriginal();

        original(self, edx, targetLow, targetHigh, flag);
    }

    int __fastcall ShiftPetAttack::cursorFor(void* self, uintptr_t edx, uint8_t* pick) {
        auto original = (decltype(cursorFor)*)g_mod->m_cursorHook->getOriginal();

        if (pick != nullptr) {
            uint32_t type{};
            uint64_t target{};

            __try {
                type = *(uint32_t*)(pick + pickType);
                target = *(uint64_t*)(pick + pickId);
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

        return original(self, edx, pick);
    }

    ShiftPetAttack::ShiftPetAttack()
        : m_isEnabled{ false },
        m_useSkillHook{},
        m_clickHook{},
        m_cursorHook{}
    {
        g_mod = this;

        if (auto standard = GetModuleHandleA("Standard.dll")) {
            g_getCurrentSkill = (GetCurrentSkillFn)GetProcAddress(standard,
                "?GetCurrentSkill@ISkillMgr@core@@QBEGW4ESkillAlternativeType@2@@Z");
            g_getPetCharacter = (GetPetCharacterFn)GetProcAddress(standard, "?GetPetCharacter@ISummonMaster@core@@QBE_KXZ");
            g_isHittableEnemy = (IsHittableEnemyFn)GetProcAddress(standard, "?IsHittableEnemy@ICharacter@core@@QAE_N_K@Z");
        }

        if (auto exl = GetModuleHandleA("EXL.dll")) {
            g_getKeyState = (GetKeyStateFn)GetProcAddress(exl, "?GetKeyState@CConsole@esl@@QAE_NE@Z");
            g_console = (void*)GetProcAddress(exl, "?g_cConsoleBlock@esl@@3PAEA");
        }

        if (auto attack = scan("Pleione.dll", attackTargetPattern)) {
            auto call = *attack + attackTargetGetCharacterCall;

            g_attackTarget = (AttackTargetFn)*attack;
            g_getCharacter = (GetCharacterFn)(call + 5 + *(int32_t*)(call + 1));
        }

        if (!isReady()) {
            log("[ShiftPetAttack] Failed to find the game's functions");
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

    void ShiftPetAttack::onUI() {
        auto isHooked = m_useSkillHook != nullptr && m_useSkillHook->isValid() &&
            m_clickHook != nullptr && m_clickHook->isValid();

        if (!isHooked) {
            return;
        }

        if (ImGui::TreeNode("Shift-Click Pet Attack")) {
            // All text here wraps at the window's edge (the grey notes too).
            ImGui::PushTextWrapPos(0.0f);
            ImGui::TextWrapped("Shift+click an enemy to send your pet, even with a skill loaded.");
            ImGui::Spacing();
            ImGui::Checkbox("Enabled##ShiftPetAttack", &m_isEnabled);
            ImGui::TextDisabled("Not with Final Shot (it uses Shift).");

            ImGui::PopTextWrapPos();
            ImGui::TreePop();
        }
    }

    void ShiftPetAttack::onConfigLoad(const Config& cfg) {
        m_isEnabled = cfg.get<bool>("ShiftPetAttack.Enabled").value_or(false);
    }

    void ShiftPetAttack::onConfigSave(Config& cfg) {
        cfg.set<bool>("ShiftPetAttack.Enabled", m_isEnabled);
    }
}

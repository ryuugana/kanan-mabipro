#include <cstring>
#include <memory>

#include <Windows.h>
#include <imgui.h>

#include <FunctionHook.hpp>

#include "Log.hpp"
#include "FarDiceThrow.hpp"

using namespace std;

namespace kanan {
    // 700.2 x64 (Skill.dll): core::CSkillDiceThrowing::GetSkillUsable, export
    //   ?GetSkillUsable@CSkillDiceThrowing@core@@UEBA?AW4ESkillProcessType@2@AEAUSkillContext@2@_KPEAW4ECursorType@@PEAM@Z
    //   VA 0x180117220, 560 bytes.
    // It reads the throw range from the skill's description into xmm6 and uses it for the
    // "target in range" test and for the range handed back in *param_4:
    //   180117280  call qword ptr [rip+..]          ; core::ISkillHandler::GetSkillDesc -> SSkillDesc*
    //   180117286  movss xmm6, dword ptr [rax+0x68] ; the range (606.1: fld dword ptr [eax+44h])
    // The old x86 mod replaced the stack local the range was stored into (+0x5B: fld/push/fstp).
    // On x64 there is no stack local to patch there (the distance stays in xmm6 and the function
    // computes and branches on it), so the hook instead sets the description's range field to our
    // value for the duration of the call. The SSkillDesc is a heap object handed out by
    // CSkillDescMgr::_GetSkillDesc (Standard.dll 0x1801b5324 reads the desc pointer out of a map
    // node), so the field is writable.
    namespace {
        // 700.2 export-table spellings (note the double S: SSkillContext / SSkillDesc).
        constexpr auto getSkillUsableName =
            "?GetSkillUsable@CSkillDiceThrowing@core@@UEBA?AW4ESkillProcessType@2@AEAUSSkillContext@2@_KPEAW4ECursorType@@PEAM@Z";
        constexpr auto getSkillDescName =
            "?GetSkillDesc@ISkillHandler@core@@QEBAPEBUSSkillDesc@2@AEAUSSkillContext@2@@Z";
        // Where the desc's range field is read in GetSkillUsable (entry + 0x66):
        //   F3 0F 10 70 68   movss xmm6, dword ptr [rax+0x68]
        // Whole function prologue, verified 1 hit in the 700.2 Skill.dll at 0x180117220:
        //   55 41 57 41 56 56 57 53 48 81 EC B8 00 00 00 48 8D AC 24 80 00 00 00 44 0F 29 55 20 44 0F 29 4D 10
        //   44 0F 29 45 00 0F 29 7D F0 0F 29 75 E0 48 C7 45 D8 FE FF FF FF 4C 89 CE 4C 89 C3 48 89 D7 4C 8B BD 90 00
        //   00 00 4D 85 C9 74 06 C7 06 00 00 00 00
        constexpr uintptr_t rangeLoadOffset = 0x66;
        constexpr uint8_t rangeLoadBytes[] = { 0xF3, 0x0F, 0x10, 0x70, 0x68 };
        // core::SSkillDesc offset of the throw range (606.1: +0x44).
        constexpr uintptr_t descRangeOffset = 0x68;
        // The range AstralWorld used.
        constexpr float throwRange = 30000.0f;
    }

    using GetSkillUsableFn = int(__fastcall*)(void* self, void* ctx, uint64_t param2, void* cursorType, float* outRange);
    using GetSkillDescFn = const void* (__fastcall*)(void* handler, void* ctx);

    static FarDiceThrow* g_farDiceThrow{ nullptr };
    static float g_diceThrowRange{ throwRange };
    static GetSkillDescFn g_getSkillDesc{ nullptr };

    int __fastcall FarDiceThrow::hookGetSkillUsable(void* self, void* ctx, uint64_t param2, void* cursorType, float* outRange) {
        auto mod = g_farDiceThrow;

        if (mod == nullptr || mod->m_hook == nullptr) {
            return 0;
        }

        auto original = (GetSkillUsableFn)mod->m_hook->getOriginal();

        if (!mod->m_isEnabled || g_getSkillDesc == nullptr || self == nullptr || ctx == nullptr) {
            return original(self, ctx, param2, cursorType, outRange);
        }

        // Point the skill's range field at our distance for the duration of the call. A __try
        // function may not hold objects with destructors, so only plain pointers/floats here.
        uint8_t* desc = nullptr;
        float savedRange = 0.0f;
        bool done = false;

        __try {
            desc = (uint8_t*)g_getSkillDesc(self, ctx);

            if (desc != nullptr) {
                savedRange = *(float*)(desc + descRangeOffset);
                *(float*)(desc + descRangeOffset) = g_diceThrowRange;
                done = true;
            }
        }
        __except (EXCEPTION_EXECUTE_HANDLER) {
            done = false;
        }

        auto result = original(self, ctx, param2, cursorType, outRange);

        if (done) {
            __try {
                *(float*)(desc + descRangeOffset) = savedRange;
            }
            __except (EXCEPTION_EXECUTE_HANDLER) {
            }
        }

        return result;
    }

    FarDiceThrow::FarDiceThrow()
        : PatchMod{ "Far Dice Throw", "" },
        m_isEnabled{ false },
        m_isReady{ false },
        m_isSettled{ false },
        m_hook{}
    {
        log("[FarDiceThrow] Entering constructor...");

        // Skill.dll is loaded by the game some time after Kanan starts, so on some launches the
        // export isn't there yet while the mods are made: onFrame looks again until it is.
        resolve();
        log("[FarDiceThrow] Leaving constructor");
    }

    FarDiceThrow::~FarDiceThrow() {   // NOLINT(misc-override) - Mod has no virtual destructor
        if (g_farDiceThrow == this) {
            g_farDiceThrow = nullptr;
        }
    }

    // Looks the skill class up in Skill.dll (once it's loaded) and hooks its throw range.
    bool FarDiceThrow::resolve() {
        if (m_isReady || m_isSettled) {
            return m_isReady;
        }

        auto skill = GetModuleHandleA("Skill.dll");

        if (skill == nullptr) {
            return false;
        }

        // Skill.dll is loaded: from here on a miss is the game's code having moved.
        m_isSettled = true;

        auto getSkillUsable = (uintptr_t)GetProcAddress(skill, getSkillUsableName);

        if (getSkillUsable == 0) {
            log("[FarDiceThrow] Failed to find core::CSkillDiceThrowing::GetSkillUsable");
            return false;
        }

        auto site = getSkillUsable + rangeLoadOffset;

        if (memcmp((const void*)site, rangeLoadBytes, sizeof(rangeLoadBytes)) != 0) {
            log("[FarDiceThrow] The dice throw code at %p isn't the one expected", (void*)getSkillUsable);
            return false;
        }

        // The skill description (and its range field) comes through Standard.dll's export.
        auto standard = GetModuleHandleA("Standard.dll");

        if (standard != nullptr) {
            g_getSkillDesc = (GetSkillDescFn)GetProcAddress(standard, getSkillDescName);
        }

        if (g_getSkillDesc == nullptr) {
            log("[FarDiceThrow] Failed to find core::ISkillHandler::GetSkillDesc");
            return false;
        }

        g_farDiceThrow = this;
        m_hook = make_unique<FunctionHook>(getSkillUsable, (uintptr_t)&FarDiceThrow::hookGetSkillUsable);

        if (!m_hook->isValid()) {
            log("[FarDiceThrow] Failed to hook the dice throw code at %p", (void*)getSkillUsable);
            m_hook.reset();
            g_farDiceThrow = nullptr;
            return false;
        }

        m_isReady = true;

        log("[FarDiceThrow] Found the dice throw range at %p", (void*)getSkillUsable);

        // Enabled in the config before Skill.dll was there: the hook is already in, make sure
        // the state is applied (apply only logs; the hook reads m_isEnabled).
        if (m_isEnabled) {
            apply();
        }

        return true;
    }

    void FarDiceThrow::onFrame() {
        if (!m_isReady && !m_isSettled) {
            resolve();
        }
    }

    void FarDiceThrow::apply() {
        if (!m_isReady) {
            return;
        }

        log("[FarDiceThrow] Toggling %s", m_isEnabled ? "on" : "off");
    }

    void FarDiceThrow::onPatchUI() {
        if (!m_isReady) {
            return;
        }

        if (ImGui::Checkbox("Far Dice Throw", &m_isEnabled)) {
            apply();
        }

        if (ImGui::IsItemHovered()) {
            ImGui::SetTooltip("Lets you throw dice at a spot much farther away.");
        }
    }

    void FarDiceThrow::onConfigLoad(const Config& cfg) {
        m_isEnabled = cfg.get<bool>("FarDiceThrow.Enabled").value_or(false);

        if (m_isEnabled) {
            apply();
        }
    }

    void FarDiceThrow::onConfigSave(Config& cfg) {
        cfg.set<bool>("FarDiceThrow.Enabled", m_isEnabled);
    }
}

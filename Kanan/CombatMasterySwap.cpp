#include <imgui.h>

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>

#include <Windows.h>

#include <FunctionHook.hpp>
#include <Scan.hpp>

#include "Log.hpp"
#include "CombatMasterySwap.hpp"

using namespace std;

namespace kanan {
    // 700.2 x64 port of the x86 mid-function hook version.
    //
    // Old (606.1, x86) hooks and their 700.2 equivalents:
    //   attack  "push 7D00h"   Pleione 638628A7 (FUN_638627F2)  -> Pleione FUN_180097B6E entry
    //   cancel  "push 6989h"   Pleione 63932609                -> arm of Pleione FUN_1801E7750
    //   complete "push 6987h"  Standard Complete 1010B73D       -> Standard export Complete
    //   use     "push 6986h"   Pleione 6393246D                -> arm of Pleione FUN_1801E7750
    //   prepare "push 6982h"   Pleione 639321F4                -> arm of Pleione FUN_1801E7750
    // In 700.2 the opcodes are `mov edx,<op>` (5 bytes) in the middle of functions, and the old
    // naked-asm jmp hooks can't be written on x64 without asm. Instead:
    //   - the attack builder and the skill message dispatcher are hooked at their function entries
    //     with FunctionHook (MinHook);
    //   - the skill messages are identified with Mint's exported CMessage::GetMessageClass, and the
    //     skill id is read with the CMessage copy ctor + ReadU16 exports;
    //   - the swapped attack is a skill prepare message built with the Mint CMessage exports and sent
    //     through the same session vtable slot (param_1->vtable[0x138]) the original uses.
    //
    // Mint.dll exports (x64 mangled names):
    static constexpr auto kMessageCtorName = "??0CMessage@mint@@QEAA@K_K@Z";          // (ulong op, uint64 id)
    static constexpr auto kMessageWriteU16Name = "?WriteU16@CMessage@mint@@QEAAAEAV12@G@Z";
    static constexpr auto kMessageReadU16Name = "?ReadU16@CMessage@mint@@QEAAGXZ";
    static constexpr auto kMessageGetClassName = "?GetMessageClass@CMessage@mint@@QEBAKXZ";
    static constexpr auto kMessageCopyCtorName = "??0CMessage@mint@@QEAA@AEBV01@@Z";
    static constexpr auto kMessageDtorName = "??1CMessage@mint@@UEAA@XZ";
    static constexpr auto kGetObjectIdName = "?GetObjectId@CObject@mint@@QEBA_KXZ";
    // Standard.dll exports:
    static constexpr auto kSkillCompleteName = "?Complete@ISkillMgr@core@@UEAA_NGVCMessage@mint@@@Z";
    static constexpr auto kConditionIsInName = "?IsIn@IConditionMgr@core@@QEBA_NW4ECharacterCondition@@@Z";

    // Message opcodes.
    static constexpr uint32_t kOpSkillPrepare = 0x6982;
    static constexpr uint32_t kOpSkillUse = 0x6986;
    static constexpr uint32_t kOpSkillComplete = 0x6987;
    static constexpr uint32_t kOpSkillCancel = 0x6989;
    // Attack messages from pets keep their attacker id high dword at 0x00100100.
    static constexpr uint64_t kPetIdHigh = 0x00100100ULL;
    // Skill id of Charge: leaves the next attack alone.
    static constexpr uint16_t kSkillIdCharge = 0x4E2B;
    // IConditionMgr condition the original attack builder checks before building the message
    // (`IsIn(*(IConditionMgr**)(local + 0xE0), 0x65)` in FUN_180097B6E).
    static constexpr int kConditionBlockAttack = 0x65;
    static constexpr uintptr_t kCharConditionMgrOffset = 0xE0; // CCharacter::conditionMgr (still +0xE0 in 700.2)
    // Session vtable slot the attack builder uses to send a CMessage (was common to both builds).
    static constexpr size_t kSessionSendVtableSlot = 0x138;

    // Pleione.dll 0x180097B6E, 1326 bytes (old 606.1 FUN_638627F2, 1281 bytes): the combat attack
    // message builder. Entry, unique in Pleione.dll:
    //   ... call 18009471E (local player getter); test rax,rax; je ...
    // The old 7D00 push site is at +0x173 (180097CE1: BA 00 7D 00 00).
    static constexpr auto combatAttackPattern =
        "55 41 57 41 56 41 55 41 54 56 57 53 48 81 EC C8 00 00 00 48 8D AC 24 80 00 00 00 48 C7 45 40 FE FF FF FF 45 89 CE 4D 89 C7 48 89 D7 48 89 CB E8 ? ? ? ? 48 85 C0 0F 84 ? ? ? ?";
    // `call FUN_18009471E` (local player getter) inside FUN_180097B6E: E8 rel32 at entry+0x2F.
    static constexpr uintptr_t kLocalPlayerCallRel32Offset = 0x30;
    static constexpr uintptr_t kLocalPlayerCallNextOffset = 0x34;

    // Pleione.dll 0x1801E7750, 5610 bytes: skill message dispatcher
    // (ISkillMgr* this, CMessage* message), switch on message.GetMessageClass(). Entry, unique.
    static constexpr auto skillMessagePattern =
        "55 41 57 41 56 56 57 53 48 81 EC D8 02 00 00 48 8D AC 24 80 00 00 00 0F 29 BD 40 02 00 00 0F 29 B5 30 02 00 00";

    using CombatAttackFn = void(*)(void* session, uint64_t targetId, void* param3, uint8_t param4);
    using SkillMessageFn = uint64_t(*)(void* skillMgr, void* message);
    using SkillCompleteFn = bool(*)(void* skillMgr, uint16_t skillId, void* message);
    using CMessageCtorFn = void(*)(void* self, uint32_t op, uint64_t id);
    using CMessageWriteU16Fn = void*(*)(void* self, uint16_t value);
    using CMessageReadU16Fn = uint16_t(*)(void* self);
    using CMessageGetClassFn = uint32_t(*)(const void* self);
    using CMessageCopyCtorFn = void(*)(void* self, const void* other);
    using CMessageDtorFn = void(*)(void* self);
    using GetObjectIdFn = uint64_t(*)(void* self);
    using ConditionIsInFn = bool(*)(void* condMgr, int condition);
    using LocalPlayerFn = void*(*)();

    // Mint / Standard functions.
    static CMessageCtorFn g_messageCtor{ nullptr };
    static CMessageWriteU16Fn g_messageWriteU16{ nullptr };
    static CMessageReadU16Fn g_messageReadU16{ nullptr };
    static CMessageGetClassFn g_messageGetClass{ nullptr };
    static CMessageCopyCtorFn g_messageCopyCtor{ nullptr };
    static CMessageDtorFn g_messageDtor{ nullptr };
    static GetObjectIdFn g_getObjectId{ nullptr };
    static SkillCompleteFn g_skillComplete{ nullptr };
    static ConditionIsInFn g_conditionIsIn{ nullptr };

    // Hooked functions (Pleione).
    static LocalPlayerFn g_localPlayer{ nullptr };

    // Where the hooks are.
    static unique_ptr<FunctionHook> g_attackHook;
    static unique_ptr<FunctionHook> g_skillMessageHook;
    static unique_ptr<FunctionHook> g_completeHook;

    // State shared with the hooks.
    static bool g_enabled{ false };    // the mod is on (enabled and a skill id is set)
    static bool g_isSkillOn{ false };  // a skill is loaded (prepared) right now
    static bool g_isCharge{ false };   // the last skill used was Charge
    static uint16_t g_swapSkillID{ 0 };

    // Replaces the combat attack the game builds in FUN_180097B6E. If no skill is loaded, builds a
    // skill prepare message (0x6982) with the chosen skill id in place of the target id and sends it
    // the way the original does.
    static void hookedCombatAttack(void* session, uint64_t targetId, void* param3, uint8_t param4) {
        auto orig = (CombatAttackFn)(g_attackHook != nullptr ? g_attackHook->getOriginal() : (uintptr_t)0);

        if (orig == nullptr) {
            return;
        }

        if (!g_enabled || g_swapSkillID == 0 || g_localPlayer == nullptr || g_getObjectId == nullptr ||
            g_messageCtor == nullptr || g_messageWriteU16 == nullptr || g_messageCopyCtor == nullptr ||
            g_messageDtor == nullptr) {
            orig(session, targetId, param3, param4);
            return;
        }

        auto local = g_localPlayer();

        if (local == nullptr) {
            orig(session, targetId, param3, param4);
            return;
        }

        auto attackerId = g_getObjectId(local);

        // Pets keep attacking normally.
        if ((attackerId >> 32) == kPetIdHigh) {
            orig(session, targetId, param3, param4);
            return;
        }

        // A skill is already loaded (or Charge was the last skill): normal attack, consume Charge.
        if (g_isSkillOn || g_isCharge) {
            g_isCharge = false;
            orig(session, targetId, param3, param4);
            return;
        }

        // Attacking yourself is the other branch of the original (0x480 message): leave it to it.
        if (attackerId == targetId) {
            orig(session, targetId, param3, param4);
            return;
        }

        // The original does not build the attack message while this condition is set.
        if (g_conditionIsIn != nullptr &&
            g_conditionIsIn(*(void**)(reinterpret_cast<char*>(local) + kCharConditionMgrOffset), kConditionBlockAttack)) {
            orig(session, targetId, param3, param4);
            return;
        }

        // Skill prepare message for the chosen skill, sent like the original sends its message.
        // (CMessage is 24 bytes: 0x20-byte aligned buffers.)
        alignas(16) unsigned char message[0x20]{};
        alignas(16) unsigned char copy[0x20]{};

        g_messageCtor(message, kOpSkillPrepare, attackerId);
        g_messageWriteU16(message, g_swapSkillID);
        g_messageCopyCtor(copy, message);

        if (session != nullptr) {
            auto vtable = *reinterpret_cast<void***>(session);

            if (vtable != nullptr) {
                auto send = reinterpret_cast<void(*)(void*, void*)>(vtable[kSessionSendVtableSlot / sizeof(void*)]);

                if (send != nullptr) {
                    send(session, copy);
                }
            }
        }

        g_messageDtor(copy);
        g_messageDtor(message);

        // Note: the rest of the original (skill-use bookkeeping, weapon checks) is not run for the
        // swapped message; the old x86 hook skipped only the target-id write.
    }

    // Reads the skill id (first U16 field) of a received skill message.
    static uint16_t readMessageU16(const void* message) {
        if (message == nullptr || g_messageCopyCtor == nullptr || g_messageReadU16 == nullptr || g_messageDtor == nullptr) {
            return 0;
        }

        alignas(16) unsigned char copy[0x20]{};
        g_messageCopyCtor(copy, message);
        auto value = g_messageReadU16(copy);
        g_messageDtor(copy);
        return value;
    }

    // Hooked skill message dispatcher: the old cancel (6989), use (6986) and prepare (6982) arms.
    static uint64_t hookedSkillMessage(void* skillMgr, void* message) {
        auto orig = (SkillMessageFn)(g_skillMessageHook != nullptr ? g_skillMessageHook->getOriginal() : (uintptr_t)0);

        if (message != nullptr && g_messageGetClass != nullptr) {
            auto op = g_messageGetClass(message);

            if (op == kOpSkillPrepare) {
                g_isSkillOn = true;
            }
            else if (op == kOpSkillCancel || op == kOpSkillComplete) {
                g_isSkillOn = false;
            }
            else if (op == kOpSkillUse) {
                g_isSkillOn = false;

                if (readMessageU16(message) == kSkillIdCharge) {
                    g_isCharge = true;
                }
            }
        }

        return orig != nullptr ? orig(skillMgr, message) : 0;
    }

    // Hooked core::ISkillMgr::Complete (outgoing 0x6987): a skill completed, nothing is loaded.
    // x64: this = rcx, skillId = dx, CMessage (by value, non-trivial) = pointer in r8.
    static bool hookedSkillComplete(void* skillMgr, uint16_t skillId, void* message) {
        auto orig = (SkillCompleteFn)(g_completeHook != nullptr ? g_completeHook->getOriginal() : (uintptr_t)0);

        g_isSkillOn = false;

        return orig != nullptr ? orig(skillMgr, skillId, message) : false;
    }

    CombatMasterySwap::CombatMasterySwap()
        : m_isFound{ false },
        m_isEnabled{ false },
        m_skillID{ 0 }
    {
        log("[CombatMasterySwap] Entering constructor...");

        auto mint = GetModuleHandleA("Mint.dll");
        auto standard = GetModuleHandleA("Standard.dll");

        if (mint != nullptr) {
            g_messageCtor = (CMessageCtorFn)GetProcAddress(mint, kMessageCtorName);
            g_messageWriteU16 = (CMessageWriteU16Fn)GetProcAddress(mint, kMessageWriteU16Name);
            g_messageReadU16 = (CMessageReadU16Fn)GetProcAddress(mint, kMessageReadU16Name);
            g_messageGetClass = (CMessageGetClassFn)GetProcAddress(mint, kMessageGetClassName);
            g_messageCopyCtor = (CMessageCopyCtorFn)GetProcAddress(mint, kMessageCopyCtorName);
            g_messageDtor = (CMessageDtorFn)GetProcAddress(mint, kMessageDtorName);
            g_getObjectId = (GetObjectIdFn)GetProcAddress(mint, kGetObjectIdName);
        }

        if (standard != nullptr) {
            g_skillComplete = (SkillCompleteFn)GetProcAddress(standard, kSkillCompleteName);
            g_conditionIsIn = (ConditionIsInFn)GetProcAddress(standard, kConditionIsInName);
        }

        auto attack = scan("Pleione.dll", combatAttackPattern);
        auto skillMsg = scan("Pleione.dll", skillMessagePattern);

        if (g_messageCtor == nullptr || g_messageWriteU16 == nullptr || g_messageReadU16 == nullptr ||
            g_messageGetClass == nullptr || g_messageCopyCtor == nullptr || g_messageDtor == nullptr ||
            g_getObjectId == nullptr || !attack || !skillMsg) {
            log("[CombatMasterySwap] Failed to find everything needed (message ctor %d, writeU16 %d, readU16 %d, getClass %d, copyCtor %d, dtor %d, getObjectId %d, attack %d, skillMsg %d)",
                g_messageCtor != nullptr, g_messageWriteU16 != nullptr, g_messageReadU16 != nullptr,
                g_messageGetClass != nullptr, g_messageCopyCtor != nullptr, g_messageDtor != nullptr,
                g_getObjectId != nullptr, (bool)attack, (bool)skillMsg);
            log("[CombatMasterySwap] Leaving constructor");
            return;
        }

        // The local player getter is the `call rel32` inside the attack builder (entry+0x2F).
        int32_t rel{};
        memcpy(&rel, reinterpret_cast<const void*>(*attack + kLocalPlayerCallRel32Offset), sizeof(rel));
        g_localPlayer = (LocalPlayerFn)(*attack + kLocalPlayerCallNextOffset + (ptrdiff_t)rel);

        g_attackHook = make_unique<FunctionHook>(*attack, (uintptr_t)&hookedCombatAttack);
        g_skillMessageHook = make_unique<FunctionHook>(*skillMsg, (uintptr_t)&hookedSkillMessage);

        if (g_skillComplete != nullptr) {
            g_completeHook = make_unique<FunctionHook>((uintptr_t)g_skillComplete, (uintptr_t)&hookedSkillComplete);

            if (!g_completeHook->isValid()) {
                log("[CombatMasterySwap] Failed to hook Standard Complete; skill completion will not clear the loaded skill.");
                g_completeHook.reset();
            }
        }
        else {
            log("[CombatMasterySwap] Standard Complete export not found; skill completion will not clear the loaded skill.");
        }

        if (!g_attackHook->isValid() || !g_skillMessageHook->isValid()) {
            log("[CombatMasterySwap] Failed to hook (attack %d, skillMsg %d)", g_attackHook->isValid(), g_skillMessageHook->isValid());
            g_attackHook.reset();
            g_skillMessageHook.reset();
            log("[CombatMasterySwap] Leaving constructor");
            return;
        }

        m_isFound = true;

        log("[CombatMasterySwap] Found attack %p, skillMsg %p, complete %p",
            (void*)*attack, (void*)*skillMsg, (void*)g_skillComplete);
        log("[CombatMasterySwap] Leaving constructor");
    }

    void CombatMasterySwap::onUI() {
        if (!m_isFound) {
            return;
        }

        if (ImGui::TreeNode("Combat Mastery Swap")) {
            ImGui::TextWrapped("When you attack with no skill loaded, loads the skill below instead "
                "(for example 20002 for Smash). Once it is loaded, your next attack uses it.");
            ImGui::Spacing();

            if (ImGui::Checkbox("Enable Combat Mastery Swap", &m_isEnabled)) {
                apply();
            }
            if (ImGui::InputInt("Skill ID", &m_skillID)) {
                if (m_skillID < 0) {
                    m_skillID = 0;
                }
                else if (m_skillID > 0xFFFF) {
                    m_skillID = 0xFFFF;
                }

                g_swapSkillID = (uint16_t)m_skillID;
                apply();
            }
            ImGui::TreePop();
        }
    }

    void CombatMasterySwap::onConfigLoad(const Config& cfg) {
        m_isEnabled = cfg.get<bool>("CombatMasterySwap.Enabled").value_or(false);
        m_skillID = cfg.get<int>("CombatMasterySwap.SkillID").value_or(0);

        if (m_skillID < 0 || m_skillID > 0xFFFF) {
            m_skillID = 0;
        }

        g_swapSkillID = (uint16_t)m_skillID;

        if (m_isEnabled) {
            apply();
        }
    }

    void CombatMasterySwap::onConfigSave(Config& cfg) {
        cfg.set<bool>("CombatMasterySwap.Enabled", m_isEnabled);
        cfg.set<int>("CombatMasterySwap.SkillID", m_skillID);
    }

    void CombatMasterySwap::apply() {
        if (!m_isFound) {
            return;
        }

        // Like AstralWorld: on only with a skill id, and the tracked state starts fresh.
        auto on = m_isEnabled && m_skillID != 0;

        g_enabled = on;
        g_swapSkillID = (uint16_t)m_skillID;
        g_isSkillOn = false;
        g_isCharge = false;

        log("[CombatMasterySwap] Toggling %s (skill %d)", on ? "on" : "off", m_skillID);
    }
}

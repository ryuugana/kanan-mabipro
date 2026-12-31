#include <cwchar>

#include <imgui.h>

#include <Scan.hpp>

#include "Log.hpp"
#include "ShowCombatPower.hpp"

namespace kanan {
    //
    // How the game builds the text above a character's name (Pleione.dll):
    //
    //   Name tag builder:   IsNPC(character)? -> JZ skip  -> CALL buildRankPrefix
    //   buildRankPrefix:    JZ    (not an NPC)            -> plain name
    //                       JNZ   (IsNamedNPC)            -> plain name
    //                       JZ    (this == local)         -> plain name
    //                       JZ    (no summonSlave)        -> plain name
    //                       JZ    (my pet)                -> plain name
    //                       CStringT prefix;  switch (GetTargetCombatPower) {
    //                           WEAKEST/WEAK/STRONG/AWFUL/BOSS: PUSH L"<mini>...</mini>"; prefix = that
    //                           default (same level):           no prefix }
    //                       name = prefix + GetDisplayName()
    //
    // Like AstralWorld, we let every character through, send "no rank" cases to combatPowerNoRank and
    // replace "prefix = <rank text>" with combatPowerText, which appends the numbers.
    //

    static wchar_t g_emptyPrefix[1]{ L"" };
    static wchar_t g_nameBuffer[256]{};

    static uintptr_t g_cstringConstruct{ 0 };  // esl::CStringT<wchar_t>::CStringT(void)
    static uintptr_t g_cstringAssign{ 0 };     // esl::CStringT<wchar_t>::operator=(wchar_t const*)
    static uintptr_t g_getCombatPower{ 0 };    // core::IParameterBase2::GetCombatPower() const -> float
    static uintptr_t g_getLifeMax{ 0 };        // core::IParameterBase2::GetLifeMax() -> float
    static uintptr_t g_returnAddress{ 0 };     // back into buildRankPrefix, after "prefix = <rank text>"

    // What the text shows; read by formatCombatPower.
    static bool g_isCombatPowerShown{ false };
    static bool g_isMaxHPShown{ false };

    static void __stdcall formatCombatPower(wchar_t* buffer, double maxHP, double combatPower, void* parameters,
        const wchar_t* prefix)
    {
        // Same text as AstralWorld. An empty prefix means the game shows no rank (same level, players, named NPCs).
        bool noRank = prefix == nullptr || prefix[0] == L'\0';

        if (g_isCombatPowerShown && g_isMaxHPShown) {
            if (noRank) {
                swprintf_s(buffer, 256, L"<mini>EVEN</mini> %.2f\n<mini>MaxHP</mini> %.2f\n<mini>NAME</mini> ", combatPower, maxHP);
            }
            else {
                swprintf_s(buffer, 256, L"%s%.2f\n<mini>MaxHP</mini> %.2f\n<mini>NAME</mini> ", prefix, combatPower, maxHP);
            }
        }
        else if (g_isCombatPowerShown) {
            if (noRank) {
                swprintf_s(buffer, 256, L"<mini>EVEN</mini> %.2f ", combatPower);
            }
            else {
                swprintf_s(buffer, 256, L"%s%.2f ", prefix, combatPower);
            }
        }
        else {
            swprintf_s(buffer, 256, L"<mini>MaxHP</mini> %.2f ", maxHP);
        }
    }

    // Entered in place of "prefix = <rank text>". The rank text (or an empty string) is on the stack
    // and is consumed by formatCombatPower. ECX = the target character, [EBP-10h] = the prefix CStringT.
    __declspec(naked) static void combatPowerTextCommon() {
        __asm {
            mov     eax, [ecx]
            call    dword ptr [eax + 34h]       // character's parameters (606.1: slot moved 0x4C -> 0x34)
            push    eax                         // parameters, kept for GetLifeMax
            mov     ecx, eax
            call    g_getCombatPower
            mov     ecx, [esp]                  // parameters
            sub     esp, 8
            fstp    qword ptr [esp]             // combatPower
            call    g_getLifeMax
            sub     esp, 8
            fstp    qword ptr [esp]             // maxHP
            push    offset g_nameBuffer
            call    formatCombatPower           // (buffer, maxHP, combatPower, parameters, prefix), cleans its arguments

            push    offset g_nameBuffer
            lea     ecx, [ebp - 10h]
            call    g_cstringAssign             // prefix = our text
            jmp     g_returnAddress
        }
    }

    // Legacy layout: target character in EDI.
    __declspec(naked) static void combatPowerTextEdi() {
        __asm {
            mov     ecx, edi
            jmp     combatPowerTextCommon
        }
    }

    // Rebuilt client layout: target character in ESI.
    __declspec(naked) static void combatPowerTextEsi() {
        __asm {
            mov     ecx, esi
            jmp     combatPowerTextCommon
        }
    }

    // Entered for characters the game shows without a rank. Sets up the prefix CStringT the way the
    // game does, then continues with an empty rank text.
    __declspec(naked) static void combatPowerNoRankEdi() {
        __asm {
            lea     ecx, [ebp - 10h]
            call    g_cstringConstruct
            AND     dword ptr [ebp - 4], 0
            push    offset g_emptyPrefix
            jmp     combatPowerTextEdi
        }
    }

    __declspec(naked) static void combatPowerNoRankEsi() {
        __asm {
            lea     ecx, [ebp - 10h]
            call    g_cstringConstruct
            AND     dword ptr [ebp - 4], 0
            push    offset g_emptyPrefix
            jmp     combatPowerTextEsi
        }
    }

    static uintptr_t callTarget(uintptr_t call) {
        return call + 5 + *(int32_t*)(call + 1);
    }

    static uintptr_t iatCallTarget(uintptr_t call) {
        if (*(uint16_t*)call != 0x15FF) {
            return 0;
        }

        return **(uintptr_t**)(call + 2);
    }

    static void addRel32(std::vector<int16_t>& bytes, uintptr_t nextInstruction, uintptr_t target) {
        auto rel = (uint32_t)(target - nextInstruction);

        for (int i = 0; i < 4; ++i) {
            bytes.push_back((int16_t)((rel >> (i * 8)) & 0xFF));
        }
    }

    ShowCombatPower::ShowCombatPower()
        : PatchMod{ "Show Combat Power", "" },
        m_showCombatPower{ false },
        m_showMaxHP{ false },
        m_isApplied{ false },
        m_isReady{ false },
        m_patches{}
    {
        auto esl = GetModuleHandleA("ESL.dll");
        auto standard = GetModuleHandleA("Standard.dll");

        g_cstringConstruct = (uintptr_t)GetProcAddress(esl, "??0?$CStringT@_WVunicode_string_trait@esl@@Vunicode_string_implement@2@@esl@@QAE@XZ");
        g_cstringAssign = (uintptr_t)GetProcAddress(esl, "??4?$CStringT@_WVunicode_string_trait@esl@@Vunicode_string_implement@2@@esl@@QAEAAV01@PB_W@Z");
        g_getCombatPower = (uintptr_t)GetProcAddress(standard, "?GetCombatPower@IParameterBase2@core@@QBEMXZ");
        g_getLifeMax = (uintptr_t)GetProcAddress(standard, "?GetLifeMax@IParameterBase2@core@@QAEMXZ");

        if (g_cstringConstruct == 0 || g_cstringAssign == 0 || g_getCombatPower == 0 || g_getLifeMax == 0) {
            log("[ShowCombatPower] Failed to find the game functions it needs.");
            return;
        }

        // Name tag builder: TEST AL, AL / JZ (skip if not an NPC) / LEA EAX, [EBP+8] / PUSH EAX / CALL buildRankPrefix
        auto caller = scan("Pleione.dll", "84 C0 74 ? 8D 45 ? 50 E8 ? ? ? ? 8B 16 83 65 ? 00 50 8B CE FF 52 ?");

        // DEC EAX / JNZ (no rank) / PUSH L"<mini>BOSS </mini>" / JMP / PUSH L"<mini>AWFUL </mini>" / JMP / ... x5 ranks
        auto rank = scan("Pleione.dll", "48 75 ? 68 ? ? ? ? EB ? 68 ? ? ? ? EB ? 68 ? ? ? ? EB ? 68 ? ? ? ? EB ? 68 ? ? ? ? 8D 4D ? FF 15");

        // Rebuilt client layout (target in ESI): 3 checks (!IsNPC, IsNamedNPC, vtable self/own pet slot -
        // FF 90 imm32, +0x208 on 605.0 and +0x1E0 on 606.1, so the slot is wildcarded)
        // followed by LEA ECX, [EBP-10h] / CALL [CStringT::CStringT()].
        auto checksEsi = scan("Pleione.dll",
            "0F 84 ? ? ? ? 8B CE FF 15 ? ? ? ? 84 C0 0F 85 ? ? ? ? "
            "8B 06 8B CE FF 90 ? ? ? ? 84 C0 0F 85 ? ? ? ? "
            "8D 4D ? FF 15");
        auto textEsi = scan("Pleione.dll", "68 ? ? ? ? 8D 4D ? FF 15 ? ? ? ? 6A 01 6A 01 8D 45 ? 50 8B CE FF 15 ? ? ? ?");

        // Legacy layout (target in EDI): 5 checks (!IsNPC, IsNamedNPC, self, no summonSlave, my pet).
        auto checksEdi = checksEsi ? std::optional<uintptr_t>{} : scan("Pleione.dll",
            "0F 84 ? ? ? ? 8B CF FF 15 ? ? ? ? 84 C0 0F 85 ? ? ? ? "
            "8B 35 ? ? ? ? 8B CB FF D6 8B CF 89 45 E4 89 55 E8 FF D6 39 45 E4 75 09 39 55 E8 0F 84 ? ? ? ? "
            "8B 8F 18 01 00 00 85 C9 0F 84 ? ? ? ? FF 15 ? ? ? ? "
            "8B CB 89 45 E4 89 55 E8 FF D6 3B 45 E4 75 09 3B 55 E8 0F 84 ? ? ? ? "
            "8D 4D F0 FF 15");
        auto textEdi = textEsi ? std::optional<uintptr_t>{} : scan("Pleione.dll",
            "68 ? ? ? ? 8D 4D F0 FF 15 ? ? ? ? 6A 01 6A 01 8D 45 EC 50 8B CF");

        const bool useEsi = checksEsi.has_value() && textEsi.has_value();
        auto checks = useEsi ? checksEsi : checksEdi;
        auto text = useEsi ? textEsi : textEdi;

        if (!caller || !checks || !rank || !text) {
            log("[ShowCombatPower] Failed to find the name tag code (%p %p %p %p).",
                caller.value_or(0), checks.value_or(0), rank.value_or(0), text.value_or(0));
            return;
        }

        auto checksAddress = *checks;
        auto rankAddress = *rank + 1;       // JNZ +2Ah
        auto textAddress = *text + 5;       // LEA ECX, [EBP-10h] / CALL [operator=]

        // Make sure all four places belong to the same function and use the functions we resolved.
        auto buildRankPrefix = callTarget(*caller + 8);
        const uintptr_t ctorCallOff = useEsi ? 0x2B : 0x67;
        bool isSane = checksAddress - buildRankPrefix == 0x31 &&
            rankAddress > checksAddress && rankAddress - checksAddress < 0xB0 &&
            textAddress > rankAddress && textAddress - rankAddress < 0x40 &&
            iatCallTarget(checksAddress + ctorCallOff) == g_cstringConstruct &&
            iatCallTarget(textAddress + 3) == g_cstringAssign;

        // Reuse the JNZ at checksAddress+10h (IsNamedNPC -> combatPowerNoRank) as the trampoline for
        // rankAddress (JNZ when same level, where ZF=0 is still set).
        auto rel8 = (intptr_t)(checksAddress + 0x10) - (intptr_t)(rankAddress + 2);

        if (!isSane || rel8 < -128 || rel8 > 127) {
            log("[ShowCombatPower] Name tag code is not laid out as expected, not patching.");
            return;
        }

        log("[ShowCombatPower] Found name tag code (%s layout) at %p, %p, %p, %p",
            useEsi ? "ESI" : "EDI", *caller, checksAddress, rankAddress, textAddress);

        const uintptr_t noRankTarget = useEsi ? (uintptr_t)&combatPowerNoRankEsi : (uintptr_t)&combatPowerNoRankEdi;
        const uintptr_t textTarget = useEsi ? (uintptr_t)&combatPowerTextEsi : (uintptr_t)&combatPowerTextEdi;

        g_returnAddress = textAddress + 9;

        Patch p{};

        // Name tag builder: build the rank prefix for every character, not just NPCs.
        p.address = *caller + 2;
        p.bytes = { 0x90, 0x90 };
        m_patches.emplace_back(p);

        // Don't bail out for non-NPCs (players).
        p.address = checksAddress;
        p.bytes = { 0x90, 0x90, 0x90, 0x90, 0x90, 0x90 };
        m_patches.emplace_back(p);

        // Named NPCs: JNZ combatPowerNoRank instead of the plain name (also reused by rankAddress below).
        p.address = checksAddress + 0x10;
        p.bytes = { 0x0F, 0x85 };
        addRel32(p.bytes, checksAddress + 0x16, noRankTarget);
        m_patches.emplace_back(p);

        if (useEsi) {
            // Self / own pet (vtable[+0x208] != 0): JNZ combatPowerNoRank instead of the plain name.
            p.address = checksAddress + 0x22;
            p.bytes = { 0x0F, 0x85 };
            addRel32(p.bytes, checksAddress + 0x28, noRankTarget);
            m_patches.emplace_back(p);
        }
        else {
            // Local character (self): JZ combatPowerNoRank instead of the plain name.
            p.address = checksAddress + 0x32;
            p.bytes = { 0x0F, 0x84 };
            addRel32(p.bytes, checksAddress + 0x38, noRankTarget);
            m_patches.emplace_back(p);

            // No summonSlave ([edi+118h] == 0): skip the GetMaster check straight to CStringT() at +64h.
            p.address = checksAddress + 0x40;
            p.bytes = { 0x74, 0x22, 0x90, 0x90, 0x90, 0x90 };
            m_patches.emplace_back(p);

            // Own pet (summonSlave->GetMaster() == local): JZ combatPowerNoRank instead of the plain name.
            p.address = checksAddress + 0x5E;
            p.bytes = { 0x0F, 0x84 };
            addRel32(p.bytes, checksAddress + 0x64, noRankTarget);
            m_patches.emplace_back(p);
        }

        // No rank (same level): jump to the JNZ at checksAddress+10h (flags are still "not zero" here).
        p.address = rankAddress;
        p.bytes = { -1, (int16_t)(rel8 & 0xFF) };
        m_patches.emplace_back(p);

        // "prefix = <rank text>" -> JMP combatPowerText.
        p.address = textAddress;
        p.bytes = { 0xE9 };
        addRel32(p.bytes, textAddress + 5, textTarget);
        p.bytes.insert(p.bytes.end(), { 0x90, 0x90, 0x90, 0x90 });
        m_patches.emplace_back(p);

        m_isReady = true;
    }

    void ShowCombatPower::apply() {
        if (!m_isReady) {
            return;
        }

        g_isCombatPowerShown = m_showCombatPower;
        g_isMaxHPShown = m_showMaxHP;

        // The patches are shared: on while either number is shown.
        auto on = m_showCombatPower || m_showMaxHP;

        if (on == m_isApplied) {
            return;
        }

        log("[ShowCombatPower] Toggling %s", on ? "on" : "off");

        for (auto& p : m_patches) {
            if (on) {
                patch(p);
            }
            else {
                undoPatch(p);
            }
        }

        m_isApplied = on;
    }

    void ShowCombatPower::onPatchUI() {
        if (!m_isReady) {
            return;
        }

        if (ImGui::Checkbox("Show Combat Power", &m_showCombatPower)) {
            apply();
        }

        if (ImGui::IsItemHovered()) {
            ImGui::SetTooltip("Shows the combat power number next to character names.");
        }

        if (ImGui::Checkbox("Show Max HP", &m_showMaxHP)) {
            apply();
        }

        if (ImGui::IsItemHovered()) {
            ImGui::SetTooltip("Shows the maximum HP number next to character names.");
        }
    }

    void ShowCombatPower::onConfigLoad(const Config& cfg) {
        m_showCombatPower = cfg.get<bool>("ShowCombatPower.CombatPower").value_or(false);
        m_showMaxHP = cfg.get<bool>("ShowCombatPower.MaxHP").value_or(false);

        apply();
    }

    void ShowCombatPower::onConfigSave(Config& cfg) {
        cfg.set<bool>("ShowCombatPower.CombatPower", m_showCombatPower);
        cfg.set<bool>("ShowCombatPower.MaxHP", m_showMaxHP);
    }
}

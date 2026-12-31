#include <cstdint>
#include <cstdio>
#include <cwchar>

#include <imgui.h>

#include <Scan.hpp>

#include "Log.hpp"
#include "ShowCombatPower.hpp"

namespace kanan {
    //
    // How the game builds the text above a character's name (Pleione.dll, 700.2 x64):
    //
    //   Name tag builder (FUN_180419476): IsNPC(character)? -> je skip (0x1804194e7) -> CALL buildRankPrefix
    //   buildRankPrefix (FUN_1801bf30a, 318 bytes):
    //     CStringT* __fastcall buildRankPrefix(ICharacter* ch /*rcx*/, CStringT* out /*rdx*/)
    //       local  = FUN_180017b82(*(void**)0x180d300b8)      ; the local character
    //       if (!local || !IsNPC(ch) || IsNamedNPC(ch) || ch->vtable[0x3c0](ch))  ; 0x1801bf33c..0x1801bf361
    //           -> out = GetDisplayName(ch)                  ; plain name
    //       CStringT prefix;
    //       switch (GetTargetCombatPower(local, ch)) {         ; 0x1801bf391 (1,2,4,5,6 = WEAKEST..BOSS)
    //           1:"<mini>WEAKEST </mini>" 2:"<mini>WEAK </mini>" 4:"<mini>STRONG </mini>"
    //           5:"<mini>AWFUL </mini>"   6:"<mini>BOSS </mini>"  default: no prefix }
    //       name = GetDisplayName(ch); out = prefix + name
    //
    // The old x86 mod patched the caller's IsNPC gate and four places inside buildRankPrefix with
    // naked asm stubs. 700.2 keeps the same structure (only shorter: the self/pet test is one
    // virtual call), so the builder itself is hooked with a C++ hook instead: the original runs
    // first (so `out` is a valid CStringT and the plain-name path is untouched), then the text is
    // replaced with our numbers + the display name.
    constexpr auto rankPrefixPattern =
        "55 56 57 53 48 83 EC 38 48 8D 6C 24 30 48 C7 45 00 FE FF FF FF 48 89 D6 48 89 CF 48 8B 0D ? ? ? ? E8 ? ? ? ? 48 85 C0";

    // Name tag builder: call IsNPC / test al,al / je (the gate that keeps players out of buildRankPrefix),
    // lea rbx,[rbp-8] / mov rcx,rdi / mov rdx,rbx / call buildRankPrefix.
    constexpr auto callerPattern = "48 89 F9 FF 15 ? ? ? ? 84 C0 74 ? 48 8D 5D F8 48 89 F9 48 89 DA E8 ? ? ? ?";
    constexpr uintptr_t kCallerGateOffset = 0x0B;
    constexpr uintptr_t kCallerCallOffset = 0x17;

    // buildRankPrefix's first instructions that hand out the local character and its pointer slot.
    constexpr uintptr_t kLocalCharacterLoadOffset = 0x1B;   // mov rcx,[rip+disp32]
    constexpr uintptr_t kLocalCharacterCallOffset = 0x22;   // call FUN_180017b82

    constexpr uintptr_t kParametersOffset = 0xA8;   // ICharacter -> core::IParameterBase2*
    constexpr uintptr_t kSelfOrOwnPetSlot = 0x3C0;  // vtable slot of the self/own-pet test

    using BuildRankPrefixFn = void* (__fastcall*)(void* character, void* outCString);
    using GetDisplayNameFn = void* (__fastcall*)(void* character, void* outCString, bool, bool);
    using GetTargetCombatPowerFn = int(__fastcall*)(void* local, void* character);
    using GetFloatFn = float(__fastcall*)(void* parameters);
    using IsCharacterFn = bool(__fastcall*)(void* character);
    using GetLocalCharacterFn = void* (__fastcall*)(void* world);
    using CtorFn = void* (__fastcall*)(void* cstring);
    using AssignFn = void* (__fastcall*)(void* cstring, const wchar_t* text);
    using AppendFn = void* (__fastcall*)(void* cstring, const void* other);
    using DtorFn = void (__fastcall*)(void* cstring);
    using SelfOrOwnPetFn = bool(__fastcall*)(void* character);

    static wchar_t g_nameBuffer[256]{};

    static uintptr_t g_cstringConstruct{ 0 };  // esl::CStringT<wchar_t>::CStringT(void)
    static uintptr_t g_cstringAssign{ 0 };     // esl::CStringT<wchar_t>::operator=(wchar_t const*)
    static uintptr_t g_cstringAppend{ 0 };     // esl::CStringT<wchar_t>::operator+=(CStringT const&)
    static uintptr_t g_cstringDestroy{ 0 };    // esl::CStringT<wchar_t>::~CStringT()
    static GetFloatFn g_getCombatPower{ nullptr };  // core::IParameterBase2::GetCombatPower() const -> float
    static GetFloatFn g_getLifeMax{ nullptr };      // core::IParameterBase2::GetLifeMax() -> float
    static IsCharacterFn g_isNPC{ nullptr };
    static IsCharacterFn g_isNamedNPC{ nullptr };
    static GetTargetCombatPowerFn g_getTargetCombatPower{ nullptr };
    static GetDisplayNameFn g_getDisplayName{ nullptr };
    static GetLocalCharacterFn g_getLocalCharacter{ nullptr };
    static void** g_localCharacterBlock{ nullptr }; // global holding the world/local-character pointer

    // What the text shows; read by formatCombatPower.
    static bool g_isCombatPowerShown{ false };
    static bool g_isMaxHPShown{ false };

    static ShowCombatPower* g_mod{ nullptr };

    static const wchar_t* rankPrefixText(int rank) {
        switch (rank) {
        case 1:
            return L"<mini>WEAKEST </mini>";
        case 2:
            return L"<mini>WEAK </mini>";
        case 4:
            return L"<mini>STRONG </mini>";
        case 5:
            return L"<mini>AWFUL </mini>";
        case 6:
            return L"<mini>BOSS </mini>";
        default:
            return L"";
        }
    }

    static void formatCombatPower(wchar_t* buffer, float maxHP, float combatPower, const wchar_t* prefix) {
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

    // The game skips the rank prefix for the local character and its own pet (virtual +0x3C0).
    static bool isSelfOrOwnPet(void* character) {
        if (character == nullptr) {
            return false;
        }

        auto vtable = *(uintptr_t**)character;

        if (vtable == nullptr) {
            return false;
        }

        auto test = (SelfOrOwnPetFn)vtable[kSelfOrOwnPetSlot / sizeof(uintptr_t)];

        return test != nullptr && test(character);
    }

    static uintptr_t callTarget(uintptr_t call) {
        return call + 5 + *(int32_t*)(call + 1);
    }

    void* __fastcall ShowCombatPower::hookBuildRankPrefix(void* character, void* outCString) {
        auto self = g_mod;

        if (self == nullptr || self->m_hook == nullptr) {
            return outCString;
        }

        auto original = (decltype(hookBuildRankPrefix)*)self->m_hook->getOriginal();
        auto result = original(character, outCString);

        if ((!g_isCombatPowerShown && !g_isMaxHPShown) || character == nullptr || outCString == nullptr ||
            g_cstringAssign == 0) {
            return result;
        }

        __try {
            const wchar_t* prefix = L"";

            if (g_localCharacterBlock != nullptr && g_getLocalCharacter != nullptr && g_isNPC != nullptr &&
                g_isNamedNPC != nullptr && g_getTargetCombatPower != nullptr) {
                auto local = g_getLocalCharacter(*g_localCharacterBlock);

                if (local != nullptr && g_isNPC(character) && !g_isNamedNPC(character) && !isSelfOrOwnPet(character)) {
                    prefix = rankPrefixText(g_getTargetCombatPower(local, character));
                }
            }

            auto parameters = *(void**)((uintptr_t)character + kParametersOffset);
            float combatPower = 0.0f;
            float maxHP = 0.0f;

            if (parameters != nullptr) {
                if (g_getCombatPower != nullptr) {
                    combatPower = g_getCombatPower(parameters);
                }

                if (g_getLifeMax != nullptr) {
                    maxHP = g_getLifeMax(parameters);
                }
            }

            formatCombatPower(g_nameBuffer, maxHP, combatPower, prefix);

            auto assign = (AssignFn)g_cstringAssign;
            assign(outCString, g_nameBuffer);

            if (g_getDisplayName != nullptr && g_cstringConstruct != 0 && g_cstringAppend != 0 && g_cstringDestroy != 0) {
                // CStringT is one pointer (8 bytes) in the client.
                uint64_t name{ 0 };
                auto construct = (CtorFn)g_cstringConstruct;
                auto append = (AppendFn)g_cstringAppend;
                auto destroy = (DtorFn)g_cstringDestroy;

                construct(&name);
                g_getDisplayName(character, &name, true, true);
                append(outCString, &name);
                destroy(&name);
            }
        }
        __except (EXCEPTION_EXECUTE_HANDLER) {
        }

        return outCString;
    }

    ShowCombatPower::ShowCombatPower()
        : PatchMod{ "Show Combat Power", "" },
        m_showCombatPower{ false },
        m_showMaxHP{ false },
        m_isApplied{ false },
        m_isReady{ false },
        m_patches{},
        m_hook{}
    {
        g_mod = this;

        auto esl = GetModuleHandleA("ESL.dll");
        auto standard = GetModuleHandleA("Standard.dll");

        // 700.2 x64 export mangling (old x86: ...@@QAE.../@@QBE...).
        g_cstringConstruct = esl
            ? (uintptr_t)GetProcAddress(esl, "??0?$CStringT@_WVunicode_string_trait@esl@@Vunicode_string_implement@2@@esl@@QEAA@XZ") : 0;
        g_cstringAssign = esl
            ? (uintptr_t)GetProcAddress(esl, "??4?$CStringT@_WVunicode_string_trait@esl@@Vunicode_string_implement@2@@esl@@QEAAAEAV01@PEB_W@Z") : 0;
        g_cstringAppend = esl
            ? (uintptr_t)GetProcAddress(esl, "??Y?$CStringT@_WVunicode_string_trait@esl@@Vunicode_string_implement@2@@esl@@QEAAAEAV01@AEBV01@@Z") : 0;
        g_cstringDestroy = esl
            ? (uintptr_t)GetProcAddress(esl, "??1?$CStringT@_WVunicode_string_trait@esl@@Vunicode_string_implement@2@@esl@@QEAA@XZ") : 0;

        if (standard != nullptr) {
            g_getCombatPower = (GetFloatFn)GetProcAddress(standard, "?GetCombatPower@IParameterBase2@core@@QEBAMXZ");
            g_getLifeMax = (GetFloatFn)GetProcAddress(standard, "?GetLifeMax@IParameterBase2@core@@QEAAMXZ");
            g_isNPC = (IsCharacterFn)GetProcAddress(standard, "?IsNPC@ICharacter@core@@QEBA_NXZ");
            g_isNamedNPC = (IsCharacterFn)GetProcAddress(standard, "?IsNamedNPC@ICharacter@core@@QEBA_NXZ");
            g_getTargetCombatPower = (GetTargetCombatPowerFn)GetProcAddress(standard,
                "?GetTargetCombatPower@ICharacter@core@@QEAA?AW4ECombatPower@@PEBV12@@Z");
            g_getDisplayName = (GetDisplayNameFn)GetProcAddress(standard,
                "?GetDisplayName@ICharacter@core@@QEBA?AV?$CStringT@_WVunicode_string_trait@esl@@Vunicode_string_implement@2@@esl@@_N0@Z");
        }

        if (g_cstringConstruct == 0 || g_cstringAssign == 0 || g_cstringAppend == 0 || g_cstringDestroy == 0 ||
            g_getCombatPower == nullptr || g_getLifeMax == nullptr || g_isNPC == nullptr || g_isNamedNPC == nullptr ||
            g_getTargetCombatPower == nullptr || g_getDisplayName == nullptr) {
            log("[ShowCombatPower] Failed to find the game functions it needs.");
            return;
        }

        // buildRankPrefix (the function holding the five "<mini>..</mini>" rank texts).
        auto rank = scan("Pleione.dll", rankPrefixPattern);

        if (!rank) {
            log("[ShowCombatPower] Failed to find the name tag code (%p).", (void*)rank.value_or(0));
            return;
        }

        const auto builder = *rank;

        // It first loads the local-character pointer and calls the local character getter:
        //   mov rcx,[rip+disp32] / call FUN_180017b82
        auto localLoad = builder + kLocalCharacterLoadOffset;
        auto localCall = builder + kLocalCharacterCallOffset;

        if (*(uint8_t*)localLoad == 0x48 && *(uint8_t*)(localLoad + 1) == 0x8B && *(uint8_t*)(localLoad + 2) == 0x0D &&
            *(uint8_t*)localCall == 0xE8) {
            g_localCharacterBlock = (void**)(localLoad + 7 + *(int32_t*)(localLoad + 3));
            g_getLocalCharacter = (GetLocalCharacterFn)callTarget(localCall);
        }
        else {
            log("[ShowCombatPower] Name tag code is not laid out as expected, not patching.");
            return;
        }

        // Name tag builder: the IsNPC gate in front of the buildRankPrefix call.
        auto caller = scan("Pleione.dll", callerPattern);

        if (!caller) {
            log("[ShowCombatPower] Failed to find the name tag caller, not patching.");
            return;
        }

        const auto gate = *caller + kCallerGateOffset;
        const auto call = *caller + kCallerCallOffset;

        if (*(uint8_t*)gate != 0x74 || *(uint8_t*)call != 0xE8 || callTarget(call) != builder) {
            log("[ShowCombatPower] Name tag code is not laid out as expected, not patching.");
            return;
        }

        log("[ShowCombatPower] Found name tag code at %p (caller %p)", (void*)builder, (void*)*caller);

        m_hook = std::make_unique<FunctionHook>(builder, (uintptr_t)&ShowCombatPower::hookBuildRankPrefix);

        if (!m_hook->isValid()) {
            log("[ShowCombatPower] Failed to hook buildRankPrefix at %p", (void*)builder);
            return;
        }

        // Name tag builder: build the rank prefix for every character, not just NPCs.
        Patch p{};
        p.address = gate;
        p.bytes = { 0x90, 0x90 };
        m_patches.emplace_back(p);

        m_isReady = true;
    }

    ShowCombatPower::~ShowCombatPower() {
        if (m_hook != nullptr) {
            m_hook->remove();
        }

        g_mod = nullptr;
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

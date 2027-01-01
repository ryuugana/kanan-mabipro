#include <imgui.h>

#include <FunctionHook.hpp>
#include <Scan.hpp>

#include "Log.hpp"
#include "NameColoring.hpp"

using namespace std;

namespace kanan {
    // 700.2 x64 (Pleione.dll): FUN_180419476 (0x180419476, 272 bytes), the routine that gives a
    // character's ALT name its colours. param_1 (rcx) is the name object, param_2 (rdx) the
    // ICharacter. Same code as the old x86 site (0x63a77215 in 606.1), recompiled:
    //   mov eax, 0ff99cc00h / mov ecx, 0ff3366ffh / cmove ecx, eax   ; text colour ("you" = 99cc00)
    //   mov eax, 3099cc00h  / mov edx, 303366ffh  / cmove edx, eax   ; outline colour
    //   mov dword ptr [rsi+84h], ecx        ; text colour     (old +0x58)
    //   mov dword ptr [rsi+88h], edx        ; outline colour  (old +0x5C)
    //   mov rcx, rdi                        ; character
    //   call qword ptr [rip+..]             ; core::ICharacter::IsNPC  (0x1804194df, old hook point)
    //   ...                                 ; NPC -> race name, else GetName
    // rsi = name object, rdi = character at the call.
    //
    // The old mod replaced the IsNPC call with a naked stub that set the colours and tail-jumped
    // into IsNPC. On x64 the call is an indirect `ff 15` and the client's IsNPC still lives in
    // Standard.dll, so instead we hook the whole function (MinHook), let it run, then overwrite
    // the two colour fields (they are read later, when the name is drawn).
    namespace {
        constexpr auto namePattern = "FF 66 33 FF 0F 44 C8 B8 00 CC 99 30 BA FF 66 33 30 0F 44 D0";

        // Offsets in the name object (700.2). Old x86: text +0x58, outline +0x5C.
        constexpr uintptr_t textColorOffset = 0x84;
        constexpr uintptr_t outlineColorOffset = 0x88;

        // "You" detection, as in FUN_180419476: [nameObj+0x128] == *(*(Pleione+0xD40178) + 0x120).
        constexpr uintptr_t nameOwnerOffset = 0x128;
        constexpr uintptr_t worldGlobalRva = 0xD40178;
        constexpr uintptr_t localIdOffset = 0x120;

        struct NameColor {
            uint32_t text;
            uint32_t outline;
        };

        // The colors AstralWorld used.
        constexpr NameColor humanColor{ 0xFF00CCFF, 0x0000CCFF };
        constexpr NameColor elfColor{ 0xFFFFC0CB, 0x00FFC0CB };
        constexpr NameColor giantColor{ 0xFF00CC00, 0x0000CC00 };
        constexpr NameColor petColor{ 0xFFFFCC00, 0x00FFCC00 };
        constexpr NameColor friendlyNPCColor{ 0xFFFF6600, 0x00993300 };
        constexpr NameColor monsterColor{ 0xFFFF00FF, 0x003E62FF };

        static NameColoring* g_mod{ nullptr };
        static uintptr_t g_worldGlobal{ 0 };
    }

    using IsCharacterType = bool(__fastcall*)(uintptr_t character);

    static IsCharacterType g_nameIsElf{ nullptr };
    static IsCharacterType g_nameIsGiant{ nullptr };
    static IsCharacterType g_nameIsPet{ nullptr };
    static IsCharacterType g_nameIsGoodNPC{ nullptr };
    static IsCharacterType g_nameIsNPC{ nullptr };

    // Whether the name object belongs to the local player ("you"), whose colours the client sets
    // itself (0xFF99CC00 / 0x3099CC00). SEH-guarded: the world pointer is null outside the game.
    static bool isOwnName(uintptr_t name) {
        if (g_worldGlobal == 0) {
            return false;
        }

        __try {
            const uintptr_t block = *(const uintptr_t*)g_worldGlobal;

            if (block == 0) {
                return false;
            }

            return *(const uint64_t*)(name + nameOwnerOffset) == *(const uint64_t*)(block + localIdOffset);
        }
        __except (EXCEPTION_EXECUTE_HANDLER) {
            return false;
        }
    }

    static NameColor nameColorFor(uintptr_t character) {
        if (g_nameIsElf(character)) {
            return elfColor;
        }

        if (g_nameIsGiant(character)) {
            return giantColor;
        }

        if (g_nameIsPet(character)) {
            return petColor;
        }

        if (g_nameIsGoodNPC(character)) {
            return friendlyNPCColor;
        }

        if (g_nameIsNPC(character)) {
            return monsterColor;
        }

        return humanColor;
    }

    // void __fastcall FUN_180419476(nameObj* name, ICharacter* character)
    void __fastcall NameColoring::hookedSetNameColor(void* name, void* character) {
        if (g_mod == nullptr || g_mod->m_hook == nullptr) {
            return;
        }

        auto original = (decltype(hookedSetNameColor)*)g_mod->m_hook->getOriginal();

        original(name, character);

        if (!g_mod->m_isEnabled || name == nullptr || character == nullptr) {
            return;
        }

        if (isOwnName((uintptr_t)name)) {
            return;
        }

        __try {
            const auto color = nameColorFor((uintptr_t)character);

            *(uint32_t*)((uintptr_t)name + textColorOffset) = color.text;
            *(uint32_t*)((uintptr_t)name + outlineColorOffset) = color.outline;
        }
        __except (EXCEPTION_EXECUTE_HANDLER) {
            log("[NameColoring] access violation while colouring a name");
        }
    }

    NameColoring::NameColoring()
        : PatchMod{ "Name Coloring", "" },
        m_isEnabled{ false },
        m_isReady{ false },
        m_hook{}
    {
        log("[NameColoring] Entering constructor...");

        g_mod = this;

        auto standard = GetModuleHandleA("Standard.dll");

        if (standard != nullptr) {
            g_nameIsElf = (IsCharacterType)GetProcAddress(standard, "?IsElf@ICharacter@core@@QEBA_NXZ");
            g_nameIsGiant = (IsCharacterType)GetProcAddress(standard, "?IsGiant@ICharacter@core@@QEBA_NXZ");
            g_nameIsPet = (IsCharacterType)GetProcAddress(standard, "?IsPet@ICharacter@core@@QEBA_NXZ");
            g_nameIsGoodNPC = (IsCharacterType)GetProcAddress(standard, "?IsGoodNPC@ICharacter@core@@QEBA_NXZ");
            g_nameIsNPC = (IsCharacterType)GetProcAddress(standard, "?IsNPC@ICharacter@core@@QEBA_NXZ");
        }

        if (g_nameIsElf == nullptr || g_nameIsGiant == nullptr || g_nameIsPet == nullptr ||
            g_nameIsGoodNPC == nullptr || g_nameIsNPC == nullptr)
        {
            log("[NameColoring] Failed to find the character type functions");
            log("[NameColoring] Leaving constructor");
            return;
        }

        auto address = scan("Pleione.dll", namePattern);

        if (!address) {
            log("[NameColoring] Failed to find the name color code");
            log("[NameColoring] Leaving constructor");
            return;
        }

        // The pattern is inside FUN_180419476, which starts 0x46 bytes before the match
        // (the match is the `mov ecx, 0ff3366ffh` at 0x1804194bc; the function entry is
        // 0x180419476). Derive the entry from the pattern so a rebuild that shifts the function
        // still hooks the start of it.
        const auto fn = *address - 0x46;

        if (*(const uint8_t*)fn != 0x55 || *(const uint8_t*)(fn + 1) != 0x56 || *(const uint8_t*)(fn + 2) != 0x57) {
            log("[NameColoring] Unexpected code at %p, not hooking", (void*)fn);
            log("[NameColoring] Leaving constructor");
            return;
        }

        if (auto pleione = GetModuleHandleA("Pleione.dll")) {
            g_worldGlobal = (uintptr_t)pleione + worldGlobalRva;
        }

        m_hook = make_unique<FunctionHook>(fn, (uintptr_t)&NameColoring::hookedSetNameColor);
        m_isReady = m_hook->isValid();

        log("[NameColoring] Name color code at %p (function %p): %s", (void*)*address, (void*)fn, m_isReady ? "hooked" : "failed to hook");
        log("[NameColoring] Leaving constructor");
    }

    void NameColoring::apply() {
        if (!m_isReady) {
            return;
        }

        log("[NameColoring] Toggling %s", m_isEnabled ? "on" : "off");
    }

    void NameColoring::onPatchUI() {
        if (!m_isReady) {
            return;
        }

        if (ImGui::Checkbox("Name Coloring", &m_isEnabled)) {
            apply();
        }

        if (ImGui::IsItemHovered()) {
            ImGui::SetTooltip("Colors the names shown while holding ALT by character type:\n"
                "humans light blue, elves pink, giants green, pets yellow,\n"
                "friendly NPCs orange and monsters magenta.");
        }
    }

    void NameColoring::onConfigLoad(const Config& cfg) {
        m_isEnabled = cfg.get<bool>("NameColoring.Enabled").value_or(false);

        if (m_isEnabled) {
            apply();
        }
    }

    void NameColoring::onConfigSave(Config& cfg) {
        cfg.set<bool>("NameColoring.Enabled", m_isEnabled);
    }
}

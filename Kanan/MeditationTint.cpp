#include <Windows.h>

#include "GroundDrawing.hpp"
#include "Log.hpp"
#include "CharacterHook.hpp"
#include "MeditationTint.hpp"

using namespace std;

namespace kanan {
    static MeditationTint* g_meditationTint{ nullptr };

    // 700.2 x64 client layout (Pleione.dll; see recon/G5.md, G7.md):
    //   pleione::CCharacter +0x2C8 -> render entry (pleione::CAppearance_Human*, old 0x198)
    //   render entry vtable +0x158 -> SetColor(raw): what the client calls with a character's
    //     condition color; forwards to the character's CJointAttacherContext, which tints every
    //     attached mesh. (700.2: vtable index 43 = byte 0x158, FUN_1803b5cb8; index 44 = 0x160 is
    //     a trivial byte getter again.) A raw value with a zero top nibble is a static 0x00RRGGBB
    //     color that multiplies the textures (0xFFFFFF / 0 = untinted); a non-zero top nibble
    //     selects an animated palette function (flashy colors).
    //   CCharacter vtable slot +0xD0 (index 26, 8-byte slots) -> core::IStateMgr* (old byte 0x68
    //     with 4-byte slots; same index 26). CCharacter field +0x190 holds the same pointer.
    namespace offsets {
        constexpr uintptr_t renderEntry = 0x2C8;
        constexpr uintptr_t setColor = 0x158;
        constexpr uintptr_t getStateMgr = 0xD0;  // byte offset into CCharacter vtable (index 26)
    }

    using GetPointer = uintptr_t(__thiscall*)(uintptr_t object);
    using SetColor = void(__thiscall*)(uintptr_t renderEntry, uint32_t rawColor);

    // 700.2 dropped ?IsMeditating@IStateMgr@core (not in Standard.dll's export table). Its code is
    // `mov rax,[rcx+8]; mov al,[rax+0x20]; ret` (the same block pointer as IsUsingWand at
    // 0x1801CAA62, which reads [rcx+8] -> byte +0x21; SetMeditating 0x1801CAA6A writes +0x20).
    // x86 had the block pointer at +4 with the byte at +0x20.
    static bool isMeditatingDirect(uintptr_t stateMgr) {
        auto block = *(uintptr_t*)(stateMgr + 8);
        return block != 0 && *(uint8_t*)(block + 0x20) != 0;
    }

    // The Meditation condition. The client knows 161 conditions (0-160); this is ID 161.
    constexpr uint32_t meditationCondition = 161;
    constexpr CustomConditionSpec meditationConditionSpec{
        meditationCondition,
        "Meditation",
        "Meditating",
        L"data/db/CharacterCondition_Meditation.xml",
        "data/gfx/image/gui_condition_meditation.dds",
        L"data/gfx/image/gui_icon_skill_000.dds",
        7, 2
    };

    struct CharacterState {
        uintptr_t renderEntry;
        uintptr_t vtable;
        bool isMeditating;
    };

    // Kept free of C++ objects so the SEH guard can protect it.
    static bool readCharacterState(uintptr_t character, CharacterState& out) {
        __try {
            out.renderEntry = *(uintptr_t*)(character + offsets::renderEntry);

            if (out.renderEntry == 0) {
                return false;
            }

            out.vtable = *(uintptr_t*)out.renderEntry;

            auto getStateMgr = (GetPointer)(*(uintptr_t**)character)[offsets::getStateMgr / sizeof(uintptr_t)];
            auto stateMgr = getStateMgr(character);

            out.isMeditating = stateMgr != 0 && isMeditatingDirect(stateMgr);

            return true;
        }
        __except (EXCEPTION_EXECUTE_HANDLER) {
            return false;
        }
    }

    MeditationTint::MeditationTint()
        : m_isEnabled{ false },
        m_color{ 0.7f, 0.4f, 1.0f, 1.0f },
        m_strength{ 1.0f },
        m_showCondition{ false },
        m_isReady{ false },
        m_triedConditionLoad{ false },
        m_isConditionLoaded{ false },
        m_pollFallback{ false },
        m_mutex{},
        m_characters{},
        m_originalSetColor{}
    {
        log("[MeditationTint] Entering constructor...");

        g_meditationTint = this;

        log("[MeditationTint] Reading IStateMgr's meditating byte directly (IsMeditating isn't exported in 700.2).");

        const bool hooked = addCharacterUpdateCallback([this](uintptr_t character) {
            onCharacterUpdate(character);
        });

        if (!hooked) {
            // CharacterHook's Update hook isn't available yet (TODO(x64)); work per-frame instead so
            // the mod still works. Polling covers every character the game lists around us.
            ground::init();
            m_pollFallback = true;
            log("[MeditationTint] Character update callback unavailable; polling characters each frame");
        }

        m_isReady = hooked || m_pollFallback;

        log("[MeditationTint] %s", m_isReady ? "Ready" : "Failed to hook character update");
        log("[MeditationTint] Leaving constructor");
    }

    MeditationTint::~MeditationTint() {
        scoped_lock<mutex> _{ m_mutex };

        for (auto& [vtable, original] : m_originalSetColor) {
            auto slot = (uintptr_t*)(vtable + offsets::setColor);
            DWORD oldProtect{};

            if (VirtualProtect(slot, sizeof(uintptr_t), PAGE_EXECUTE_READWRITE, &oldProtect)) {
                *slot = original;
                VirtualProtect(slot, sizeof(uintptr_t), oldProtect, &oldProtect);
            }
        }

        g_meditationTint = nullptr;
    }

    void MeditationTint::onFrame() {
        if (m_pollFallback) {
            ground::init();

            ground::CharacterEntry chars[256]{};
            const int count = ground::listCharacters(chars, 256);
            void* local = ground::localCharacter();
            bool sawLocal = false;

            for (int i = 0; i < count; ++i) {
                if (chars[i].character == local) {
                    sawLocal = true;
                }
                onCharacterUpdate(reinterpret_cast<uintptr_t>(chars[i].character));
            }

            if (local != nullptr && !sawLocal) {
                onCharacterUpdate(reinterpret_cast<uintptr_t>(local));
            }
        }

        if (!m_triedConditionLoad) {
            m_triedConditionLoad = true;
            m_isConditionLoaded = registerCustomCondition(meditationConditionSpec);
        }

        if (m_shownCondCount.load(memory_order_relaxed) != 0) {
            static DWORD s_lastPrune = 0;
            const DWORD nowTick = GetTickCount();
            if (s_lastPrune == 0 || (nowTick - s_lastPrune) >= 5000u) {
                s_lastPrune = nowTick;
                pruneStaleCustomConditions();

                ground::CharacterEntry liveChars[256]{};
                const int liveCount = ground::listCharacters(liveChars, 256);
                unordered_set<uintptr_t> liveEntries;
                liveEntries.reserve(static_cast<size_t>(liveCount) + 1u);
                for (int i = 0; i < liveCount; ++i) {
                    CharacterState st{};
                    if (readCharacterState(reinterpret_cast<uintptr_t>(liveChars[i].character), st)) {
                        liveEntries.insert(st.renderEntry);
                    }
                }
                if (auto local = ground::localCharacter(); local != nullptr) {
                    CharacterState st{};
                    if (readCharacterState(reinterpret_cast<uintptr_t>(local), st)) {
                        liveEntries.insert(st.renderEntry);
                    }
                }

                scoped_lock<mutex> _{ m_mutex };
                for (auto it = m_conditionShown.begin(); it != m_conditionShown.end(); ) {
                    if (liveEntries.count(*it) == 0) {
                        it = m_conditionShown.erase(it);
                    }
                    else {
                        ++it;
                    }
                }
                m_shownCondCount.store(m_conditionShown.size(), memory_order_relaxed);
            }
        }
    }

    void MeditationTint::onUI() {
        if (!m_isReady) {
            return;
        }

        if (ImGui::TreeNode(getName().c_str())) {
            ImGui::TextWrapped("Tints characters that are meditating with a custom color.");
            ImGui::Spacing();
            ImGui::Checkbox("Enabled##MeditationTint", &m_isEnabled);
            ImGui::ColorEdit3("Color##MeditationTint", &m_color.x);
            ImGui::SliderFloat("Strength##MeditationTint", &m_strength, 0.0f, 1.0f, "%.2f");
            ImGui::Spacing();
            ImGui::TextDisabled("Under-name Meditation icon: see Buff Indicators -> Character Icons (Under Name).");

            ImGui::TreePop();
        }
    }

    bool MeditationTint::isConditionLoaded() {
        return g_meditationTint != nullptr && g_meditationTint->m_isReady && g_meditationTint->m_isConditionLoaded;
    }

    bool MeditationTint::isConditionShown() {
        return g_meditationTint != nullptr && g_meditationTint->m_showCondition;
    }

    void MeditationTint::setConditionShown(bool show) {
        if (g_meditationTint != nullptr) {
            g_meditationTint->m_showCondition = show;
        }
    }

    void MeditationTint::onConfigLoad(const Config& cfg) {
        m_isEnabled = cfg.get<bool>("MeditationTint.Enabled").value_or(false);
        m_color = ImGui::ColorConvertU32ToFloat4(cfg.get<unsigned int>("MeditationTint.Color").value_or(IM_COL32(178, 102, 255, 255)));
        m_strength = cfg.get<float>("MeditationTint.Strength").value_or(1.0f);
        m_showCondition = cfg.get<bool>("MeditationTint.ShowCondition").value_or(false);
    }

    void MeditationTint::onConfigSave(Config& cfg) {
        cfg.set<bool>("MeditationTint.Enabled", m_isEnabled);
        cfg.set<unsigned int>("MeditationTint.Color", ImGui::ColorConvertFloat4ToU32(m_color));
        cfg.set<float>("MeditationTint.Strength", m_strength);
        cfg.set<bool>("MeditationTint.ShowCondition", m_showCondition);
    }

    // Static 0x00RRGGBB. The color multiplies the textures, so strength blends it toward white.
    uint32_t MeditationTint::tintRawColor() const {
        auto channel = [this](float value) {
            value = value < 0.0f ? 0.0f : (value > 1.0f ? 1.0f : value);

            return (uint32_t)(255.0f - (255.0f - value * 255.0f) * m_strength + 0.5f);
        };

        return channel(m_color.x) << 16 | channel(m_color.y) << 8 | channel(m_color.z);
    }

    // 606.1's CAppearance_Human vtable slot 0xB0 is a 4-byte byte getter (`mov al,[ecx+0x30]; ret`),
    // not the color setter these offsets were written for (G13 layout). Hooking it replaced a hot
    // vfunc with a function that returns garbage -> crash after character select
    // (Pleione.dll+0x114F43). Refuse to hook a trivial getter rather than corrupt the vtable.
    static bool looksLikeTrivialGetter(uintptr_t fn) {
        if (fn == 0) {
            return true;
        }

        __try {
            const unsigned char* p = (const unsigned char*)fn;
            if (p[0] == 0xC3) return true;                                       // ret
            if ((p[0] == 0x8A || p[0] == 0x8B) && p[3] == 0xC3) return true;    // mov al/eax,[rcx+d]; ret (x64)
            if (p[0] == 0x48 && p[1] == 0x8B && p[4] == 0xC3) return true;      // mov rax,[rcx+d]; ret (x64)
            if (p[0] == 0x33 && p[1] == 0xC0 && p[2] == 0xC3) return true;      // xor eax,eax; ret
            return false;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            return true;
        }
    }

    bool MeditationTint::hookVtable(uintptr_t vtable) {
        if (m_originalSetColor.count(vtable) != 0) {
            return true;
        }

        auto slot = (uintptr_t*)(vtable + offsets::setColor);
        DWORD oldProtect{};

        if (looksLikeTrivialGetter(*slot)) {
            static bool s_logged = false;
            if (!s_logged) {
                s_logged = true;
                log("[MeditationTint] vtable slot %p is a trivial getter (606.1 layout), not the color setter - refusing to hook", (void*)*slot);
            }
            return false;
        }

        if (!VirtualProtect(slot, sizeof(uintptr_t), PAGE_EXECUTE_READWRITE, &oldProtect)) {
            log("[MeditationTint] Failed to unprotect render entry vtable %p", vtable);
            return false;
        }

        m_originalSetColor[vtable] = *slot;
        *slot = (uintptr_t)&MeditationTint::hookedSetColor;
        VirtualProtect(slot, sizeof(uintptr_t), oldProtect, &oldProtect);

        log("[MeditationTint] Hooked render entry vtable %p (SetColor %p)", vtable, m_originalSetColor[vtable]);

        return true;
    }

    // Calls the client's own setter, bypassing our hook.
    void MeditationTint::setColor(uintptr_t renderEntry, uint32_t rawColor) {
        auto original = m_originalSetColor.find(*(uintptr_t*)renderEntry);

        if (original != m_originalSetColor.end()) {
            ((SetColor)original->second)(renderEntry, rawColor);
        }
    }

    void MeditationTint::onCharacterUpdate(uintptr_t character) {
        // Lock-free fast path when disabled and nothing left to clean up.
        const bool anyTinted = m_tintedCount.load(memory_order_relaxed) != 0;
        const bool anyShown = m_shownCondCount.load(memory_order_relaxed) != 0;
        if (!m_isEnabled && !m_showCondition && !anyTinted && !anyShown) {
            return;
        }

        CharacterState state{};

        if (!readCharacterState(character, state)) {
            return;
        }

        // Fast path: character isn't meditating and nothing is currently tinted or showing the icon.
        if (!state.isMeditating && !anyTinted && !anyShown) {
            return;
        }

        scoped_lock<mutex> _{ m_mutex };

        updateCondition(character, state.renderEntry, state.isMeditating);

        const bool shouldTint = m_isEnabled && state.isMeditating;
        if (!shouldTint && m_tintedCount.load(memory_order_relaxed) == 0) {
            return;
        }

        if (m_isEnabled && !hookVtable(state.vtable)) {
            return;
        }

        if (shouldTint) {
            auto& color = m_characters[state.renderEntry];
            const auto tint = tintRawColor();

            if (!color.isTinted || color.tintColor != tint) {
                setColor(state.renderEntry, tint);
                if (!color.isTinted) {
                    color.isTinted = true;
                    m_tintedCount.fetch_add(1, memory_order_relaxed);
                }
                color.tintColor = tint;
            }
        }
        else {
            auto it = m_characters.find(state.renderEntry);
            if (it != m_characters.end() && it->second.isTinted) {
                const auto restoreColor = it->second.gameColor;
                setColor(state.renderEntry, restoreColor);
                it->second.isTinted = false;
                m_tintedCount.fetch_sub(1, memory_order_relaxed);
                if (restoreColor == 0) {
                    m_characters.erase(it);
                }
            }
        }
    }

    void MeditationTint::updateCondition(uintptr_t character, uintptr_t renderEntry, bool isMeditating) {
        if (!m_isConditionLoaded) {
            return;
        }

        auto shouldShow = m_showCondition && isMeditating;
        auto wasShown = m_conditionShown.count(renderEntry) != 0;

        if (!shouldShow && !wasShown) {
            return;
        }

        setCustomConditionVisible(character, renderEntry, meditationCondition, shouldShow);

        if (shouldShow) {
            if (m_conditionShown.insert(renderEntry).second) {
                m_shownCondCount.store(m_conditionShown.size(), memory_order_relaxed);
            }
        }
        else {
            if (m_conditionShown.erase(renderEntry) != 0) {
                m_shownCondCount.store(m_conditionShown.size(), memory_order_relaxed);
            }
        }
    }

    // The client sets a character's color whenever its conditions change. Remember what it asked
    // for, but keep our tint on while the character is tinted.
    // 700.2 x64 virtual: this in RCX, raw color in EDX. (The old x86 dummy `edx` filler is gone.)
    void __fastcall MeditationTint::hookedSetColor(uintptr_t renderEntry, uint32_t rawColor) {
        auto self = g_meditationTint;

        scoped_lock<mutex> _{ self->m_mutex };

        auto it = self->m_characters.find(renderEntry);
        if (it != self->m_characters.end()) {
            it->second.gameColor = rawColor;
            if (it->second.isTinted) {
                self->setColor(renderEntry, it->second.tintColor);
                return;
            }
            if (rawColor == 0) {
                self->m_characters.erase(it);
            }
        }
        else if (rawColor != 0) {
            // Keep non-tinted entries bounded so despawned colored entities can't leak memory.
            if (self->m_characters.size() >= 256) {
                for (auto cit = self->m_characters.begin(); cit != self->m_characters.end(); ) {
                    cit = !cit->second.isTinted ? self->m_characters.erase(cit) : next(cit);
                }
            }
            self->m_characters[renderEntry].gameColor = rawColor;
        }

        self->setColor(renderEntry, rawColor);
    }
}

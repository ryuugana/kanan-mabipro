#include <Windows.h>

#include "GroundDrawing.hpp"
#include "Log.hpp"
#include "CharacterHook.hpp"
#include "ChainCylinderTint.hpp"

using namespace std;

namespace kanan {
    static ChainCylinderTint* g_chainCylinderTint{ nullptr };

    // 700.2 x64 client layout (Pleione.dll; see recon/G5.md, G7.md), same render path as MeditationTint:
    //   pleione::CCharacter +0x2C8 -> render entry (CAppearance_Human*, old 0x198)
    //   render entry vtable +0x158 -> SetColor(raw) (index 43, FUN_1803b5cb8; old x86 0xB0)
    //   pleione::CCharacter +0xB8 -> core::ISkillMgr* (old 0x90)
    namespace offsets {
        constexpr uintptr_t renderEntry = 0x2C8;
        constexpr uintptr_t setColor = 0x158;
        constexpr uintptr_t skillMgr = 0xB8;
    }

    // Chain Cylinder skill from skillinfo.xml: SkillID 35015 (0x88C7), gui_icon_skill_001.dds cell (4, 12).
    constexpr uint16_t chainCylinderSkill = 35015;
    constexpr uint32_t chainCylinderCondition = 162;
    constexpr CustomConditionSpec chainCylinderConditionSpec{
        chainCylinderCondition,
        "Chain Cylinder",
        "Chain Cylinder",
        L"data/db/CharacterCondition_ChainCylinder.xml",
        "data/gfx/image/gui_condition_chain_cylinder.dds",
        L"data/gfx/image/gui_icon_skill_001.dds",
        4, 12
    };

    using SetColor = void(__thiscall*)(uintptr_t renderEntry, uint32_t rawColor);
    using IsTurnedOnFn = bool(__fastcall*)(void* skillMgr, uint16_t skillID);

    static IsTurnedOnFn g_isTurnedOn{ nullptr };

    struct CharacterState {
        uintptr_t renderEntry;
        uintptr_t vtable;
        uintptr_t skillMgr;
        bool chainCylinderOn;
    };

    // Kept free of C++ objects so the SEH guard can protect it.
    static bool isChainCylinderEnabled(uintptr_t skillMgr) {
        if (skillMgr == 0 || g_isTurnedOn == nullptr) {
            return false;
        }

        __try {
            return g_isTurnedOn((void*)skillMgr, chainCylinderSkill) != 0;
        }
        __except (EXCEPTION_EXECUTE_HANDLER) {
            return false;
        }
    }

    // Kept free of C++ objects so the SEH guard can protect it.
    static bool readCharacterState(uintptr_t character, CharacterState& out) {
        __try {
            out.renderEntry = *(uintptr_t*)(character + offsets::renderEntry);

            if (out.renderEntry == 0) {
                return false;
            }

            out.vtable = *(uintptr_t*)out.renderEntry;
            out.skillMgr = *(uintptr_t*)(character + offsets::skillMgr);
            out.chainCylinderOn = isChainCylinderEnabled(out.skillMgr);

            return true;
        }
        __except (EXCEPTION_EXECUTE_HANDLER) {
            return false;
        }
    }

    ChainCylinderTint::ChainCylinderTint()
        : m_isEnabled{ false },
        m_color{ 1.0f, 0.55f, 0.15f, 1.0f },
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
        log("[ChainCylinderTint] Entering constructor...");

        g_chainCylinderTint = this;

        if (auto standard = GetModuleHandleA("Standard.dll")) {
            // 700.2 x64 mangling: QAE -> QEAA (Standard.dll 0x1801AEACC).
            g_isTurnedOn = (IsTurnedOnFn)GetProcAddress(standard, "?IsTurnedOn@ISkillMgr@core@@QEAA_NG@Z");
        }

        if (g_isTurnedOn == nullptr) {
            log("[ChainCylinderTint] Failed to find ISkillMgr::IsTurnedOn in Standard.dll");
            log("[ChainCylinderTint] Leaving constructor");
            return;
        }

        const bool hooked = addCharacterUpdateCallback([this](uintptr_t character) {
            onCharacterUpdate(character);
        });

        if (!hooked) {
            // CharacterHook's Update hook isn't available yet (TODO(x64)); poll per frame instead.
            ground::init();
            m_pollFallback = true;
            log("[ChainCylinderTint] Character update callback unavailable; polling characters each frame");
        }

        m_isReady = hooked || m_pollFallback;

        log("[ChainCylinderTint] %s", m_isReady ? "Ready" : "Failed to hook character update");
        log("[ChainCylinderTint] Leaving constructor");
    }

    ChainCylinderTint::~ChainCylinderTint() {
        scoped_lock<mutex> _{ m_mutex };

        for (auto& [vtable, original] : m_originalSetColor) {
            auto slot = (uintptr_t*)(vtable + offsets::setColor);
            DWORD oldProtect{};

            if (VirtualProtect(slot, sizeof(uintptr_t), PAGE_EXECUTE_READWRITE, &oldProtect)) {
                *slot = original;
                VirtualProtect(slot, sizeof(uintptr_t), oldProtect, &oldProtect);
            }
        }

        g_chainCylinderTint = nullptr;
    }

    void ChainCylinderTint::onFrame() {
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
            m_isConditionLoaded = registerCustomCondition(chainCylinderConditionSpec);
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

    void ChainCylinderTint::onUI() {
        if (!m_isReady) {
            return;
        }

        if (ImGui::TreeNode(getName().c_str())) {
            ImGui::TextWrapped("Tints characters that have Chain Cylinder (35015) enabled with a custom color.");
            ImGui::Spacing();
            ImGui::Checkbox("Enabled##ChainCylinderTint", &m_isEnabled);
            ImGui::ColorEdit3("Color##ChainCylinderTint", &m_color.x);
            ImGui::SliderFloat("Strength##ChainCylinderTint", &m_strength, 0.0f, 1.0f, "%.2f");
            ImGui::Spacing();
            ImGui::TextDisabled("Under-name Chain Cylinder icon: see Buff Indicators -> Character Icons (Under Name).");

            ImGui::TreePop();
        }
    }

    bool ChainCylinderTint::isConditionLoaded() {
        return g_chainCylinderTint != nullptr && g_chainCylinderTint->m_isReady && g_chainCylinderTint->m_isConditionLoaded;
    }

    bool ChainCylinderTint::isConditionShown() {
        return g_chainCylinderTint != nullptr && g_chainCylinderTint->m_showCondition;
    }

    void ChainCylinderTint::setConditionShown(bool show) {
        if (g_chainCylinderTint != nullptr) {
            g_chainCylinderTint->m_showCondition = show;
        }
    }

    void ChainCylinderTint::onConfigLoad(const Config& cfg) {
        m_isEnabled = cfg.get<bool>("ChainCylinderTint.Enabled").value_or(false);
        m_color = ImGui::ColorConvertU32ToFloat4(cfg.get<unsigned int>("ChainCylinderTint.Color").value_or(IM_COL32(255, 140, 38, 255)));
        m_strength = cfg.get<float>("ChainCylinderTint.Strength").value_or(1.0f);
        m_showCondition = cfg.get<bool>("ChainCylinderTint.ShowCondition").value_or(false);
    }

    void ChainCylinderTint::onConfigSave(Config& cfg) {
        cfg.set<bool>("ChainCylinderTint.Enabled", m_isEnabled);
        cfg.set<unsigned int>("ChainCylinderTint.Color", ImGui::ColorConvertFloat4ToU32(m_color));
        cfg.set<float>("ChainCylinderTint.Strength", m_strength);
        cfg.set<bool>("ChainCylinderTint.ShowCondition", m_showCondition);
    }

    uint32_t ChainCylinderTint::tintRawColor() const {
        auto channel = [this](float value) {
            value = value < 0.0f ? 0.0f : (value > 1.0f ? 1.0f : value);
            return (uint32_t)(255.0f - (255.0f - value * 255.0f) * m_strength + 0.5f);
        };

        return channel(m_color.x) << 16 | channel(m_color.y) << 8 | channel(m_color.z);
    }

    // Same guard as MeditationTint: 606.1's CAppearance_Human vtable slot 0xB0 is a 4-byte byte
    // getter (`mov al,[ecx+0x30]; ret`), not the color setter these offsets were written for.
    // Hooking it corrupted a hot vfunc and crashed after character select -> refuse trivial getters.
    static bool looksLikeTrivialGetter(uintptr_t fn) {
        if (fn == 0) {
            return true;
        }

        __try {
            const unsigned char* p = (const unsigned char*)fn;
            if (p[0] == 0xC3) return true;
            if ((p[0] == 0x8A || p[0] == 0x8B) && p[3] == 0xC3) return true;
            if (p[0] == 0x48 && p[1] == 0x8B && p[4] == 0xC3) return true;
            if (p[0] == 0x33 && p[1] == 0xC0 && p[2] == 0xC3) return true;
            return false;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            return true;
        }
    }

    bool ChainCylinderTint::hookVtable(uintptr_t vtable) {
        if (m_originalSetColor.count(vtable) != 0) {
            return true;
        }

        auto slot = (uintptr_t*)(vtable + offsets::setColor);
        DWORD oldProtect{};

        if (looksLikeTrivialGetter(*slot)) {
            static bool s_logged = false;
            if (!s_logged) {
                s_logged = true;
                log("[ChainCylinderTint] vtable slot %p is a trivial getter (606.1 layout), not the color setter - refusing to hook", (void*)*slot);
            }
            return false;
        }

        if (!VirtualProtect(slot, sizeof(uintptr_t), PAGE_EXECUTE_READWRITE, &oldProtect)) {
            log("[ChainCylinderTint] Failed to unprotect render entry vtable %p", vtable);
            return false;
        }

        m_originalSetColor[vtable] = *slot;
        *slot = (uintptr_t)&ChainCylinderTint::hookedSetColor;
        VirtualProtect(slot, sizeof(uintptr_t), oldProtect, &oldProtect);

        log("[ChainCylinderTint] Hooked render entry vtable %p (SetColor %p)", vtable, m_originalSetColor[vtable]);

        return true;
    }

    void ChainCylinderTint::setColor(uintptr_t renderEntry, uint32_t rawColor) {
        __try {
            auto original = m_originalSetColor.find(*(uintptr_t*)renderEntry);

            if (original != m_originalSetColor.end()) {
                ((SetColor)original->second)(renderEntry, rawColor);
            }
        }
        __except (EXCEPTION_EXECUTE_HANDLER) {
            // Swallow during shutdown - renderEntry may be dangling.
        }
    }

    void ChainCylinderTint::onCharacterUpdate(uintptr_t character) {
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

        // Fast path: character doesn't have Chain Cylinder on and nothing is tinted or showing the icon.
        if (!state.chainCylinderOn && !anyTinted && !anyShown) {
            return;
        }

        scoped_lock<mutex> _{ m_mutex };

        updateCondition(character, state.renderEntry, state.chainCylinderOn);

        const bool shouldTint = m_isEnabled && state.chainCylinderOn;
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

    void ChainCylinderTint::updateCondition(uintptr_t character, uintptr_t renderEntry, bool chainCylinderOn) {
        if (!m_isConditionLoaded) {
            return;
        }

        auto shouldShow = m_showCondition && chainCylinderOn;
        auto wasShown = m_conditionShown.count(renderEntry) != 0;

        if (!shouldShow && !wasShown) {
            return;
        }

        setCustomConditionVisible(character, renderEntry, chainCylinderCondition, shouldShow);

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

    // 700.2 x64 virtual: this in RCX, raw color in EDX. (The old x86 dummy `edx` filler is gone.)
    void __fastcall ChainCylinderTint::hookedSetColor(uintptr_t renderEntry, uint32_t rawColor) {
        auto self = g_chainCylinderTint;

        if (self == nullptr) {
            return;
        }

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

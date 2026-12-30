#include <cstdint>
#include <cwchar>

#include <Windows.h>

#include <imgui.h>

#include <Scan.hpp>

#include "Log.hpp"
#include "MenuLocalization.hpp"
#include "SkipItemDropAnimation.hpp"

using namespace std;

namespace kanan {
    namespace {
        // G13 client (Renderer2.dll), the animation manager's add. It wraps the .ani file the game read
        // into memory in a CFixedMemoryFile, names it, and hands it to pleione::CAnimation::Read:
        //   lea ecx, [ebp-40h] / call CFixedMemoryFile::CFixedMemoryFile
        //   push 1 / push [ebp+10h] / push [ebp+0Ch] / call CFixedMemoryFile::Open
        //   push [ebp+8] / lea ecx, [ebp-40h] / call CFileBase::SetName
        // Every .ani the game loads comes through it, the item appearance ones too.
        //
        // Re-derived for client release 603.2 (Renderer2.dll, 2026-12-25; it no longer matched the
        // 603.1 bytes: EH frame 0x34, CFixedMemoryFile at [ebp-40h], `and dword ptr [ebp-4], 0` /
        // `xor bl, bl` in place of the 603.1 register spills). Four resource manager template
        // instantiations now share these bytes (603.2: 0x1012df2e, 0x1012e03d, 0x1012e14c,
        // 0x1013de49); we identify the animation one by checking that its call at +0xD6 targets the
        // exported pleione::CAnimation::Read (0x1013c16a - only 0x1013de49 does).
        constexpr auto addAnimationPattern =
            "6A 34 B8 ? ? ? ? E8 ? ? ? ? 8B F1 8D 4D C0 FF 15 ? ? ? ? 83 65 FC 00 8D 4D F0 FF 15 ? ? ? ? "
            "83 65 EC 00 6A 01 FF 75 10 8D 4D C0 FF 75 0C C6 45 FC 01 32 DB FF 15 ? ? ? ? FF 75 08 "
            "8D 4D C0 FF 15 ? ? ? ? FF 75 08 8D 4D F0 FF 15 ? ? ? ? 8B 06 8D 4D F0 51 8B CE FF 50 0C "
            "8D 45 F0 50 8D 45 08 8D 7E 24 50 8B CF E8";
        constexpr uintptr_t readCallOffset = 0xD6;

        // esl::CStringT<wchar_t>: a single pointer. GetSafeContent is what the game itself uses to read
        // one, so the animation's name arrives as a plain string.
        using StringContentFn = const wchar_t* (__thiscall*)(const void* str);
        static StringContentFn g_stringContent{ nullptr };

        // The animations in data/gfx/char/item/anim: item_appear, item_appear02 and their _from_prop
        // variants. Items with no drop animation of their own fall back to these.
        constexpr auto itemAppearAnim = L"item_appear";

        static SkipItemDropAnimation* g_mod{ nullptr };

        // Whether this is one of the item appearance animations. Guarded: a name that isn't a
        // CStringT here would take the game down otherwise.
        static bool isItemAppearAnimation(const void* name) {
            __try {
                auto text = g_stringContent(name);

                return text != nullptr && wcsstr(text, itemAppearAnim) != nullptr;
            }
            __except (EXCEPTION_EXECUTE_HANDLER) {
                return false;
            }
        }
    }

    bool __fastcall SkipItemDropAnimation::addAnimation(void* self, void* edx, const void* name,
        const void* data, uint32_t size, int flag) {
        auto original = g_mod != nullptr && g_mod->m_hook != nullptr
            ? (AddAnimationFn)g_mod->m_hook->getOriginal()
            : nullptr;

        if (original == nullptr) {
            return false;
        }

        if (g_mod->m_isEnabled && name != nullptr && g_stringContent != nullptr && isItemAppearAnimation(name)) {
            // Give the game an animation file that isn't one, the same thing an empty or corrupt
            // .ani does: the animation fails to load, and the item is drawn where it landed with
            // nothing to play, right away.
            static const uint8_t notAnAnimation[4]{ 0, 0, 0, 0 };

            return original(self, name, notAnAnimation, sizeof(notAnAnimation), flag);
        }

        return original(self, name, data, size, flag);
    }

    SkipItemDropAnimation::SkipItemDropAnimation()
        : m_isEnabled{ false },
        m_hook{}
    {
        log("[SkipItemDropAnimation] Entering constructor...");

        g_mod = this;

        if (auto esl = GetModuleHandleA("ESL.dll")) {
            g_stringContent = (StringContentFn)GetProcAddress(esl,
                "?GetSafeContent@?$CStringT@_WVunicode_string_trait@esl@@Vunicode_string_implement@2@@esl@@QBEPB_WXZ");
        }

        if (g_stringContent == nullptr) {
            log("[SkipItemDropAnimation] Failed to find esl::CStringT::GetSafeContent");
        }

        uintptr_t animationAdd{ 0 };
        int candidateCount{ 0 };
        auto renderer2 = GetModuleHandleA("Renderer2.dll");
        auto animationRead = renderer2
            ? (uintptr_t)GetProcAddress(renderer2, "?Read@CAnimation@pleione@@QAE_NPAVCFileBase@esl@@@Z")
            : 0;

        if (animationRead != 0) {
            auto candidate = scan("Renderer2.dll", addAnimationPattern);

            while (candidate) {
                ++candidateCount;

                auto readCall = *candidate + readCallOffset;

                if (*(uint8_t*)readCall == 0xE8 &&
                    readCall + 5 + *(int32_t*)(readCall + 1) == animationRead) {
                    animationAdd = *candidate;
                    break;
                }

                candidate = scan("Renderer2.dll", *candidate + 1, addAnimationPattern);
            }
        }

        if (animationAdd != 0) {
            m_hook = make_unique<FunctionHook>(animationAdd, (uintptr_t)&SkipItemDropAnimation::addAnimation);

            log("[SkipItemDropAnimation] %s the animation add %p", m_hook->isValid() ? "Hooked" : "Failed to hook",
                (void*)animationAdd);
        }
        else if (animationRead == 0) {
            log("[SkipItemDropAnimation] Failed to find pleione::CAnimation::Read in Renderer2.dll");
        }
        else if (candidateCount != 0) {
            log("[SkipItemDropAnimation] Failed to find the animation add (%d pattern hits, none calls CAnimation::Read)",
                candidateCount);
        }
        else {
            log("[SkipItemDropAnimation] Failed to find the animation add");
        }

        log("[SkipItemDropAnimation] Leaving constructor");
    }

    SkipItemDropAnimation::~SkipItemDropAnimation() {
        if (m_hook != nullptr) {
            m_hook->remove();
        }

        g_mod = nullptr;
    }

    void SkipItemDropAnimation::onPatchUI() {
        if (m_hook == nullptr || !m_hook->isValid()) {
            return;
        }

        drawModToggleCheckbox("Skip Item Drop Animation", m_isEnabled);
    }

    void SkipItemDropAnimation::onConfigLoad(const Config& cfg) {
        m_isEnabled = cfg.get<bool>("SkipItemDropAnimation.Enabled").value_or(false);
    }

    void SkipItemDropAnimation::onConfigSave(Config& cfg) {
        cfg.set<bool>("SkipItemDropAnimation.Enabled", m_isEnabled);
    }
}

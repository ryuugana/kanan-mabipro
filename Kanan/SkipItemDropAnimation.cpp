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
        // 700.2 (x64), Renderer2.dll: the animation manager's add. It wraps the .ani file the game
        // read into memory in a CFixedMemoryFile, names it, and hands it to pleione::CAnimation::Read:
        //   lea rcx, [rbp-60h]      / call CFixedMemoryFile::CFixedMemoryFile
        //   lea rcx, [rbp-10h]      / call CStringT::CStringT (default)
        //   mov rdx, data / mov r8d, size / mov r9d, 1 / call CFixedMemoryFile::Open
        //   mov rdx, name / call CFileBase::SetName
        // Every .ani the game loads comes through it, the item appearance ones too.
        //
        // The x86 pattern (a `push 10h / mov eax, cookie / call __EH_prolog` frame around the
        // CFixedMemoryFile calls) is gone in 700.2. The x64 build has the same template with seven
        // instantiations sharing one prologue (the 603.2 build had four):
        //   functions\18016662e_FUN_18016662e.c (394 bytes), one caller.
        // The animation one is identified the same way as before: its call at +0xCF (old +0xD6)
        // targets the exported pleione::CAnimation::Read (0x1800CB41E) - only 0x18016662E does.
        constexpr auto addAnimationPattern =
            "55 41 56 56 57 53 48 81 EC 80 00 00 00 48 8D AC 24 80 00 00 00 48 C7 45 F8 FE FF FF FF "
            "44 89 CB 4D 89 C6 48 89 D7 48 89 CE";
        constexpr uintptr_t readCallOffset = 0xCF;

        // esl::CStringT<wchar_t>: a single pointer. GetSafeContent is what the game itself uses to read
        // one, so the animation's name arrives as a plain string. (700.2 ESL.dll: 0x180002E7E.)
        using StringContentFn = const wchar_t* (*)(const void* str);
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

    // x64: rcx = self, rdx = name (esl::CStringT*), r8 = data, r9d = size, [rsp+28h] = flag.
    bool SkipItemDropAnimation::addAnimation(void* self, const void* name, const void* data,
        uint32_t size, int flag) {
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
                "?GetSafeContent@?$CStringT@_WVunicode_string_trait@esl@@Vunicode_string_implement@2@@esl@@QEBAPEB_WXZ");
        }

        if (g_stringContent == nullptr) {
            log("[SkipItemDropAnimation] Failed to find esl::CStringT::GetSafeContent");
        }

        uintptr_t animationAdd{ 0 };
        int candidateCount{ 0 };
        auto renderer2 = GetModuleHandleA("Renderer2.dll");
        auto animationRead = renderer2
            ? (uintptr_t)GetProcAddress(renderer2, "?Read@CAnimation@pleione@@QEAA_NPEAVCFileBase@esl@@@Z")
            : 0;

        if (animationRead != 0) {
            auto candidate = scan("Renderer2.dll", addAnimationPattern);

            while (candidate) {
                ++candidateCount;

                auto readCall = *candidate + readCallOffset;

                if (*(uint8_t*)readCall == 0xE8 &&
                    (uintptr_t)readCall + 5 + *(int32_t*)(readCall + 1) == animationRead) {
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
            log("[SkipItemDropAnimation] Failed to find the animation add (%d pattern hits, none calls CAnimation::Read)", candidateCount);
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

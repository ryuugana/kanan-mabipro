#pragma once

#include <cstdint>
#include <memory>

#include <FunctionHook.hpp>

#include "Mod.hpp"

namespace kanan {
    // Skips the animation an item plays when it appears on the ground, so items dropped by monsters,
    // production and the player are drawn where they landed right away. The animations are the
    // item_appear ones in data/gfx/char/item/anim.
    class SkipItemDropAnimation : public Mod {
    public:
        SkipItemDropAnimation();
        virtual ~SkipItemDropAnimation();

        std::string getName() override { return "Skip Item Drop Animation"; }

        bool isToggle() const override { return true; }
        void onPatchUI() override;

        void onConfigLoad(const Config& cfg) override;
        void onConfigSave(Config& cfg) override;

    private:
        // Renderer2's animation add: the animation's name and its .ani file's contents read into
        // memory, which CAnimation::Read then parses. Every .ani the game loads comes through it.
        // 700.2 (x64): rcx = self, rdx = name (esl::CStringT*), r8 = data, r9d = size, [rsp+28h] = flag.
        using AddAnimationFn = bool(*)(void* self, const void* name, const void* data,
            uint32_t size, int flag);

        static bool addAnimation(void* self, const void* name, const void* data,
            uint32_t size, int flag);

        bool m_isEnabled;
        std::unique_ptr<FunctionHook> m_hook;
    };
}

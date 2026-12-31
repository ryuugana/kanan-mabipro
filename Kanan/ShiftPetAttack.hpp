#pragma once

#include <cstdint>
#include <memory>

#include <FunctionHook.hpp>

#include "Mod.hpp"

namespace kanan {
    // Keeps Shift+click sending your pet to attack while a skill is loaded. The game only checks for
    // Shift on a plain attack, so with a magic or alchemy skill loaded, Shift+click on an enemy
    // used the skill instead and the cursor showed the skill's icon.
    //
    // 700.2 x64: the controller handlers are __fastcall (controller in RCX, the target as one
    // 64-bit id in RDX for the skill/click/attack handlers, the pick pointer in RDX for the cursor).
    class ShiftPetAttack : public Mod {
    public:
        ShiftPetAttack();
        virtual ~ShiftPetAttack();

        std::string getName() override { return "Shift-Click Pet Attack"; }

        bool isToggle() const override { return true; }
        void onPatchUI() override;

        void onConfigLoad(const Config& cfg) override;
        void onConfigSave(Config& cfg) override;

    private:
        // Whether Shift+clicking this target should send the pet instead of using the loaded skill.
        static bool shouldSendPet(void* controller, uint64_t target);

        // The character controller's handlers (Pleione, all __fastcall): using the loaded skill on
        // a target, clicking a character, and picking the cursor for what's under the mouse.
        static void __fastcall useSkillOn(void* self, uint64_t target);
        static void __fastcall clickCharacter(void* self, uint64_t target, uint8_t flag);
        static int __fastcall cursorFor(void* self, void* pick);

        bool m_isEnabled;
        std::unique_ptr<FunctionHook> m_useSkillHook;
        std::unique_ptr<FunctionHook> m_clickHook;
        std::unique_ptr<FunctionHook> m_cursorHook;
    };
}

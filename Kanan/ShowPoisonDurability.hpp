#pragma once

#include <cstdint>
#include <memory>
#include <vector>

#include <FunctionHook.hpp>
#include <Patch.hpp>

#include "PatchMod.hpp"

namespace kanan {
    // Adds "Poison Durability: N/100" to the description of poisoned items.
    // Ported from AstralWorld's Show Poison Durability.
    //
    // 700.2 x64: core::IItem::IsPoisoned (Standard.dll export) is hooked with a C++ __fastcall hook
    // (the old naked hook replaced the `call GetItemPoison` at its start) and the two `</color>`
    // string loads in the item description builder (Pleione FUN_1803ca8e6) are redirected to this
    // mod's text buffer, allocated within +-2 GB of Pleione.
    class ShowPoisonDurability : public PatchMod {
    public:
        ShowPoisonDurability();
        virtual ~ShowPoisonDurability();

        void onPatchUI() override;

        void onConfigLoad(const Config& cfg) override;
        void onConfigSave(Config& cfg) override;

    private:
        // bool __fastcall(void* item /*rcx*/) - core::IItem::IsPoisoned() const
        static bool __fastcall hookIsPoisoned(void* item);

        bool m_enabled;
        bool m_isAvailable;
        // The `lea rdx,[rip+disp32]` of the "`</color>`" that closes each of the two poison lines in
        // the item description.
        std::vector<Patch> m_patches;
        std::unique_ptr<FunctionHook> m_isPoisonedHook;

        void apply();
    };
}

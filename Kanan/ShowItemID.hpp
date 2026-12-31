#pragma once

#include <cstdint>
#include <memory>

#include <FunctionHook.hpp>
#include <Patch.hpp>

#include "PatchMod.hpp"

namespace kanan {
    // Shows the item's ID in item descriptions (ported from AstralWorld's ShowItemID).
    //
    // 700.2 x64: the item description builder (Pleione FUN_1803ca8e6) is hooked at its entry with a
    // C++ __fastcall hook (to remember the item's DB class id) and the `<color=1>` string load
    // inside it (`lea rdx,[rip+disp32]`) is redirected to this mod's own text buffer (allocated
    // within +-2 GB of Pleione so the 32-bit displacement fits).
    class ShowItemID : public PatchMod {
    public:
        ShowItemID();
        virtual ~ShowItemID();

        void onPatchUI() override;

        void onConfigLoad(const Config& cfg) override;
        void onConfigSave(Config& cfg) override;

    private:
        // __int64 __fastcall(IItem* item /*rcx*/, CString* out /*rdx*/, void* a3 /*r8*/, int a4 /*r9d*/)
        static uintptr_t __fastcall hookItemDescription(void* item, void* out, void* a3, int a4);

        bool m_isEnabled;
        bool m_isReady;
        Patch m_textPatch;
        std::unique_ptr<FunctionHook> m_hook;

        void apply();
    };
}

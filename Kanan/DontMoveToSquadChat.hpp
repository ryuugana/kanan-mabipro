#pragma once

#include <cstdint>
#include <memory>

#include <FunctionHook.hpp>

#include "Mod.hpp"

namespace kanan {
    // Goes to All chat instead of Squad chat: the chat window's channel setter (Pleione.dll) gets
    // channel 8 ("Squad") turned into 0 ("All") before it stores the channel.
    //
    // 700.2 (x64) notes: the old x86 mod patched a `mov [ebx+0x110], edi` in client.exe, which no
    // longer exists (client.exe is a loader stub; the chat window is in Pleione.dll). The setter is
    // now FUN_180456990 (0x180456990): __fastcall (rcx = chat window, edx = channel), it stores the
    // channel at [this+0x1A4] (old x86 +0x110). MabiPro 700.2 only knows channels 0..6 (no squad
    // channel, the setter ignores anything >= 7), so the 8 -> 0 rule from the old mod never fires
    // here; see the TODO in DontMoveToSquadChat.cpp.
    class DontMoveToSquadChat : public Mod {
    public:
        DontMoveToSquadChat();
        virtual ~DontMoveToSquadChat();

        std::string getName() override { return "Don't Move To Squad Chat"; }

        void onUI() override;

        void onConfigLoad(const Config& cfg) override;
        void onConfigSave(Config& cfg) override;

    private:
        // 700.2: __fastcall (rcx = chat window, edx = channel). No edx/this split in x64.
        static void __fastcall setChatChannel(void* chatWindow, uint32_t channel);

        bool m_isEnabled;
        std::unique_ptr<FunctionHook> m_hook;
    };
}

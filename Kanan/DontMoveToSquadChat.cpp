#include <cstdint>

#include <Windows.h>

#include <imgui.h>

#include <Scan.hpp>

#include "Log.hpp"
#include "DontMoveToSquadChat.hpp"

using namespace std;

namespace kanan {
    static DontMoveToSquadChat* g_mod{ nullptr };

    // 700.2 (x64) chat window channel setter, Pleione.dll FUN_180456990 (0x180456990, 434 bytes):
    //   PLI_WindowMainChat::SetChatChannel(this /*rcx*/, channel /*edx*/)
    // Prologue + `mov edi,edx; mov rsi,rcx; cmp [rcx+0x1A4],edx; sete bl` - the channel is stored
    // at [this+0x1A4] (old x86 official store offset +0x110), and the channel tabs live at
    // [this+0x1C0 + channel*8]. 1-of-1 in 700.2 Pleione.dll.
    //
    // The old x86 mod overwrote the store site in client.exe with a hand-written jmp to injected
    // x86 code (`cmp edi,8; jne; xor edi,edi; mov [ebx+110],edi; jmp back`). In x64 the store sits
    // inside a frame-pointer prologue, so the whole function is detoured instead and the channel
    // argument is rewritten before the original runs.
    constexpr auto g_setChannelPattern =
        "55 41 56 56 57 53 48 83 EC 40 48 8D 6C 24 40 48 C7 45 F8 FE FF FF FF "
        "89 D7 48 89 CE 39 91 A4 01 00 00 0F 94 C3";

    DontMoveToSquadChat::DontMoveToSquadChat()
        : m_isEnabled{ false },
        m_hook{}
    {
        g_mod = this;

        auto address = scan("Pleione.dll", g_setChannelPattern);

        if (address) {
            m_hook = make_unique<FunctionHook>(*address, (uintptr_t)&DontMoveToSquadChat::setChatChannel);

            log("[DontMoveToSquadChat] %s the chat channel setter %p", m_hook->isValid() ? "Hooked" : "Failed to hook", (void*)*address);
        }
        else {
            log("[DontMoveToSquadChat] Failed to find the chat channel setter.");
        }
    }

    DontMoveToSquadChat::~DontMoveToSquadChat() {
        if (m_hook != nullptr) {
            m_hook->remove();
        }

        g_mod = nullptr;
    }

    void __fastcall DontMoveToSquadChat::setChatChannel(void* chatWindow, uint32_t channel) {
        auto original = (decltype(setChatChannel)*)g_mod->m_hook->getOriginal();

        // TODO(x64): MabiPro 700.2 only has channels 0..6 (Default, Party, Whisper, Guild, Trade,
        // System, ...; the EChatChannel name table in FUN_1804ba2ac stops at 6 and FUN_180456990
        // drops anything >= 7), so "squad" (channel 8 in the official client) never reaches this
        // setter and the old rule below can never fire. The port keeps the old behaviour (8 -> 0);
        // if the wanted behaviour is "party/auto-switch never moves my chat tab", change this to
        // force channel = 0 unconditionally while enabled.
        if (g_mod != nullptr && g_mod->m_isEnabled && channel == 8) {
            channel = 0;
        }

        original(chatWindow, channel);
    }

    void DontMoveToSquadChat::onUI() {
        if (m_hook == nullptr || !m_hook->isValid()) {
            return;
        }

        if (ImGui::TreeNode("Don't Move To Squad Chat")) {
            ImGui::TextWrapped("Goes to All chat instead of Squad chat.");
            ImGui::Spacing();
            ImGui::Checkbox("Enabled##DontMoveToSquadChat", &m_isEnabled);
            ImGui::TextDisabled("MabiPro 700.2 has no Squad channel, so this has nothing to replace yet.");

            ImGui::TreePop();
        }
    }

    void DontMoveToSquadChat::onConfigLoad(const Config& cfg) {
        m_isEnabled = cfg.get<bool>("DontMoveToSquadChat.Enabled").value_or(false);
    }

    void DontMoveToSquadChat::onConfigSave(Config& cfg) {
        cfg.set<bool>("DontMoveToSquadChat.Enabled", m_isEnabled);
    }
}

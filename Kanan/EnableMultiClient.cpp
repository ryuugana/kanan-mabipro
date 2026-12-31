#include <imgui.h>

#include "Log.hpp"
#include "EnableMultiClient.hpp"

using namespace std;

namespace kanan {
    // TODO(x64): Enable Multi-Client is not available on the 700.2 (x64) MabiPro client - the
    // single-instance mutex the old mod released does not exist here (see the header comment for
    // the evidence). The whole mod body is left out instead of guessing an anchor: nothing in the
    // client module set (Client.exe, Pleione, Standard, ESL, Renderer2, Mint, EXL, Oasis, Skill)
    // imports CreateMutex/OpenMutex/FindWindow for an instance check, and the old pattern
    // `B9 ? ? ? ? E8 ? ? ? ? 84 C0 74 ? 8B 0D ? ? ? ? 8D 45 C0` matches nothing in 606.1 or 700.2.
    // The only thing that limits extra instances is the external launcher (Mabinogi.exe), which
    // is outside the client.
    //
    // Kept as an empty mod so the mod list entry / config key ("EnableMultiClient.Enabled") stay valid.
    EnableMultiClient::EnableMultiClient()
        : m_isEnabled{ false }
    {
        log("[EnableMultiClient] Not available on the 700.2 x64 client (no client-side single-instance mutex).");
    }

    void EnableMultiClient::onUI() {
        // TODO(x64): show the "unavailable" note once the mod list is ported; the old UI drove the
        // handle-release path (m_handlePtr) that no longer exists.
        ImGui::TextDisabled("Multi-Client is not supported on the 700.2 x64 client.");
    }

    void EnableMultiClient::onConfigLoad(const Config& cfg) {
        m_isEnabled = cfg.get<bool>("EnableMultiClient.Enabled").value_or(false);
    }

    void EnableMultiClient::onConfigSave(Config& cfg) {
        cfg.set<bool>("EnableMultiClient.Enabled", m_isEnabled);
    }
}

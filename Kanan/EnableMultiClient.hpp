#pragma once

#include <Windows.h>

#include "Mod.hpp"

namespace kanan {
    // TODO(x64): Enable Multi-Client cannot be re-anchored on the 700.2 (x64) MabiPro client.
    //
    // The old x86 mod scanned client.exe for the official client's single-instance mutex creation
    // (`B9 ? ? ? ? E8 ? ? ? ? 84 C0 74 ? 8B 0D ? ? ? ? 8D 45 C0`: mov ecx,<name>; call CreateMutex;
    // test al,al; je; mov ecx,[handle global]) and, when enabled, released that mutex handle
    // (SetHandleInformation + CloseHandle). That code was never in MabiPro: the pattern matches
    // neither the 606.1 nor the 700.2 binaries (client.exe is a ~100 KB loader stub), and no module
    // in the client imports CreateMutex/OpenMutex/FindWindow for a single-instance check (the only
    // CreateMutex is ESL.dll's own loader lock "ESL_DL_Mutex"). What limits second instances is the
    // external launcher (Mabinogi.exe), which is not part of the client we patch.
    //
    // The class is kept so the mod list and its config key stay valid; it does nothing.
    class EnableMultiClient : public Mod {
    public:
        EnableMultiClient();

        void onUI() override;

        void onConfigLoad(const Config& cfg) override;
        void onConfigSave(Config& cfg) override;

    private:
        bool m_isEnabled;
    };
}

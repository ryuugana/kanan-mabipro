#include <WinSock2.h>

#include <imgui.h>

#include "Log.hpp"
#include "DisableNagle.hpp"

using namespace std;

namespace kanan {
    static DisableNagle* g_disableNagle;

    DisableNagle::DisableNagle()
        : m_isEnabled{ false },
        m_hook{ nullptr }
    {
        log("Entering DisableNagle constructor.");

        auto ws2_32 = LoadLibrary(L"ws2_32.dll");

        if (ws2_32 == nullptr) {
            log("Failed to get address of ws2_32.dll");
            return;
        }

        auto socketAddress = GetProcAddress(ws2_32, "socket");

        if (socketAddress == nullptr) {
            log("Failed to get address of ws2_32.socket");
            return;
        }

        g_disableNagle = this;
        m_hook = make_unique<FunctionHook>((uintptr_t)socketAddress, (uintptr_t)&DisableNagle::socket);

        if (m_hook->isValid()) {
            log("Successfully hooked ws2_32.socket");
        }
        else {
            log("Failed to hook ws2_32.socket");
        }

        log("Leaving DisableNagle constructor.");
    }

    void DisableNagle::onUI() {
        if (ImGui::TreeNode("Disable Nagle")) {
            ImGui::TextWrapped("Nagle's algorithm conserves network bandwidth by grouping small data packets together,"
                "but this creates a ~200 ms increase in latency in real-time applications."
                "While most modern games automatically bypass this feature,"
                "manually disabling it is necessary for games like Mabinogi to achieve faster response times.\n\n"
                "Disabling Nagle's algorithm will reduce apparent lag to the server.");
            ImGui::Dummy(ImVec2{ 10.0f, 10.0f });
            ImGui::Checkbox("Disable Nagle Algorithm", &m_isEnabled);
            ImGui::TreePop();
        }
    }

    void DisableNagle::onConfigLoad(const Config& cfg) {
        m_isEnabled = cfg.get<bool>("DisableNagle.Enabled").value_or(false);
    }

    void DisableNagle::onConfigSave(Config& cfg) {
        cfg.set<bool>("DisableNagle.Enabled", m_isEnabled);
    }

    SOCKET WSAAPI DisableNagle::socket(int af, int type, int protocol) {
        auto dn = g_disableNagle;

        auto originalSocket = (decltype(socket)*)dn->m_hook->getOriginal();
        auto result = originalSocket(af, type, protocol);

        // TCP_NODELAY only exists for TCP sockets; the game also opens UDP/raw sockets, which used
        // to fail here and log "Failed to disable nagle 0!".
        if (dn->m_isEnabled && result != INVALID_SOCKET && type == SOCK_STREAM &&
            (protocol == 0 || protocol == IPPROTO_TCP))
        {
            int nodelay = 1;

            if (setsockopt(result, IPPROTO_TCP, TCP_NODELAY, (const char*)&nodelay, sizeof(nodelay)) == 0) {
                log("Nagle disabled successfully.");
            }
            else {
                log("Failed to disable nagle (WSA error %d)!", WSAGetLastError());
            }
        }

        return result;
    }
}

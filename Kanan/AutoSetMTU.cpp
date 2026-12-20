#include <WinSock2.h>
#include <WS2tcpip.h>

#include <algorithm>
#include <thread>

#include <Windows.h>
#include <intrin.h>

#include <imgui.h>

#include <Scan.hpp>
#include <String.hpp>

#include "Log.hpp"
#include "AutoSetMTU.hpp"

using namespace std;

namespace kanan {
    static AutoSetMTU* g_autoSetMTU{ nullptr };

    AutoSetMTU::AutoSetMTU()
        : m_isEnabled{ false },
        m_interface{ "" },
        m_lowMTU{ 0 },
        m_normalMTU{ 0 },
        m_hook{}
    {
        log("Entering AutoSetMTU constructor.");

        // The game makes its login and channel connections through Winsock's connect, called from
        // ESL.dll (ws2_32) and EXL.dll (wsock32, which forwards to ws2_32). Hooking connect itself
        // keeps working across client rebuilds, unlike the old Client.exe signature (MabiPro's
        // Client.exe no longer has that function at all).
        auto ws2_32 = LoadLibraryW(L"ws2_32.dll");
        auto connectAddress = ws2_32 != nullptr ? GetProcAddress(ws2_32, "connect") : nullptr;

        if (connectAddress != nullptr) {
            g_autoSetMTU = this;
            m_hook = make_unique<FunctionHook>((uintptr_t)connectAddress, (uintptr_t)&AutoSetMTU::hookedConnect);

            if (m_hook->isValid()) {
                log("Hooked ws2_32.connect for the game's connections.");
            }
            else {
                log("Failed to hook ws2_32.connect.");
            }
        }
        else {
            log("Failed to find ws2_32.connect.");
        }

        log("Leaving AutoSetMTU constructor.");
    }

    void AutoSetMTU::onUI() {
        if (ImGui::TreeNode("Auto Set MTU")) {
            ImGui::Text("This mod automatically sets your MTU when you login or change channels.");
            ImGui::Text("This can result in a more responsive connection with the game server, reducing apparent lag.");
            ImGui::Dummy(ImVec2{ 10.0f, 10.0f });
            ImGui::Text("To see what your interfaces are called, open a command prompt and type:");
            ImGui::Text("    netsh interface ipv4 show config");
            ImGui::Dummy(ImVec2{ 10.0f, 10.0f });
            ImGui::Checkbox("Auto Set MTU", &m_isEnabled);
            ImGui::InputText("Interface", m_interface.data(), m_interface.size());
            ImGui::SliderInt("Lowered MTU", &m_lowMTU, 0, 1500);
            ImGui::SliderInt("Normal MTU", &m_normalMTU, 0, 1500);
            ImGui::TreePop();
        }
    }

    void AutoSetMTU::onConfigLoad(const Config& cfg) {
        m_isEnabled = cfg.get<bool>("AutoSetMTU.Enabled").value_or(false);
        auto interface1 = cfg.get("AutoSetMTU.Interface").value_or("Ethernet");
        m_lowMTU = cfg.get<int>("AutoSetMTU.LoweredMTU").value_or(386);
        m_normalMTU = cfg.get<int>("AutoSetMTU.NormalMTU").value_or(1500);

        strcpy_s(m_interface.data(), m_interface.size(), interface1.c_str());
    }

    void AutoSetMTU::onConfigSave(Config& cfg) {
        cfg.set<bool>("AutoSetMTU.Enabled", m_isEnabled);
        cfg.set("AutoSetMTU.Interface", string{ m_interface.data() });
        cfg.set<int>("AutoSetMTU.LoweredMTU", m_lowMTU);
        cfg.set<int>("AutoSetMTU.NormalMTU", m_normalMTU);
    }

    optional<DWORD> AutoSetMTU::runProcess(const string& name, const string& params) {
        auto commandLine = widen(name + " " + params);
        STARTUPINFO startupInfo{};
        PROCESS_INFORMATION processInfo{};

        startupInfo.cb = sizeof(startupInfo);

        if (CreateProcess(nullptr, (LPWSTR)commandLine.c_str(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW | NORMAL_PRIORITY_CLASS, nullptr, nullptr, &startupInfo, &processInfo) == FALSE) {
            log("Failed to CreateProcess for %s %s", name.c_str(), params.c_str());
            return {};
        }

        auto processHandle = processInfo.hProcess;
        DWORD exitCode{ 0 };
        optional<DWORD> result{};

        CloseHandle(processInfo.hThread);

        if (WaitForSingleObject(processHandle, 5000) != WAIT_OBJECT_0) {
            log("Failed to wait for %s %s", name.c_str(), params.c_str());
        }
        else if (GetExitCodeProcess(processHandle, &exitCode) == FALSE) {
            log("Failed to get the exit code for %s %s", name.c_str(), params.c_str());
        }
        else {
            result = exitCode;
        }

        CloseHandle(processHandle);

        return result;
    }

    // True when the caller is the game's own networking (ESL.dll or EXL.dll) connecting to a remote
    // (non-loopback) server, i.e. login and channel connections, and not Kanan's own local bridges or
    // Windows components (WinINet, etc.).
    static bool isGameServerConnect(void* returnAddress, const void* nameRaw, int namelen) {
        auto name = (const sockaddr*)nameRaw;

        if (name == nullptr || namelen < (int)sizeof(sockaddr_in)) {
            return false;
        }

        if (name->sa_family == AF_INET) {
            auto in = (const sockaddr_in*)name;

            if ((ntohl(in->sin_addr.s_addr) >> 24) == 127) {
                return false;
            }
        }
        else if (name->sa_family == AF_INET6) {
            if (namelen < (int)sizeof(sockaddr_in6) || IN6_IS_ADDR_LOOPBACK(&((const sockaddr_in6*)name)->sin6_addr)) {
                return false;
            }
        }
        else {
            return false;
        }

        HMODULE caller{ nullptr };

        if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
            (LPCWSTR)returnAddress, &caller) || caller == nullptr)
        {
            return false;
        }

        return caller == GetModuleHandleW(L"ESL.dll") || caller == GetModuleHandleW(L"EXL.dll");
    }

    int __stdcall AutoSetMTU::hookedConnect(uintptr_t s, const void* name, int namelen) {
        auto mtu = g_autoSetMTU;
        using ConnectFn = int(WSAAPI*)(SOCKET, const sockaddr*, int);
        auto originalConnect = (ConnectFn)mtu->m_hook->getOriginal();

        auto isEnabled = mtu->m_isEnabled && isGameServerConnect(_ReturnAddress(), name, namelen);
        auto interface1 = string{ mtu->m_interface.data() };
        auto connection = 0;

        // Lower the MTU if we are enabled. This has to finish before the connection is made, as
        // that's when its packet size is settled.
        if (isEnabled) {
            scoped_lock _{ mtu->m_netshMutex };

            connection = ++mtu->m_connection;

            if (mtu->runProcess("netsh.exe", "interface ipv4 set subinterface \"" + interface1 + "\" mtu=" + to_string(mtu->m_lowMTU) + " store=persistent")) {
                log("Lowered MTU successfully.");
            }
        }

        // Make the connection, keeping connect's own error for the caller.
        auto result = originalConnect((SOCKET)s, (const sockaddr*)name, namelen);
        auto error = WSAGetLastError();

        // Restore the MTU to normal now that the connection has been created, on its own thread so
        // the game doesn't wait for it.
        if (isEnabled) {
            thread{ [mtu, interface1, connection, normalMTU = to_string(mtu->m_normalMTU)] {
                scoped_lock _{ mtu->m_netshMutex };

                // A newer connection lowered it again and restores it itself.
                if (connection != mtu->m_connection) {
                    return;
                }

                if (mtu->runProcess("netsh.exe", "interface ipv4 set subinterface \"" + interface1 + "\" mtu=" + normalMTU + " store=persistent")) {
                    log("Restored MTU successfully.");
                }
            } }.detach();
        }

        WSASetLastError(error);

        return result;
    }
}

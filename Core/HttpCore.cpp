#include <windows.h>
#include <wincrypt.h>
#include <winhttp.h>
#include <iostream>
#include <string>
#include <vector>

#include "HttpCore.hpp"
#include "json.hpp"

#pragma comment(lib, "winhttp.lib")

using nlohmann::json;

namespace kanan
{
    std::string winHttpGet(const wchar_t* host, const wchar_t* path, DWORD port) {
        std::string result;
        HINTERNET hSession = WinHttpOpen(L"KananCore", WINHTTP_ACCESS_TYPE_DEFAULT_PROXY,
            WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
        if (!hSession) return result;

        HINTERNET hConnect = WinHttpConnect(hSession, host, port, 0);
        if (!hConnect) { WinHttpCloseHandle(hSession); return result; }

        HINTERNET hRequest = WinHttpOpenRequest(hConnect, L"GET", path, NULL,
            WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, WINHTTP_FLAG_SECURE);
        if (!hRequest) {
            WinHttpCloseHandle(hConnect);
            WinHttpCloseHandle(hSession);
            return result;
        }

        // Optional: add auth header
        // std::wstring header = L"Authorization: Bearer YOUR_TOKEN\r\n";
        // WinHttpAddRequestHeaders(hRequest, header.c_str(), (DWORD)header.size(), WINHTTP_ADDREQ_FLAG_ADD);

        WinHttpSendRequest(hRequest, WINHTTP_NO_ADDITIONAL_HEADERS, 0, NULL, 0, 0, 0);
        WinHttpReceiveResponse(hRequest, NULL);

        DWORD dwSize = 0;
        do {
            dwSize = 0;
            WinHttpQueryDataAvailable(hRequest, &dwSize);
            if (dwSize == 0) break;

            std::vector<char> buffer(dwSize);
            DWORD dwDownloaded = 0;
            WinHttpReadData(hRequest, buffer.data(), dwSize, &dwDownloaded);
            result.append(buffer.data(), dwDownloaded);
        } while (dwSize > 0);

        WinHttpCloseHandle(hRequest);
        WinHttpCloseHandle(hConnect);
        WinHttpCloseHandle(hSession);
        return result;
    }

    std::string GetKananRelease() {
        // Fetch GitHub API for latest release
        std::string json = winHttpGet(L"api.github.com", L"/repos/ryuugana/kanan-mabipro/releases/latest");
        if (json.empty()) {
            std::cout << "Request failed." << std::endl;
            return "";
        }

        return json;
    }

    std::string GetKananReleaseHash(std::string assetName) {
        std::string hash = "";
        try
        {
            std::string kananReleaseString = GetKananRelease();
            if (kananReleaseString.empty()) {
                return hash;
            }
            json j = json::parse(kananReleaseString);
            if (!j.is_object()) {
                return hash;
            }

            if (j.count("name") != 0 && j["name"].is_string()) {
                std::cout << j["name"].get<std::string>() << std::endl;
            }

            if (j.count("assets") != 0 && j["assets"].is_array()) {
                for (const auto& asset : j["assets"]) {
                    if (asset.is_object() &&
                        asset.count("name") != 0 && asset["name"].is_string() &&
                        asset["name"].get<std::string>() == assetName &&
                        asset.count("digest") != 0 && asset["digest"].is_string())
                    {
                        hash = asset["digest"].get<std::string>();
                        break;
                    }
                }
            }
        }
        catch (const std::exception& e)
        {
            std::cout << "Failed to get Kanan release hash: " << e.what() << std::endl;
        }

        if (!hash.empty())
        {
            auto colon = hash.find(':');
            return colon != std::string::npos ? hash.substr(colon + 1) : hash;
        }

        return hash;
    }
}
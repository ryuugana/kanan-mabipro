#include <cstdarg>
#include <fstream>
#include <string>
#include <thread>

#include <Windows.h>

#include <json.hpp>
#include <String.hpp>

#include "Log.hpp"
#include "MabiProVersion.hpp"
#include "Version.h"

using namespace std;
using nlohmann::json;

namespace kanan {
    static string format(const char* text, ...) {
        va_list args{};

        va_start(args, text);
        auto result = formatString(text, args);
        va_end(args);

        return result;
    }

    string getMabiProRelease(const string& gameFolder) {
        ifstream file{ gameFolder + "/.mabipro/installed.json" };

        if (!file) {
            return {};
        }

        try {
            json manifest{};
            file >> manifest;

            auto release = manifest.find("release");

            if (release != manifest.end() && release->is_string()) {
                return release->get<string>();
            }
        }
        catch (...) {
        }

        return {};
    }

    void checkMabiProVersion(const string& gameFolder) {
        auto release = getMabiProRelease(gameFolder);

        if (release.empty()) {
            log("[MabiProVersion] Couldn't read the MabiPro release from .mabipro/installed.json; skipping the version check.");
            return;
        }

        if (release == mabiProRelease) {
            log("[MabiProVersion] MabiPro client %s matches the version this build was updated for.", release.c_str());
            return;
        }

        log("[MabiProVersion] MabiPro client %s is not the version this build was updated for (%s) - Kanan may have issues until it is updated.",
            release.c_str(), mabiProRelease);

        auto text = widen(format(
            "Kanan has not been updated for the current version of MabiPro (%s).\n\n"
            "This build of Kanan was updated for MabiPro %s, so some mods may not work or may cause issues.\n\n"
            "Check https://github.com/ryuugana/kanan-mabipro for a Kanan update.",
            release.c_str(), mabiProRelease));

        // Shown on its own thread so the game keeps starting. It waits for the game's window and is
        // owned by it: an ownerless popup made before the window exists ends up behind it, while an
        // owned popup stays above the game and stops the game taking input until it is read.
        thread{ [text] {
            HWND game{ nullptr };

            for (int i = 0; i < 600 && game == nullptr; ++i) {
                game = FindWindowW(L"Mabinogi", nullptr);

                if (game == nullptr) {
                    Sleep(100);
                }
            }

            MessageBoxW(game, text.c_str(), L"Kanan", MB_OK | MB_ICONWARNING | MB_TOPMOST | MB_SETFOREGROUND);
        } }.detach();
    }
}

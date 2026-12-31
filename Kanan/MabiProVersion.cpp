#include <cstdarg>
#include <fstream>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include <Windows.h>

#include <Config.hpp>
#include <json.hpp>
#include <String.hpp>

#include "Log.hpp"
#include "MabiProVersion.hpp"
#include "MabiProRelease.h"

using namespace std;
using nlohmann::json;

namespace kanan {
    // Config key holding the MabiPro release the warning was ignored for (e.g. "604.0").
    static const char* const ignoredReleaseKey = "MabiProVersion.IgnoredRelease";

    // Button ids of the warning dialog. The Ignore button must not use IDCANCEL, or Esc would ignore.
    static constexpr WORD ignoreButtonId = 0x1001;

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

    // The config Kanan loads: the profile named by KananConfigs/selected.txt, or config.txt when
    // that is empty, "Default", or its file is missing.
    static string activeConfigPath(const string& gameFolder) {
        const string configsDir = gameFolder + "/KananConfigs";
        string profile{};

        if (ifstream selected{ configsDir + "/selected.txt" }) {
            getline(selected, profile);

            while (!profile.empty() && (profile.back() == '\r' || profile.back() == ' ' || profile.back() == '\t')) {
                profile.pop_back();
            }
        }

        if (!profile.empty() && profile != "Default") {
            auto profilePath = configsDir + "/" + profile + ".txt";

            if (ifstream probe{ profilePath }) {
                return profilePath;
            }
        }

        return gameFolder + "/config.txt";
    }

    static string readConfigValue(const string& path, const string& key) {
        Config cfg{ path };

        return cfg.get(key).value_or("");
    }

    // Sets key=value in a config file, leaving the other lines and their line endings as they are.
    static bool writeConfigValue(const string& path, const string& key, const string& value) {
        string text{};

        {
            ifstream in{ path, ios::binary };

            if (in) {
                ostringstream ss{};
                ss << in.rdbuf();
                text = ss.str();
            }
        }

        const string prefix = key + "=";
        const string entry = key + "=" + value;
        string out{};
        size_t pos = 0;
        bool replaced = false;

        while (pos < text.size()) {
            auto end = text.find('\n', pos);

            if (end == string::npos) {
                end = text.size();
            }
            else {
                ++end;
            }

            auto line = text.substr(pos, end - pos);
            auto content = line;

            while (!content.empty() && (content.back() == '\n' || content.back() == '\r')) {
                content.pop_back();
            }

            if (content.rfind(prefix, 0) == 0) {
                out += entry + line.substr(content.size());
                replaced = true;
            }
            else {
                out += line;
            }

            pos = end;
        }

        if (!replaced) {
            if (!out.empty() && out.back() != '\n') {
                out += "\r\n";
            }

            out += entry + "\r\n";
        }

        ofstream file{ path, ios::binary | ios::trunc };

        if (!file) {
            return false;
        }

        file.write(out.data(), (streamsize)out.size());

        return file.good();
    }

    // An in-memory dialog template (DLGTEMPLATE): a static text and two buttons, OK and the
    // Ignore button. MessageBoxW only has its fixed button sets, so the warning is a small dialog.
    struct DialogTemplate {
        vector<BYTE> bytes{};

        template <typename T>
        void put(T value) {
            auto p = reinterpret_cast<const BYTE*>(&value);

            bytes.insert(bytes.end(), p, p + sizeof(T));
        }

        void putStr(const wstring& s) {
            auto p = reinterpret_cast<const BYTE*>(s.c_str());

            bytes.insert(bytes.end(), p, p + (s.size() + 1) * sizeof(wchar_t));
        }

        void align() {
            while (bytes.size() % 4 != 0) {
                bytes.push_back(0);
            }
        }

        void putItem(DWORD style, short x, short y, short cx, short cy, WORD id, WORD classAtom, const wstring& text) {
            put<DWORD>(style);
            put<DWORD>(0);
            put<short>(x);
            put<short>(y);
            put<short>(cx);
            put<short>(cy);
            put<WORD>(id);
            put<WORD>(0xFFFF);
            put<WORD>(classAtom);   // 0x0080 = Button, 0x0082 = Static
            putStr(text);
            put<WORD>(0);           // no creation data
            align();
        }
    };

    static INT_PTR CALLBACK warningDialogProc(HWND dlg, UINT message, WPARAM wParam, LPARAM lParam) {
        static int foregroundAttempts{ 0 };

        switch (message) {
            case WM_INITDIALOG:
                // Take the foreground once the game's window, created and activated around the same
                // time, has settled; keep trying for a few seconds in case it takes it back.
                foregroundAttempts = 0;
                SetTimer(dlg, 1, 250, nullptr);
                return TRUE;

            case WM_TIMER:
            {
                if (foregroundAttempts++ > 40) {
                    KillTimer(dlg, 1);
                    return TRUE;
                }

                if (GetForegroundWindow() != dlg) {
                    // Plain SetForegroundWindow is refused across threads (the game's window is the
                    // foreground window, owned by another thread): attach to that thread and bring
                    // the dialog to the top first.
                    auto foreground = GetForegroundWindow();
                    auto foregroundThread = foreground != nullptr ? GetWindowThreadProcessId(foreground, nullptr) : 0;
                    auto thisThread = GetCurrentThreadId();
                    bool attached = foregroundThread != 0 && foregroundThread != thisThread &&
                        AttachThreadInput(thisThread, foregroundThread, TRUE) != FALSE;

                    keybd_event(VK_MENU, 0, 0, 0);
                    keybd_event(VK_MENU, 0, KEYEVENTF_KEYUP, 0);
                    BringWindowToTop(dlg);
                    SetActiveWindow(dlg);
                    SetForegroundWindow(dlg);
                    SetFocus(GetDlgItem(dlg, IDOK));

                    if (attached) {
                        AttachThreadInput(thisThread, foregroundThread, FALSE);
                    }
                }

                return TRUE;
            }

            case WM_COMMAND:
                switch (LOWORD(wParam)) {
                    case IDOK:
                        EndDialog(dlg, IDOK);
                        return TRUE;

                    case ignoreButtonId:
                        EndDialog(dlg, ignoreButtonId);
                        return TRUE;

                    case IDCANCEL:
                    case IDCLOSE:
                        // Esc / the dialog's close button: close without ignoring.
                        EndDialog(dlg, IDOK);
                        return TRUE;
                }

                return TRUE;

            case WM_CLOSE:
                EndDialog(dlg, IDOK);
                return TRUE;
        }

        return FALSE;
    }

    // Returns true when the user chose the Ignore button.
    static bool showMabiProWarning(HWND owner, const wstring& text, const wstring& ignoreLabel) {
        DialogTemplate t{};

        t.put<DWORD>((DWORD)(WS_POPUP | WS_CAPTION | WS_SYSMENU | DS_MODALFRAME | DS_SETFONT | DS_CENTER));
        t.put<DWORD>((DWORD)WS_EX_DLGMODALFRAME);
        t.put<WORD>(3);                                         // cdit
        t.put<short>(0);
        t.put<short>(0);
        t.put<short>(340);                                      // cx
        t.put<short>(132);                                      // cy
        t.put<WORD>(0);                                         // no menu
        t.put<WORD>(0);                                         // default dialog class
        t.putStr(L"Kanan");
        t.put<WORD>(9);                                         // font size, points
        t.putStr(L"MS Shell Dlg");
        t.align();

        t.putItem((DWORD)(WS_CHILD | WS_VISIBLE | SS_LEFT | SS_NOPREFIX), 8, 8, 324, 78, 0xFFFF, 0x0082, text);
        t.putItem((DWORD)(WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_DEFPUSHBUTTON), 186, 104, 50, 14, IDOK, 0x0080, L"OK");
        t.putItem((DWORD)(WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_PUSHBUTTON), 242, 104, 90, 14, ignoreButtonId, 0x0080, ignoreLabel);

        auto result = DialogBoxIndirectParamW(GetModuleHandleW(nullptr),
            reinterpret_cast<LPCDLGTEMPLATEW>(t.bytes.data()), owner, warningDialogProc, 0);

        if (result == -1) {
            log("[MabiProVersion] Failed to show the version warning dialog (error %lu)", GetLastError());
            return false;
        }

        return result == ignoreButtonId;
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

        auto configPath = activeConfigPath(gameFolder);

        if (readConfigValue(configPath, ignoredReleaseKey) == release) {
            log("[MabiProVersion] MabiPro client %s is not the version this build was updated for (%s); warning ignored for this version (%s).",
                release.c_str(), mabiProRelease, ignoredReleaseKey);
            return;
        }

        log("[MabiProVersion] MabiPro client %s is not the version this build was updated for (%s) - Kanan may have issues until it is updated.",
            release.c_str(), mabiProRelease);

        auto text = widen(format(
            "Kanan has not been updated for the current version of MabiPro (%s).\n\n"
            "This build of Kanan was updated for MabiPro %s, so some mods may not work or may cause issues.\n\n"
            "Ignore for %s stops this warning for this MabiPro version; a newer version warns again.\n\n"
            "Check https://github.com/ryuugana/kanan-mabipro for a Kanan update.",
            release.c_str(), mabiProRelease, release.c_str()));
        auto ignoreLabel = widen(format("Ignore for %s", release.c_str()));

        // Shown on its own thread so the game keeps starting. It waits for the game's window and is
        // owned by it, so the warning stays above the game and the game takes no input until it is
        // answered. Choosing Ignore saves the release in the config, so the warning stays off for
        // this release only.
        thread{ [text, ignoreLabel, release, configPath] {
            HWND game{ nullptr };

            for (int i = 0; i < 600 && game == nullptr; ++i) {
                game = FindWindowW(L"Mabinogi", nullptr);

                if (game == nullptr) {
                    Sleep(100);
                }
            }

            if (!showMabiProWarning(game, text, ignoreLabel)) {
                return;
            }

            if (writeConfigValue(configPath, ignoredReleaseKey, release)) {
                log("[MabiProVersion] Warning ignored for MabiPro %s (%s in %s)", release.c_str(), ignoredReleaseKey, configPath.c_str());
            }
            else {
                log("[MabiProVersion] Failed to save the ignored MabiPro version to %s", configPath.c_str());
            }
        } }.detach();
    }
}

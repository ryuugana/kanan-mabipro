#include <Windows.h>

#include <String.hpp>

#include "Log.hpp"
#include "Kanan.hpp"
#include "DisplayScaling.hpp"
#include "CrashDiagnostics.hpp"
#include "MabiProVersion.hpp"

using namespace std;
using namespace kanan;

HINSTANCE mHinstDLL = 0;

// Kanan's files (config, log, patches) are in the game's folder.
static string gameFolder() {
    wchar_t gamePath[MAX_PATH]{};

    GetModuleFileNameW(nullptr, gamePath, MAX_PATH);

    auto path = narrow(gamePath);

    return path.substr(0, path.find_last_of("\\/"));
}

// On x64 the DLL is the version.dll proxy in the game folder (the game's ESL.dll imports
// GetFileVersionInfoSizeW/GetFileVersionInfoW/VerQueryValueW from it). Like the old dsound
// proxy build, the real system DLL is loaded by full path from %WINDIR%\System32 and our
// exports call through it — nothing has to be copied or renamed next to the game.
#ifdef _WIN64
namespace {
    using GetFileVersionInfoSizeWFn = DWORD(WINAPI*)(LPCWSTR, LPDWORD);
    using GetFileVersionInfoWFn = BOOL(WINAPI*)(LPCWSTR, DWORD, DWORD, LPVOID);
    using VerQueryValueWFn = BOOL(WINAPI*)(LPCVOID, LPCWSTR, LPVOID*, PUINT);

    GetFileVersionInfoSizeWFn g_sysGetFileVersionInfoSizeW{ nullptr };
    GetFileVersionInfoWFn g_sysGetFileVersionInfoW{ nullptr };
    VerQueryValueWFn g_sysVerQueryValueW{ nullptr };

    void loadSystemVersionDll() {
        if (g_sysGetFileVersionInfoSizeW != nullptr) {
            return;
        }
        wchar_t path[MAX_PATH]{};
        if (GetSystemDirectoryW(path, MAX_PATH) == 0 || wcslen(path) + 14 >= MAX_PATH) {
            return;
        }
        wcscat_s(path, L"\\version.dll");
        // A full path loads the real System32 DLL, not this module (whose name is version.dll).
        HMODULE mod = LoadLibraryW(path);
        if (mod == nullptr) {
            return;
        }
        g_sysGetFileVersionInfoSizeW = (GetFileVersionInfoSizeWFn)GetProcAddress(mod, "GetFileVersionInfoSizeW");
        g_sysGetFileVersionInfoW = (GetFileVersionInfoWFn)GetProcAddress(mod, "GetFileVersionInfoW");
        g_sysVerQueryValueW = (VerQueryValueWFn)GetProcAddress(mod, "VerQueryValueW");
    }
}

extern "C" DWORD WINAPI versionProxy_GetFileVersionInfoSizeW(LPCWSTR name, LPDWORD handle) {
    return g_sysGetFileVersionInfoSizeW != nullptr ? g_sysGetFileVersionInfoSizeW(name, handle) : 0;
}

extern "C" BOOL WINAPI versionProxy_GetFileVersionInfoW(LPCWSTR name, DWORD handle, DWORD len, LPVOID data) {
    return g_sysGetFileVersionInfoW != nullptr ? g_sysGetFileVersionInfoW(name, handle, len, data) : FALSE;
}

extern "C" BOOL WINAPI versionProxy_VerQueryValueW(LPCVOID block, LPCWSTR subBlock, LPVOID* buffer, PUINT len) {
    return g_sysVerQueryValueW != nullptr ? g_sysVerQueryValueW(block, subBlock, buffer, len) : FALSE;
}

#pragma comment(linker, "/export:GetFileVersionInfoSizeW=versionProxy_GetFileVersionInfoSizeW")
#pragma comment(linker, "/export:GetFileVersionInfoW=versionProxy_GetFileVersionInfoW")
#pragma comment(linker, "/export:VerQueryValueW=versionProxy_VerQueryValueW")
#endif

#ifdef _WIN64
// The proxy DLL sits in the game folder, so every process there that imports VERSION.dll loads
// it - MabiProLauncher.exe does too (same three functions). Only the game client should get
// Kanan's hooks; any other host just gets the forwarded version exports.
static bool isGameClientProcess() {
    wchar_t path[MAX_PATH]{};
    if (GetModuleFileNameW(nullptr, path, MAX_PATH) == 0) {
        return false;
    }
    auto name = wcsrchr(path, L'\\');
    return _wcsicmp(name != nullptr ? name + 1 : path, L"Client.exe") == 0;
}
#endif

// Only initialize when the file has the expected name so renamed backups in the game folder
// are skipped.
static bool isExpectedDllName(HMODULE hModule) {
    wchar_t path[MAX_PATH]{};
    if (GetModuleFileNameW(hModule, path, MAX_PATH) == 0) {
        return true; // Fail open if the path can't be queried.
    }
    auto name = wcsrchr(path, L'\\');
#ifdef _WIN64
    return _wcsicmp(name != nullptr ? name + 1 : path, L"version.dll") == 0;
#else
    return _wcsicmp(name != nullptr ? name + 1 : path, L"Kanan.asi") == 0;
#endif
}

// Single-instance guard so two copies of Kanan.asi loaded into the same Client.exe
// (e.g. system\mss\Kanan.asi + an accidental second copy or legacy Loader injection)
// never double-hook D3D9/MinHook or corrupt kananLog.txt.
static HANDLE g_singleInstanceEvent{ nullptr };

static bool acquireSingleInstanceGuard() {
    wchar_t name[96]{};
    swprintf_s(name, L"Local\\KananMabiPro_Loaded_%lu", GetCurrentProcessId());
    HANDLE ev = CreateEventW(nullptr, TRUE, FALSE, name);
    if (ev == nullptr) {
        return true; // Fail open if CreateEventW somehow fails.
    }
    if (GetLastError() == ERROR_ALREADY_EXISTS) {
        CloseHandle(ev);
        return false;
    }
    g_singleInstanceEvent = ev;
    return true;
}

//
// This is the entrypoint for kanan. It's only responsible for setting up the global
// log file and creating the global kanan object.
//
DWORD WINAPI kananInit(LPVOID params) {
    auto path = gameFolder();

    // First and most important thing is opening the log file.
    startLog(path + "/kananLog.txt");

    log("Welcome to Kanan for Mabinogi.");

    wchar_t selfPath[MAX_PATH]{};
    if (GetModuleFileNameW(mHinstDLL, selfPath, MAX_PATH) != 0) {
        log("[Kanan] Loaded from: %s", narrow(selfPath).c_str());
    }

    // Before anything else can crash.
    CrashDiagnostics::installAtStartup(path, mHinstDLL);

    // Warn before Kanan starts when MabiPro has been updated but Kanan has not been updated for it.
    checkMabiProVersion(path);

    log("Creating Kanan object.");

    g_kanan = make_unique<Kanan>(path, mHinstDLL);

    log("Leaving kananInit.");

    return 0;
}

// Kanan is a Miles plugin: Kanan.asi in the game's system\mss folder, which the game's own sound
// library (Mss32.dll) loads when the game starts its sound. That leaves every game file as it is.
// Miles calls this in each plugin it loads; Kanan provides no sound services.
extern "C" __declspec(dllexport) int __stdcall RIB_Main(void* provider, unsigned long upDown) {
    return 1;
}

BOOL APIENTRY DllMain(HMODULE hModule, DWORD ul_reason_for_call, LPVOID lpReserved) {
    if (ul_reason_for_call == DLL_PROCESS_ATTACH) {
#ifdef _WIN64
        // Resolve the real system version.dll exports our wrapper exports call through.
        loadSystemVersionDll();
        // Only the game client gets Kanan; other hosts in the game folder that import VERSION.dll
        // (MabiProLauncher.exe) just use the forwarded version exports.
        if (!isGameClientProcess()) {
            DisableThreadLibraryCalls(hModule);
            return TRUE;
        }
#endif
        // Loaded by Crash Diagnostics' watcher (rundll32), only for WatchGame: Kanan doesn't start.
        if (CrashDiagnostics::isWatcherProcess()) {
            DisableThreadLibraryCalls(hModule);
            return TRUE;
        }

        // Skip renamed backups (e.g. Kanan_old.asi) and any second Kanan.asi loaded in the same
        // Client.exe without pinning, so Miles or the injector can cleanly skip/unload it.
        if (!isExpectedDllName(hModule) || !acquireSingleInstanceGuard()) {
            DisableThreadLibraryCalls(hModule);
            return TRUE;
        }

        // Stay loaded even if Miles frees the plugins it has no use for.
        HMODULE self{};

        GetModuleHandleEx(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN, (LPCWSTR)&RIB_Main, &self);

        // We don't need DllMain getting invoked for thread attach/detach reasons.
        DisableThreadLibraryCalls(hModule);

        // Grab for Kanan
        mHinstDLL = hModule;

        // Before the game creates its window, which keeps the display scaling it's created with.
        // Miles loads its plugins before that.
        DisplayScaling::applyAtStartup(gameFolder());

        // Launch our init thread.
        CreateThread(nullptr, 0, kananInit, nullptr, 0, nullptr);
    }

    return TRUE;
}

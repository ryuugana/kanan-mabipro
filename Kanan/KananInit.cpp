#include <Windows.h>

#include <String.hpp>

#include "Log.hpp"
#include "FunctionHook.hpp"
#include "Kanan.hpp"
#include "DisplayScaling.hpp"
#include "CrashDiagnostics.hpp"
#include "MabiProVersion.hpp"

using namespace std;
using namespace kanan;

extern "C" void kanan_im_assert_sink_set(void (*fn)(const char*));

namespace {
    // ImGui's IM_ASSERT override (imconfig.h) sends its report here, into the game's kananLog.txt.
    void imGuiAssertSink(const char* line) {
        kanan::log("%s", line);
    }
}

HINSTANCE mHinstDLL = 0;

namespace kanan {
    // 701.1: by the time the mods are set up the low 2 GB (where the game modules now load) is
    // almost fully reserved by the game's renderer, so a mod that needs data within the 32-bit
    // rel32 reach of game code can no longer find a free page there. This pool is reserved at the
    // very start of kananInit (while the space is still free) and handed out to those mods.
    static uint8_t* g_nearPool{ nullptr };
    static size_t g_nearPoolUsed{ 0 };
    constexpr size_t kNearPoolSize = 0x10000;

    // Reserves the pool next to Pleione.dll (within the 32-bit rel32 reach of the game modules).
    // VirtualAlloc(NULL) is bottom-up, which only works while the game modules load low (Windows:
    // Pleione at ~0x9000000); Wine/Proton loads them high (~0x100000000) and the pool then ended
    // up at 0x24B0000 - out of reach, so the mods using it did nothing there.
    static uint8_t* allocateNearPleione(size_t size) {
        HMODULE pleione = GetModuleHandleW(L"Pleione.dll");

        if (pleione == nullptr) {
            return nullptr;
        }

        SYSTEM_INFO si{};
        GetSystemInfo(&si);

        const uintptr_t granularity = si.dwAllocationGranularity ? si.dwAllocationGranularity : 0x10000;
        const uintptr_t reach = 0x7FFF0000;
        const uintptr_t target = (uintptr_t)pleione;
        const uintptr_t lowLimit = target > reach ? target - reach : 0x10000;
        const uintptr_t highLimit = target + reach;
        const uintptr_t base = target & ~(granularity - 1);

        for (uintptr_t addr = base; addr >= lowLimit; addr -= granularity) {
            if (auto mem = VirtualAlloc((LPVOID)addr, size, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE)) {
                return (uint8_t*)mem;
            }

            if (addr < granularity) {
                break;
            }
        }

        for (uintptr_t addr = base + granularity; addr < highLimit; addr += granularity) {
            if (auto mem = VirtualAlloc((LPVOID)addr, size, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE)) {
                return (uint8_t*)mem;
            }
        }

        return nullptr;
    }

    void* allocateNearPermanent(size_t size) {
        if (g_nearPool == nullptr) {
            return nullptr;
        }

        size = (size + 15) & ~(size_t)15;

        if (g_nearPoolUsed + size > kNearPoolSize) {
            return nullptr;
        }

        void* p = g_nearPool + g_nearPoolUsed;
        g_nearPoolUsed += size;
        return p;
    }
}

// Kanan's files (config, log, patches) are in the game's folder.
static string gameFolder() {
    wchar_t gamePath[MAX_PATH]{};

    GetModuleFileNameW(nullptr, gamePath, MAX_PATH);

    auto path = narrow(gamePath);

    return path.substr(0, path.find_last_of("\\/"));
}

// On x64 the DLL is the version.dll proxy in the game folder. Every process module that imports
// VERSION.dll gets our export table: the game's ESL.dll imports the three W functions,
// MabiProLauncher.exe the same, and other DLLs in the process (e.g. NVIDIA's nvldumdx.dll) import
// the A functions (VerQueryValueA). So we export the full System32 version.dll export list and
// call through to the real DLL loaded by full path from %WINDIR%\System32 (like the old dsound
// proxy build) - nothing has to be copied or renamed next to the game.
#ifdef _WIN64
namespace {
    using GetFileVersionInfoSizeAFn = DWORD(WINAPI*)(LPCSTR, LPDWORD);
    using GetFileVersionInfoSizeWFn = DWORD(WINAPI*)(LPCWSTR, LPDWORD);
    using GetFileVersionInfoSizeExAFn = DWORD(WINAPI*)(DWORD, LPCSTR, LPDWORD);
    using GetFileVersionInfoSizeExWFn = DWORD(WINAPI*)(DWORD, LPCWSTR, LPDWORD);
    using GetFileVersionInfoAFn = BOOL(WINAPI*)(LPCSTR, DWORD, DWORD, LPVOID);
    using GetFileVersionInfoWFn = BOOL(WINAPI*)(LPCWSTR, DWORD, DWORD, LPVOID);
    using GetFileVersionInfoExAFn = BOOL(WINAPI*)(DWORD, LPCSTR, DWORD, DWORD, LPVOID);
    using GetFileVersionInfoExWFn = BOOL(WINAPI*)(DWORD, LPCWSTR, DWORD, DWORD, LPVOID);
    using GetFileVersionInfoByHandleFn = BOOL(WINAPI*)(DWORD, HANDLE, uintptr_t, uintptr_t);
    using VerFindFileAFn = DWORD(WINAPI*)(DWORD, LPCSTR, LPCSTR, LPCSTR, LPSTR, PUINT, LPSTR, PUINT);
    using VerFindFileWFn = DWORD(WINAPI*)(DWORD, LPCWSTR, LPCWSTR, LPCWSTR, LPWSTR, PUINT, LPWSTR, PUINT);
    using VerInstallFileAFn = DWORD(WINAPI*)(DWORD, LPCSTR, LPCSTR, LPCSTR, LPCSTR, LPSTR, PUINT, LPSTR, PUINT);
    using VerInstallFileWFn = DWORD(WINAPI*)(DWORD, LPCWSTR, LPCWSTR, LPCWSTR, LPCWSTR, LPWSTR, PUINT, LPWSTR, PUINT);
    using VerLanguageNameAFn = DWORD(WINAPI*)(DWORD, LPSTR, DWORD);
    using VerLanguageNameWFn = DWORD(WINAPI*)(DWORD, LPWSTR, DWORD);
    using VerQueryValueAFn = BOOL(WINAPI*)(LPCVOID, LPCSTR, LPVOID*, PUINT);
    using VerQueryValueWFn = BOOL(WINAPI*)(LPCVOID, LPCWSTR, LPVOID*, PUINT);

    GetFileVersionInfoSizeAFn g_GetFileVersionInfoSizeA{ nullptr };
    GetFileVersionInfoSizeWFn g_GetFileVersionInfoSizeW{ nullptr };
    GetFileVersionInfoSizeExAFn g_GetFileVersionInfoSizeExA{ nullptr };
    GetFileVersionInfoSizeExWFn g_GetFileVersionInfoSizeExW{ nullptr };
    GetFileVersionInfoAFn g_GetFileVersionInfoA{ nullptr };
    GetFileVersionInfoWFn g_GetFileVersionInfoW{ nullptr };
    GetFileVersionInfoExAFn g_GetFileVersionInfoExA{ nullptr };
    GetFileVersionInfoExWFn g_GetFileVersionInfoExW{ nullptr };
    GetFileVersionInfoByHandleFn g_GetFileVersionInfoByHandle{ nullptr };
    VerFindFileAFn g_VerFindFileA{ nullptr };
    VerFindFileWFn g_VerFindFileW{ nullptr };
    VerInstallFileAFn g_VerInstallFileA{ nullptr };
    VerInstallFileWFn g_VerInstallFileW{ nullptr };
    VerLanguageNameAFn g_VerLanguageNameA{ nullptr };
    VerLanguageNameWFn g_VerLanguageNameW{ nullptr };
    VerQueryValueAFn g_VerQueryValueA{ nullptr };
    VerQueryValueWFn g_VerQueryValueW{ nullptr };

    void loadSystemVersionDll() {
        if (g_GetFileVersionInfoSizeW != nullptr) {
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
        g_GetFileVersionInfoSizeA = (GetFileVersionInfoSizeAFn)GetProcAddress(mod, "GetFileVersionInfoSizeA");
        g_GetFileVersionInfoSizeW = (GetFileVersionInfoSizeWFn)GetProcAddress(mod, "GetFileVersionInfoSizeW");
        g_GetFileVersionInfoSizeExA = (GetFileVersionInfoSizeExAFn)GetProcAddress(mod, "GetFileVersionInfoSizeExA");
        g_GetFileVersionInfoSizeExW = (GetFileVersionInfoSizeExWFn)GetProcAddress(mod, "GetFileVersionInfoSizeExW");
        g_GetFileVersionInfoA = (GetFileVersionInfoAFn)GetProcAddress(mod, "GetFileVersionInfoA");
        g_GetFileVersionInfoW = (GetFileVersionInfoWFn)GetProcAddress(mod, "GetFileVersionInfoW");
        g_GetFileVersionInfoExA = (GetFileVersionInfoExAFn)GetProcAddress(mod, "GetFileVersionInfoExA");
        g_GetFileVersionInfoExW = (GetFileVersionInfoExWFn)GetProcAddress(mod, "GetFileVersionInfoExW");
        g_GetFileVersionInfoByHandle = (GetFileVersionInfoByHandleFn)GetProcAddress(mod, "GetFileVersionInfoByHandle");
        g_VerFindFileA = (VerFindFileAFn)GetProcAddress(mod, "VerFindFileA");
        g_VerFindFileW = (VerFindFileWFn)GetProcAddress(mod, "VerFindFileW");
        g_VerInstallFileA = (VerInstallFileAFn)GetProcAddress(mod, "VerInstallFileA");
        g_VerInstallFileW = (VerInstallFileWFn)GetProcAddress(mod, "VerInstallFileW");
        g_VerLanguageNameA = (VerLanguageNameAFn)GetProcAddress(mod, "VerLanguageNameA");
        g_VerLanguageNameW = (VerLanguageNameWFn)GetProcAddress(mod, "VerLanguageNameW");
        g_VerQueryValueA = (VerQueryValueAFn)GetProcAddress(mod, "VerQueryValueA");
        g_VerQueryValueW = (VerQueryValueWFn)GetProcAddress(mod, "VerQueryValueW");
    }
}

extern "C" DWORD WINAPI versionProxy_GetFileVersionInfoSizeA(LPCSTR name, LPDWORD handle) {
    return g_GetFileVersionInfoSizeA != nullptr ? g_GetFileVersionInfoSizeA(name, handle) : 0;
}
extern "C" DWORD WINAPI versionProxy_GetFileVersionInfoSizeW(LPCWSTR name, LPDWORD handle) {
    return g_GetFileVersionInfoSizeW != nullptr ? g_GetFileVersionInfoSizeW(name, handle) : 0;
}
extern "C" DWORD WINAPI versionProxy_GetFileVersionInfoSizeExA(DWORD flags, LPCSTR name, LPDWORD handle) {
    return g_GetFileVersionInfoSizeExA != nullptr ? g_GetFileVersionInfoSizeExA(flags, name, handle) : 0;
}
extern "C" DWORD WINAPI versionProxy_GetFileVersionInfoSizeExW(DWORD flags, LPCWSTR name, LPDWORD handle) {
    return g_GetFileVersionInfoSizeExW != nullptr ? g_GetFileVersionInfoSizeExW(flags, name, handle) : 0;
}
extern "C" BOOL WINAPI versionProxy_GetFileVersionInfoA(LPCSTR name, DWORD handle, DWORD len, LPVOID data) {
    return g_GetFileVersionInfoA != nullptr ? g_GetFileVersionInfoA(name, handle, len, data) : FALSE;
}
extern "C" BOOL WINAPI versionProxy_GetFileVersionInfoW(LPCWSTR name, DWORD handle, DWORD len, LPVOID data) {
    return g_GetFileVersionInfoW != nullptr ? g_GetFileVersionInfoW(name, handle, len, data) : FALSE;
}
extern "C" BOOL WINAPI versionProxy_GetFileVersionInfoExA(DWORD flags, LPCSTR name, DWORD handle, DWORD len, LPVOID data) {
    return g_GetFileVersionInfoExA != nullptr ? g_GetFileVersionInfoExA(flags, name, handle, len, data) : FALSE;
}
extern "C" BOOL WINAPI versionProxy_GetFileVersionInfoExW(DWORD flags, LPCWSTR name, DWORD handle, DWORD len, LPVOID data) {
    return g_GetFileVersionInfoExW != nullptr ? g_GetFileVersionInfoExW(flags, name, handle, len, data) : FALSE;
}
extern "C" BOOL WINAPI versionProxy_GetFileVersionInfoByHandle(DWORD flags, HANDLE file, uintptr_t a, uintptr_t b) {
    return g_GetFileVersionInfoByHandle != nullptr ? g_GetFileVersionInfoByHandle(flags, file, a, b) : FALSE;
}
extern "C" DWORD WINAPI versionProxy_VerFindFileA(DWORD flags, LPCSTR file, LPCSTR winDir, LPCSTR appDir, LPSTR curDir, PUINT curLen, LPSTR destDir, PUINT destLen) {
    return g_VerFindFileA != nullptr ? g_VerFindFileA(flags, file, winDir, appDir, curDir, curLen, destDir, destLen) : 0;
}
extern "C" DWORD WINAPI versionProxy_VerFindFileW(DWORD flags, LPCWSTR file, LPCWSTR winDir, LPCWSTR appDir, LPWSTR curDir, PUINT curLen, LPWSTR destDir, PUINT destLen) {
    return g_VerFindFileW != nullptr ? g_VerFindFileW(flags, file, winDir, appDir, curDir, curLen, destDir, destLen) : 0;
}
extern "C" DWORD WINAPI versionProxy_VerInstallFileA(DWORD flags, LPCSTR srcFile, LPCSTR destFile, LPCSTR srcDir, LPCSTR destDir, LPSTR tmpFile, PUINT tmpLen, LPSTR curDir, PUINT curLen) {
    return g_VerInstallFileA != nullptr ? g_VerInstallFileA(flags, srcFile, destFile, srcDir, destDir, tmpFile, tmpLen, curDir, curLen) : 0;
}
extern "C" DWORD WINAPI versionProxy_VerInstallFileW(DWORD flags, LPCWSTR srcFile, LPCWSTR destFile, LPCWSTR srcDir, LPCWSTR destDir, LPWSTR tmpFile, PUINT tmpLen, LPWSTR curDir, PUINT curLen) {
    return g_VerInstallFileW != nullptr ? g_VerInstallFileW(flags, srcFile, destFile, srcDir, destDir, tmpFile, tmpLen, curDir, curLen) : 0;
}
extern "C" DWORD WINAPI versionProxy_VerLanguageNameA(DWORD lang, LPSTR out, DWORD cch) {
    return g_VerLanguageNameA != nullptr ? g_VerLanguageNameA(lang, out, cch) : 0;
}
extern "C" DWORD WINAPI versionProxy_VerLanguageNameW(DWORD lang, LPWSTR out, DWORD cch) {
    return g_VerLanguageNameW != nullptr ? g_VerLanguageNameW(lang, out, cch) : 0;
}
extern "C" BOOL WINAPI versionProxy_VerQueryValueA(LPCVOID block, LPCSTR subBlock, LPVOID* buffer, PUINT len) {
    return g_VerQueryValueA != nullptr ? g_VerQueryValueA(block, subBlock, buffer, len) : FALSE;
}
extern "C" BOOL WINAPI versionProxy_VerQueryValueW(LPCVOID block, LPCWSTR subBlock, LPVOID* buffer, PUINT len) {
    return g_VerQueryValueW != nullptr ? g_VerQueryValueW(block, subBlock, buffer, len) : FALSE;
}

#pragma comment(linker, "/export:GetFileVersionInfoSizeA=versionProxy_GetFileVersionInfoSizeA")
#pragma comment(linker, "/export:GetFileVersionInfoSizeW=versionProxy_GetFileVersionInfoSizeW")
#pragma comment(linker, "/export:GetFileVersionInfoSizeExA=versionProxy_GetFileVersionInfoSizeExA")
#pragma comment(linker, "/export:GetFileVersionInfoSizeExW=versionProxy_GetFileVersionInfoSizeExW")
#pragma comment(linker, "/export:GetFileVersionInfoA=versionProxy_GetFileVersionInfoA")
#pragma comment(linker, "/export:GetFileVersionInfoW=versionProxy_GetFileVersionInfoW")
#pragma comment(linker, "/export:GetFileVersionInfoExA=versionProxy_GetFileVersionInfoExA")
#pragma comment(linker, "/export:GetFileVersionInfoExW=versionProxy_GetFileVersionInfoExW")
#pragma comment(linker, "/export:GetFileVersionInfoByHandle=versionProxy_GetFileVersionInfoByHandle")
#pragma comment(linker, "/export:VerFindFileA=versionProxy_VerFindFileA")
#pragma comment(linker, "/export:VerFindFileW=versionProxy_VerFindFileW")
#pragma comment(linker, "/export:VerInstallFileA=versionProxy_VerInstallFileA")
#pragma comment(linker, "/export:VerInstallFileW=versionProxy_VerInstallFileW")
#pragma comment(linker, "/export:VerLanguageNameA=versionProxy_VerLanguageNameA")
#pragma comment(linker, "/export:VerLanguageNameW=versionProxy_VerLanguageNameW")
#pragma comment(linker, "/export:VerQueryValueA=versionProxy_VerQueryValueA")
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
    kanan_im_assert_sink_set(&imGuiAssertSink);

    log("Welcome to Kanan for Mabinogi.");

    // 701.1 loads the game modules at low addresses and its renderer then reserves nearly all of
    // the low 2 GB, leaving MinHook no room for trampolines near them (most hooks then fail to
    // install). Reserve one 64 KB trampoline block now, while the space is still free.
    {
        HMODULE pleione = GetModuleHandleW(L"Pleione.dll");
        FunctionHook::reserveBlockNear(pleione != nullptr ? (uintptr_t)pleione : (uintptr_t)0x10000);
    }

    // Same for the mods' own near allocations (see allocateNearPermanent): next to Pleione.dll,
    // or bottom-up (VirtualAlloc(NULL), the lowest free address) if Pleione isn't loaded yet.
    g_nearPool = allocateNearPleione(kNearPoolSize);

    if (g_nearPool == nullptr) {
        g_nearPool = (uint8_t*)VirtualAlloc(nullptr, kNearPoolSize, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    }

    log("[Kanan] near pool %p (%u KB)", (void*)g_nearPool, (unsigned)(kNearPoolSize / 1024));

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

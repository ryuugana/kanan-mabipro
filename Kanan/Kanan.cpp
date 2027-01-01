#pragma comment(lib, "urlmon")

#include <imgui.h>
#include <imgui_freetype.h>
#include <imgui_impl_dx9.h>
#include <imgui_impl_win32.h>
#ifdef _WIN64
#include <SDL3/SDL_gpu.h>
#include <imgui_impl_sdlgpu3.h>
#endif

#include <Scan.hpp>
#include <Config.hpp>
#include <filesystem>
#include <algorithm>
#include <iostream>
#include <sstream>
#include <Shlwapi.h>
#include <String.hpp>
#include <Utility.hpp>
#include <fstream>

#include "GoldFormat.hpp"
#include "Log.hpp"
#include "Kanan.hpp"
#include "GroundDrawing.hpp"

#include "MenuLocalization.hpp"
#include "MabiMessageHook.hpp"
#include "MabiTrackers.hpp"
#include "MabiWiki.hpp"
#include "MabiCharSim.hpp"
#include "../Kanan/metrics_gui/metrics_gui.h"
#include "Hotkey.hpp"
#include "HttpCore.hpp"
#include "Version.h"

using namespace std;

IMGUI_IMPL_API LRESULT  ImGui_ImplWin32_WndProcHandler(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam);

namespace kanan {
    unique_ptr<Kanan> g_kanan{ nullptr };

    //metrics
    MetricsGuiMetric frameTimeMetric("Frame time", "s", MetricsGuiMetric::USE_SI_UNIT_PREFIX);

    MetricsGuiPlot frameTimePlot;

	Hotkey  m_key;
	Hotkey  m_housingKey;

    Kanan::Kanan(string path, HMODULE hmod) :
        characterId{ 0 },
        m_path{ move(path) },
        m_hmod{ hmod },
        m_uiConfigPath{ m_path + "/ui.ini" },
        m_modConfigPath{ m_path + "/config.txt" },
        m_updateExecPath{ m_path + "/Update.exe" },
        m_updateZipPath{ m_path + "/KananUpdater.zip" },
        m_d3d9Hook{ nullptr },
        m_sdl3Hook{ nullptr },
        m_sdlCommandBuffer{ nullptr },
        m_sdlSwapchain{ nullptr },
        m_isImGuiRendererReady{ false },
        m_dinputHook{ nullptr },
        m_mesHook{ nullptr },
        m_wmHook{ nullptr },
        m_game{ nullptr },
        m_mods{ m_path },
        m_isUpdate{ false },
        m_isNotifyUpdate{ true },
        m_isMp3Fixed{ false },
        m_defaultMods{ true },
        m_fontSize { 16 },
        m_tmpFontSize { m_fontSize },
        m_interactiveWindows{ false },
        m_isUIOpen{ true },
        m_isLogOpen{ false },
        m_isAboutOpen{ false },
        m_isUpdateOpen{ false },
        m_isInitialized{ false },
        m_areModsReady{ false },
        m_areModsLoaded{ false },
        m_wnd{ nullptr },
        m_modWindowEnabled{ false },
        m_isUIOpenByDefault{ true },
        m_configsDirPath{ m_path + "/KananConfigs" },
        m_selectedProfileFile{ m_configsDirPath + "/selected.txt" },
        m_configProfiles{},
        m_selectedConfigIndex{ 0 },
        m_configStatusMsg{},
        m_pendingDeleteIndex{ -1 },
        m_pendingApplySelectedProfile{ false }
    {
        log("Entering Kanan constructor.");

        // Ensure configs dir exists
        try {
            std::error_code ec;
            std::filesystem::create_directories(m_configsDirPath, ec);
            if (ec) {
                log("Failed to ensure configs directory exists: %s", ec.message().c_str());
            }
        }
        catch (...) {
            log("Exception while creating configs directory");
        }

        //
        // Hook D3D9 and set the callbacks.
        //
        log("Hooking D3D9...");

        // The game can already be drawing: its Present and Reset go through Kanan only once the hook
        // has kept them and its callbacks are set.
        FunctionHook::setDeferEnabling(true);

        m_d3d9Hook = make_unique<D3D9Hook>();

        m_d3d9Hook->onPresent = [this](auto&) { onFrame(); };
        m_d3d9Hook->onPreReset = [](auto&) { ImGui_ImplDX9_InvalidateDeviceObjects(); };
        m_d3d9Hook->onPostReset = [](auto&) { ImGui_ImplDX9_CreateDeviceObjects(); };

        FunctionHook::setDeferEnabling(false);
        FunctionHook::enableDeferred();

        if (!m_d3d9Hook->isValid()) {
            error("Failed to hook D3D9.");
        }

#ifdef _WIN64
        //
        // 701.1: the client renders through SDL3's GPU API (D3D12 under the hood); hook that for
        // the frame callback - the D3D9 Present callback above no longer fires.
        //
        // The game's render thread is already running at this point: a hook enabled the moment
        // its FunctionHook is constructed can fire before the global that holds it (the detours
        // read g_createHook, g_submitHook, ...) has been assigned - the detour then reads through
        // a null pointer (0xC0000005 reading 0x18, the m_original of a null FunctionHook). Hold
        // the enabling until the hook object exists.
        FunctionHook::setDeferEnabling(true);

        m_sdl3Hook = make_unique<SDL3GPUHook>();

        FunctionHook::setDeferEnabling(false);
        FunctionHook::enableDeferred();

        if (m_sdl3Hook->isValid()) {
            m_sdl3Hook->onFrame = [this](SDL_GPUCommandBuffer* cmd, SDL_GPUTexture* swapchain, uint32_t, uint32_t) {
                m_sdlCommandBuffer = cmd;
                m_sdlSwapchain = swapchain;
                onFrame();
                m_sdlCommandBuffer = nullptr;
                m_sdlSwapchain = nullptr;
            };

            // The game renders the frame into its own scene texture and then blits it into the
            // swapchain texture. Kanan draws its ImGui into the scene texture right before that
            // blit (a render pass of our own on the swapchain texture itself made D3D12's Present
            // fail), so the blit carries the overlay to the screen.
            m_sdl3Hook->onPresentBlit = [this](SDL_GPUCommandBuffer* cmd, SDL_GPUTexture* source, SDL_GPUTexture* swapchain, uint32_t, uint32_t) {
                m_sdlCommandBuffer = cmd;
                m_sdlSwapchain = swapchain;
                onFrame();

                if (!m_isInitialized || !m_isImGuiRendererReady) {
                    m_sdlCommandBuffer = nullptr;
                    m_sdlSwapchain = nullptr;
                    return;
                }

                auto drawData = ImGui::GetDrawData();

                if (drawData != nullptr && drawData->TotalVtxCount > 0 && source != nullptr) {
                    SDL_GPUColorTargetInfo colorTarget{};
                    colorTarget.texture = source;
                    colorTarget.load_op = SDL_GPU_LOADOP_LOAD;
                    colorTarget.store_op = SDL_GPU_STOREOP_STORE;

                    SDL_GPURenderPass* pass = SDL_BeginGPURenderPass(cmd, &colorTarget, 1, nullptr);

                    if (pass != nullptr) {
                        ImGui_ImplSDLGPU3_RenderDrawData(drawData, cmd, pass, nullptr);
                        SDL_EndGPURenderPass(pass);
                    }
                }

                m_sdlCommandBuffer = nullptr;
                m_sdlSwapchain = nullptr;
            };
        }

        if (m_sdl3Hook->isValid()) {
            m_d3d9Hook->onPresent = nullptr;
        }
#endif

        //
        // We initialize mods now because this constructor is still being executed
        // from the startup thread so we can take as long as necessary to do so here.
        //
        initializeMods();

        // Initialize profile list and restore last-selected profile if present
        refreshConfigProfiles();
        loadPersistedProfile();

        //metrics settings

        frameTimeMetric.mSelected = true;

        frameTimePlot.mBarRounding = 0.f;    // amount of rounding on bars
        frameTimePlot.mRangeDampening = 0.95f;  // weight of historic range on axis range [0,1]
        frameTimePlot.mInlinePlotRowCount = 2;      // height of DrawList() inline plots, in text rows
        frameTimePlot.mPlotRowCount = 5;      // height of DrawHistory() plots, in text rows
        frameTimePlot.mVBarMinWidth = 6;      // min width of bar graph bar in pixels
        frameTimePlot.mVBarGapWidth = 1;      // width of bar graph inter-bar gap in pixels
        frameTimePlot.mShowAverage = true;  // draw horizontal line at series average
        frameTimePlot.mShowInlineGraphs = false;  // show history plot in DrawList()
        frameTimePlot.mShowOnlyIfSelected = false;  // draw show selected metrics
        frameTimePlot.mShowLegendDesc = true;   // show series description in legend
        frameTimePlot.mShowLegendColor = true;   // use series color in legend
        frameTimePlot.mShowLegendUnits = true;   // show units in legend values
        frameTimePlot.mShowLegendAverage = false;  // show series average in legend
        frameTimePlot.mShowLegendMin = true;   // show plot y-axis minimum in legend
        frameTimePlot.mShowLegendMax = true;   // show plot y-axis maximum in legend
        frameTimePlot.mBarGraph = true;  // use bars to draw history
        frameTimePlot.mStacked = true;  // stack series when drawing history
        frameTimePlot.mSharedAxis = false;  // use first series' axis range
        frameTimePlot.mFilterHistory = true;   // allow single plot point to represent more than on history value

        frameTimePlot.AddMetric(&frameTimeMetric);

        log("Leaving Kanan constructor.");
    }

    void Kanan::refreshConfigProfiles() {
        m_configProfiles.clear();
        // "Default" corresponds to root config.txt
        m_configProfiles.push_back("Default");

        std::string selectedStem;
        try {
            selectedStem = std::filesystem::path(m_selectedProfileFile).stem().string();
        }
        catch (...) {
            selectedStem.clear();
        }

        try {
            std::error_code ec;
            if (!std::filesystem::exists(m_configsDirPath, ec)) {
                std::filesystem::create_directories(m_configsDirPath, ec);
            }

            std::vector<std::string> profiles;
            for (const auto& entry : std::filesystem::directory_iterator(m_configsDirPath, ec)) {
                if (ec) {
                    continue;
                }
                if (!entry.is_regular_file()) {
                    continue;
                }
                auto p = entry.path();
                if (p.extension() == ".txt") {
                    auto name = p.stem().string();
                    // Skip Default.txt and the persisted-selected file (e.g. selected.txt)
                    if (name.empty() || name == "Default" || (!selectedStem.empty() && name == selectedStem)) {
                        continue;
                    }
                    profiles.push_back(name);
                }
            }

            // Sort for predictable ordering
            std::sort(profiles.begin(), profiles.end(), [](const std::string& a, const std::string& b) {
                return _stricmp(a.c_str(), b.c_str()) < 0;
            });

            // Append to main list
            for (const auto& n : profiles) {
                m_configProfiles.push_back(n);
            }
        }
        catch (...) {
            // ignore; keep at least Default
        }

        // Ensure selected index is valid
        if (m_selectedConfigIndex < 0 || m_selectedConfigIndex >= (int)m_configProfiles.size()) {
            m_selectedConfigIndex = 0;
        }
    }

    void Kanan::persistSelectedProfile() {
        try {
            std::ofstream ofs(m_selectedProfileFile, std::ios::trunc);
            if (ofs && m_selectedConfigIndex >= 0 && m_selectedConfigIndex < (int)m_configProfiles.size()) {
                ofs << m_configProfiles[m_selectedConfigIndex];
            }
        }
        catch (...) {
            // ignore errors
        }
    }

    void Kanan::loadPersistedProfile() {
        try {
            std::ifstream ifs(m_selectedProfileFile);
            if (!ifs) {
                return;
            }
            std::string name;
            std::getline(ifs, name);
            if (name.empty()) return;

            // refresh profiles to ensure up-to-date
            refreshConfigProfiles();

            for (int i = 0; i < (int)m_configProfiles.size(); ++i) {
                if (m_configProfiles[i] == name) {
                    // Defer applying the persisted profile until loadConfig() runs
                    m_selectedConfigIndex = i;
                    m_pendingApplySelectedProfile = true;
                    m_configStatusMsg = "Will apply persisted profile: " + name;
                    return;
                }
            }
        }
        catch (...) {
            // ignore
        }
    }

    void Kanan::selectConfig(int index) {
        if (index < 0 || index >= (int)m_configProfiles.size()) {
            m_configStatusMsg = "Invalid profile selection";
            return;
        }

        m_selectedConfigIndex = index;
        const auto& name = m_configProfiles[index];

        // Default -> use the root config.txt
        if (index == 0) {
            m_modConfigPath = m_path + "/config.txt";
            m_configStatusMsg = "Selected Default (config.txt)";
            persistSelectedProfile();
            loadConfig();
            return;
        }

        // Use the profile file directly (do not overwrite config.txt)
        auto profilePath = std::filesystem::path(m_configsDirPath) / (name + ".txt");
        m_modConfigPath = profilePath.string();
        m_configStatusMsg = "Selected profile: " + name;
        persistSelectedProfile();
        loadConfig();
    }

    void Kanan::initializeMods() {
        if (m_areModsReady) {
            return;
        }

        //
        // Initialize the Game object.
        //
        log("Creating the Game object...");

        m_game = make_unique<Game>();

        //
        // Initialize all the mods.
        //
        log("Loading mods...");

        m_mods.loadMods();

        log("Done initializing.");

        m_areModsReady = true;
    }

    // Reads a font file into an IM_ALLOC'ed block, which is what AddFontFromMemoryTTF wants. The
    // wide Win32 API is used so an install path with non-ASCII characters still resolves.
    static void* readFontFile(const std::string& path, int* size) {
        auto widePath = widen(path);
        auto file = CreateFileW(widePath.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
            FILE_ATTRIBUTE_NORMAL, nullptr);

        if (file == INVALID_HANDLE_VALUE) {
            return nullptr;
        }

        LARGE_INTEGER length{};
        auto fits = GetFileSizeEx(file, &length) && length.QuadPart > 0 && length.QuadPart <= 0x7FFFFFFF;

        if (!fits) {
            CloseHandle(file);
            return nullptr;
        }

        auto data = IM_ALLOC((size_t)length.QuadPart);
        auto read = DWORD{};

        if (data == nullptr || !ReadFile(file, data, (DWORD)length.QuadPart, &read, nullptr) ||
            read != (DWORD)length.QuadPart) {
            IM_FREE(data);
            CloseHandle(file);
            return nullptr;
        }

        CloseHandle(file);

        *size = (int)length.QuadPart;

        return data;
    }

    // Builds the font atlas around a font that has the glyphs the game's text uses. The client's
    // own fonts come first (they are the ones its TrueType text path loads), then the system's CJK
    // fonts. The first font added becomes Fonts[0], which is the one the UI pushes at its size.
    static void loadUIFont(const std::string& gamePath) {
        auto& io = ImGui::GetIO();

        // Japanese, Korean and Chinese, plus the two blocks the client's text actually contains:
        // Hangul compatibility jamo past 0x3163 (the client composes Hangul out of jamo) and CJK
        // Compatibility Ideographs (the client normalises those before drawing, so strings can
        // hold them). 1.92 rasterises glyphs on demand, so the width of these ranges is free.
        static const ImWchar extraRanges[] = {
            0x2000, 0x206F, // General Punctuation
            0x3000, 0x30FF, // CJK Symbols, Punctuation, Hiragana, Katakana
            0x3130, 0x318F, // Hangul compatibility jamo
            0xF900, 0xFAFF, // CJK Compatibility Ideographs
            0xFF00, 0xFFEF, // Halfwidth and Fullwidth Forms
            0
        };

        ImFontGlyphRangesBuilder rangesBuilder;
        rangesBuilder.AddRanges(io.Fonts->GetGlyphRangesDefault());
        rangesBuilder.AddRanges(io.Fonts->GetGlyphRangesJapanese());
        rangesBuilder.AddRanges(io.Fonts->GetGlyphRangesKorean());
        rangesBuilder.AddRanges(io.Fonts->GetGlyphRangesChineseFull());
        rangesBuilder.AddRanges(extraRanges);

        // ImGui only copies the pointer to the ranges and rasterises glyphs on demand, so the
        // list has to outlive this call.
        static ImVector<ImWchar> ranges;
        ranges.clear();
        rangesBuilder.BuildRanges(&ranges);

        vector<string> candidates{
            gamePath + "/data/gfx/font/japanese.ttf",
            gamePath + "/data/gfx/font/korean.ttf",
            gamePath + "/data/gfx/font/chinese.ttf",
        };

        string winFontsDir{};
        wchar_t windowsDir[MAX_PATH]{};

        if (GetWindowsDirectoryW(windowsDir, MAX_PATH) > 0) {
            winFontsDir = narrow(windowsDir) + "/Fonts/";

            for (auto&& name : { "meiryo.ttc", "YuGothM.ttc", "msgothic.ttc", "malgun.ttf", "msyh.ttc", "msjh.ttc" }) {
                candidates.push_back(winFontsDir + name);
            }
        }

        auto lowerPath = [](string s) {
            transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return (char)tolower(c); });
            return s;
        };

        ImFontConfig fontConfig;
        fontConfig.OversampleH = 1;
        fontConfig.OversampleV = 1;

        string loadedBase{};
        for (auto&& candidate : candidates) {
            auto size = 0;
            auto data = readFontFile(candidate, &size);

            if (data == nullptr) {
                continue;
            }

            // The atlas takes ownership of the data and keeps it for on-demand glyphs.
            if (io.Fonts->AddFontFromMemoryTTF(data, size, 16.0f, &fontConfig, ranges.Data) != nullptr) {
                log("[Kanan] Interface font: %s", candidate.c_str());
                loadedBase = lowerPath(candidate);
                break;
            }
        }

        if (loadedBase.empty()) {
            io.Fonts->AddFontDefault();
            log("[Kanan] No CJK-capable base font found; falling back to default font");
        }

        // Merge one fallback font per CJK script family so EN / KO / JA / ZH-CN / ZH-TW
        // all render cleanly without '?' glyphs regardless of which base font was picked.
        if (!winFontsDir.empty()) {
            const vector<vector<string>> fallbackGroups = {
                { gamePath + "/data/gfx/font/korean.ttf",   winFontsDir + "malgun.ttf",  winFontsDir + "gulim.ttc" },
                { gamePath + "/data/gfx/font/japanese.ttf", winFontsDir + "meiryo.ttc",  winFontsDir + "YuGothM.ttc", winFontsDir + "msgothic.ttc" },
                { gamePath + "/data/gfx/font/chinese.ttf",  winFontsDir + "msyh.ttc",    winFontsDir + "simhei.ttf",  winFontsDir + "simsun.ttc" },
                { winFontsDir + "msjh.ttc",                 winFontsDir + "mingliu.ttc" }
            };

            vector<string> loadedSet;
            if (!loadedBase.empty()) {
                loadedSet.push_back(loadedBase);
            }

            ImFontConfig mergeConfig = fontConfig;
            mergeConfig.MergeMode = true;

            for (const auto& group : fallbackGroups) {
                bool groupCovered = false;
                for (const auto& path : group) {
                    string lp = lowerPath(path);
                    if (find(loadedSet.begin(), loadedSet.end(), lp) != loadedSet.end()) {
                        groupCovered = true;
                        break;
                    }
                }
                if (groupCovered) {
                    continue;
                }

                for (const auto& path : group) {
                    auto size = 0;
                    auto data = readFontFile(path, &size);
                    if (data == nullptr) {
                        continue;
                    }
                    if (io.Fonts->AddFontFromMemoryTTF(data, size, 16.0f, &mergeConfig, ranges.Data) != nullptr) {
                        log("[Kanan] Merged CJK fallback font: %s", path.c_str());
                        loadedSet.push_back(lowerPath(path));
                        break;
                    }
                }
            }
        }
    }

    void Kanan::onInitialize() {
        if (m_isInitialized) {
            return;
        }

        log("Beginning intialization... ");

#ifdef _WIN64
        // 701.1: there is no D3D9 device any more; the game window is the SDL3 window's HWND.
        log("Getting the game window...");

        m_wnd = (HWND)(m_sdl3Hook != nullptr ? m_sdl3Hook->getHWND() : nullptr);

        if (m_wnd == nullptr) {
            // On Wine/Proton the game made its SDL GPU device before Kanan's SDL3 hooks were in,
            // so the window is not known on the first frame. Try again on the next one - the
            // SDL3 GPU hooks now record the window/device as soon as any of them sees them.
            log("[Kanan] The game window is not known yet.");
            return;
        }
#else
        // Grab the HWND from the device's creation parameters.
        log("Getting window from D3D9 device...");

        auto device = m_d3d9Hook->getDevice();
        D3DDEVICE_CREATION_PARAMETERS creationParams{};

        device->GetCreationParameters(&creationParams);

        m_wnd = creationParams.hFocusWindow;
#endif

        //
        // ImGui.
        //
        log("Initializing ImGui...");

        IMGUI_CHECKVERSION();
        ImGui::CreateContext();

        auto& io = ImGui::GetIO();

        io.IniFilename = m_uiConfigPath.c_str();
        io.FontAllowUserScaling = true;

        // ImGui's own font only has Latin glyphs and draws '?' for anything it has no glyph
        // for, so the game's text - ordinary UTF-16, but full of Hangul, kana and CJK
        // ideographs - came out as question marks. Load a font that has them.
        loadUIFont(m_path);

        if (!ImGui_ImplWin32_Init(m_wnd)) {
            error("Failed to initialize ImGui.");
        }

#ifndef _WIN64
        if (!ImGui_ImplDX9_Init(device)) {
            error("Failed to initialize ImGui.");
        }
#endif

        applyTheme(true);

        //
        // DInputHook.
        //
        log("Hooking DInput...");

        m_dinputHook = make_unique<DInputHook>(m_wnd);

        m_dinputHook->onKeyDown = [this](DInputHook& dinput, DWORD key) {
            for (auto&& mod : m_mods.getMods()) {
                mod->onKeyDown(key);
            }
        };
        m_dinputHook->onKeyUp = [this](DInputHook& dinput, DWORD key) {
            for (auto&& mod : m_mods.getMods()) {
                mod->onKeyUp(key);
            }
        };
        // DirectInput tells the dedicated navigation keys from their numpad twins (DIK_INSERT isn't
        // DIK_NUMPAD0), whatever Num Lock says; see wasHotkeyPressed.
        m_dinputHook->onAnyKeyDown = [this](DInputHook& dinput, DWORD key) {
            int vk = 0;

            switch (key) {
            case DIK_INSERT: vk = VK_INSERT; break;
            case DIK_DELETE: vk = VK_DELETE; break;
            case DIK_HOME: vk = VK_HOME; break;
            case DIK_END: vk = VK_END; break;
            case DIK_PRIOR: vk = VK_PRIOR; break;
            case DIK_NEXT: vk = VK_NEXT; break;
            case DIK_UP: vk = VK_UP; break;
            case DIK_DOWN: vk = VK_DOWN; break;
            case DIK_LEFT: vk = VK_LEFT; break;
            case DIK_RIGHT: vk = VK_RIGHT; break;
            default: return;
            }

            m_dedicatedKeyPressed[vk] = true;
        };

        if (!m_dinputHook->isValid()) {
            error("Failed to hook DInput.");
        }

        //
        // WindowsMessageHook.
        //
        log("Hooking the windows message procedure...");

        m_wmHook = make_unique<WindowsMessageHook>(m_wnd);

        m_wmHook->onMessage = [this](auto wnd, auto msg, auto wParam, auto lParam) {
            return onMessage(wnd, msg, wParam, lParam);
        };

        if (!m_wmHook->isValid()) {
            error("Failed to hook windows message procedure.");
        }

        //
        // Time critical mods.
        //
        log("Loading time critical mods...");

        m_mods.loadTimeCriticalMods();

        m_mesHook = make_unique<MabiMessageHook>(&(m_mods.m_messageMods));

        m_isInitialized = true;
    }

    void Kanan::onFrame() {
        // Kanan loads before the game creates its window, so the game can show frames while Kanan is
        // still setting up its mods on the startup thread. Nothing runs until that's done and g_kanan
        // points to this Kanan (mods use it as soon as their settings are loaded).
        if (!m_areModsReady || g_kanan.get() != this) {
            return;
        }

        if (!m_isInitialized) {
            onInitialize();
        }

#ifdef _WIN64
        {
            // The game creates the SDL3 GPU device more than once (the first device is replaced
            // before the world loads). All of the ImGui SDL_GPU backend's objects belong to the
            // device they were created on, so whenever the device pointer changes, initialise the
            // backend again for the new device and force the textures to be recreated on it.
            static SDL_GPUDevice* s_imguiDevice = nullptr;
            static bool s_imguiNeedsPrealloc = true;

            SDL_GPUDevice* dev = m_sdl3Hook != nullptr ? m_sdl3Hook->getDevice() : nullptr;
            uint32_t fmt = m_sdl3Hook != nullptr ? m_sdl3Hook->getSwapchainFormat() : 0;

            if (dev != nullptr && fmt != 0 && dev != s_imguiDevice) {
                log("[Kanan] SDLGPU3 device change %p -> %p (fmt %u)", (void*)s_imguiDevice, (void*)dev, fmt);
                ImGui_ImplSDLGPU3_InitInfo info{};
                info.Device = dev;
                info.ColorTargetFormat = (SDL_GPUTextureFormat)fmt;
                info.MSAASamples = SDL_GPU_SAMPLECOUNT_1;

                // ImGui_ImplSDLGPU3_Init asserts there is no renderer backend yet: drop the old
                // device's backend data (leaked on purpose - its GPU objects died with the device).
                ImGui::GetIO().BackendRendererUserData = nullptr;
                m_isImGuiRendererReady = ImGui_ImplSDLGPU3_Init(&info);
                s_imguiDevice = m_isImGuiRendererReady ? dev : nullptr;
                s_imguiNeedsPrealloc = m_isImGuiRendererReady != 0;
                log("[Kanan] ImGui SDLGPU3 init for device %p -> %d", (void*)dev, m_isImGuiRendererReady ? 1 : 0);

                if (m_isImGuiRendererReady) {
                    for (ImTextureData* tex : ImGui::GetPlatformIO().Textures) {
                        tex->TexID = ImTextureID_Invalid;
                        tex->BackendUserData = nullptr;
                        tex->Status = ImTextureStatus_WantCreate;
                    }
                }
            }

            if (!m_isImGuiRendererReady || m_sdlCommandBuffer == nullptr) {
                return;
            }

            ImGui_ImplSDLGPU3_NewFrame();

            if (s_imguiNeedsPrealloc) {
                // Create the ImGui vertex/index buffers once (large) so PrepareDrawData never has
                // to resize them later mid-frame. Must happen after the first NewFrame of a device:
                // that call re-creates the device objects and releases any buffers created earlier.
                s_imguiNeedsPrealloc = false;
                auto pre = ImGui_ImplSDLGPU3_PreallocateBuffers(65536, 131072);
                log("[Kanan] ImGui GPU buffers preallocated -> %d", pre ? 1 : 0);
            }
        }
#else
        ImGui_ImplDX9_NewFrame();
#endif
        ImGui_ImplWin32_NewFrame();
        ImGui::NewFrame();

#ifdef _WIN64
        // 701.1: the ground shapes (range indicators) collected while the game drew its scene are
        // painted onto ImGui's background draw list for this frame.
        ground::drawToImGui();
#endif

        auto& io = ImGui::GetIO();

        // Only compute rolling framerate plot metrics when the Metrics window is open.
        if (m_ismetricsopen) {
            frameTimeMetric.AddNewValue(1.f / io.Framerate);
            frameTimePlot.UpdateAxes();
        }

        if (m_areModsReady) {
            // Make sure the config for all the mods gets loaded.
            if (!m_areModsLoaded) {
                loadConfig();
            }

            if (m_isNewVersion.exchange(false) && m_isNotifyUpdate) {
                m_isUpdate = true;
                m_isUIOpen = true;
            }

            for (const auto& mod : m_mods.getMods()) {
                mod->onFrame();
            }

            // Patch mods are Mods too: some look their game module up again here until it's loaded.
            for (const auto& section : m_mods.getPatchMods()) {
                for (const auto& mod : section.second) {
                    mod->onFrame();
                }
            }

            if (wasHotkeyPressed(m_key.hotkey)) {
                m_isUIOpen = !m_isUIOpen;
                log("[Kanan] UI toggled to %d", m_isUIOpen ? 1 : 0);
				
                // Save the config whenever the menu closes.
                if (!m_isUIOpen) {
                    saveConfig();
                }
            }

			if (wasHotkeyPressed(m_housingKey.hotkey)) {
				housingBoard();
			}


            if (m_isUIOpen || (m_interactiveWindows && m_modWindowEnabled)) {
                // Block input if the user is interacting with the UI.

                if (io.WantCaptureMouse || io.WantCaptureKeyboard || io.WantTextInput) {
                    m_dinputHook->ignoreInput();
                }
                else {
                    m_dinputHook->acknowledgeInput();
                }
            }
            else {
                m_dinputHook->acknowledgeInput();
            }

            ImGui::PushFont(ImGui::GetIO().Fonts->Fonts[0], m_fontSize);
            if (m_isUIOpen)
            {
                if (!m_wasUIOpenLastFrame) {
                    m_statusCacheDirty = true;
                }
                drawUI();

                if (m_isLogOpen) {
                    drawLog(&m_isLogOpen);
                }

                if (m_isAboutOpen) {
                    drawAbout();
                }

                if (m_isUpdate) {
                    drawUpdateMessage();
                }

                if (m_defaultMods) {
                    drawDefaultMods();
                }
            }
            m_wasUIOpenLastFrame = m_isUIOpen;

            //draw metric window
            if (m_ismetricsopen) {
                Drawmetrics();
            }

            m_modWindowEnabled = false;

            for (const auto& mod : m_mods.m_messageMods) {
                m_modWindowEnabled = mod->onWindow() || m_modWindowEnabled;
            }

            for (const auto& mod : m_mods.getMods()) {
                m_modWindowEnabled = mod->onWindow() || m_modWindowEnabled;
            }

            ImGui::PopFont();
        }

        ImGui::EndFrame();






        ImGui::Render();

        auto drawData = ImGui::GetDrawData();
        if (drawData != nullptr && drawData->TotalVtxCount > 0) {
#ifdef _WIN64
            if (m_sdlCommandBuffer != nullptr && m_sdlSwapchain != nullptr) {
                // Only the upload part of the ImGui draw data is recorded here (its own copy
                // pass). The drawing itself happens in the onPresentBlit callback, into the
                // game's scene texture, right before it is blitted into the swapchain.
                ImGui_ImplSDLGPU3_PrepareDrawData(drawData, m_sdlCommandBuffer);
            }
#else
            // This fixes mabi's Film Style Post Shader making ImGui render as a black box.
            auto device = m_d3d9Hook->getDevice();

            device->SetTextureStageState(1, D3DTSS_COLOROP, D3DTOP_DISABLE);
            device->SetTextureStageState(1, D3DTSS_ALPHAOP, D3DTOP_DISABLE);

            ImGui_ImplDX9_RenderDrawData(drawData);
#endif
        }

        if (m_areModsReady) {
            for (const auto& mod : m_mods.getMods()) {
                mod->onFrameDrawn();
            }
        }
    }

    // Keys that have a numpad twin with the same virtual-key code when Num Lock is off.
    static bool hasNumpadTwin(int key) {
        switch (key) {
        case VK_INSERT: case VK_DELETE: case VK_HOME: case VK_END: case VK_PRIOR: case VK_NEXT:
        case VK_UP: case VK_DOWN: case VK_LEFT: case VK_RIGHT:
            return true;
        default:
            return false;
        }
    }

    bool Kanan::wasHotkeyPressed(int key) {
        if (key <= 0 || key > 0xFF || !hasNumpadTwin(key)) {
            return wasKeyPressed(key);
        }

        // One physical press can be seen by both sources: the DInput press DInputHook's
        // GetDeviceData detour delivers (m_dedicatedKeyPressed) and the async key state used as
        // the fallback below (the game polls DirectInput with GetDeviceState, so the DInput flag
        // is often not set). Treat them as a single edge - taking both toggled the UI twice per
        // press (it flickered open and closed again).
        static bool s_down[256]{};

        const bool dedicated = m_dedicatedKeyPressed[key];
        m_dedicatedKeyPressed[key] = false;

        const bool isDown = (GetAsyncKeyState(key) & 0x8000) != 0;

        if (!isDown && !dedicated) {
            s_down[key] = false;
            return false;
        }

        if (s_down[key]) {
            return false; // this press was already reported
        }

        if (GetForegroundWindow() == m_wnd) {
            s_down[key] = true;
            return true;
        }

        return false;
    }

    bool Kanan::onMessage(HWND wnd, UINT message, WPARAM wParam, LPARAM lParam) {
        const bool uiActive = m_isUIOpen || (m_interactiveWindows && m_modWindowEnabled);

        if (uiActive) {
            const LRESULT handled = ImGui_ImplWin32_WndProcHandler(wnd, message, wParam, lParam);
            auto& io = ImGui::GetIO();

            // ImGui_ImplWin32_WndProcHandler returns 0 for mouse/keyboard/char messages (only
            // WM_SETCURSOR returns 1), so explicitly block input messages when ImGui wants them.
            if (handled != 0 && (io.WantCaptureMouse || io.WantCaptureKeyboard || io.WantTextInput)) {
                return false;
            }

            if (io.WantTextInput || io.WantCaptureKeyboard) {
                switch (message) {
                case WM_KEYDOWN:
                case WM_SYSKEYDOWN:
                case WM_CHAR:
                case WM_SYSCHAR:
                case WM_DEADCHAR:
                case WM_UNICHAR:
                case WM_IME_CHAR:
                    return false;
                default:
                    break;
                }
            }

            if (io.WantCaptureMouse) {
                switch (message) {
                case WM_LBUTTONDOWN:
                case WM_LBUTTONDBLCLK:
                case WM_RBUTTONDOWN:
                case WM_RBUTTONDBLCLK:
                case WM_MBUTTONDOWN:
                case WM_MBUTTONDBLCLK:
                case WM_XBUTTONDOWN:
                case WM_XBUTTONDBLCLK:
                case WM_MOUSEWHEEL:
#ifdef WM_MOUSEHWHEEL
                case WM_MOUSEHWHEEL:
#endif
                    return false;
                default:
                    break;
                }
            }
        }
        else {
            // Keep ImGui focus, cursor position, keyboard codepage, and key/button release state
            // in sync while the menu is closed so Alt-Tab or closing mid-press never leaves state
            // stuck and click-through locked overlays (e.g. Buff Indicators) still get live hover.
            switch (message) {
            case WM_SETFOCUS:
            case WM_KILLFOCUS:
            case WM_INPUTLANGCHANGE:
            case WM_MOUSEMOVE:
            case WM_NCMOUSEMOVE:
            case WM_MOUSELEAVE:
            case WM_NCMOUSELEAVE:
            case WM_KEYUP:
            case WM_SYSKEYUP:
            case WM_LBUTTONUP:
            case WM_RBUTTONUP:
            case WM_MBUTTONUP:
            case WM_XBUTTONUP:
                ImGui_ImplWin32_WndProcHandler(wnd, message, wParam, lParam);
                break;
            default:
                break;
            }
        }

        for (auto& mod : m_mods.getMods()) {
            if (!mod->onMessage(wnd, message, wParam, lParam)) {
                return false;
            }
        }

        return true;
    }

    bool Kanan::checkVersion()
    {
        IStream* lpSrc;
        const ULONG size = 70;
        char szBuffer[size];

        memset(szBuffer, 0, size);

        if (URLOpenBlockingStream(NULL, L"https://raw.githubusercontent.com/ryuugana/kanan-mabipro/master/Kanan/Version.h", &lpSrc, 0, NULL) != S_OK)
        {
            return false;
        }
        else
        {
            lpSrc->Read(szBuffer, size - 1, NULL);
            lpSrc->Release();
        }

        string remoteVersion = "";

        // Only the first number is the version; Version.h holds other numbers after it
        // (like the MabiPro release), which are not part of it.
        for each (char var in szBuffer)
        {
            if (var >= '0' && var <= '9')
            {
                remoteVersion.push_back(var);
            }
            else if (!remoteVersion.empty())
            {
                break;
            }
        }

        log("Local version is %d and remote version is %s", version, remoteVersion.c_str());

        return version < atoi(remoteVersion.c_str());
    }

    void Kanan::updateKanan()
    {
        std::string fileHash = "";
        std::string fileName = PathFindFileNameA(m_updateZipPath.data());

        std::string fileURL = "https://github.com/ryuugana/kanan-mabipro/releases/latest/download/";
        fileURL.append(fileName);

        log("Grabbing Kanan updater from latest release: ");

        std::string updateHash = GetKananReleaseHash(fileName);

        while (updateHash.length() < 1)
        {
            log("Failed to obtain hash, retrying...");
            Sleep(1000);
            updateHash = GetKananReleaseHash(fileName);
        }

        log("Obtained hash: %s", updateHash.c_str());


        log("Downloading Kanan updater zip to %s", m_updateZipPath.c_str());

        log("Comparing downloaded file hash to actual file hash: ");

        while (updateHash != fileHash)
        {
            if (!fileHash.empty())
            {
                log("Failed with hash - %s", fileHash.c_str());
                log("Retrying download and verifying hash : ");
                Sleep(1000);
            }
            URLDownloadToFileA(NULL, fileURL.c_str(), m_updateZipPath.c_str(), 0, NULL);
            fileHash = sha256_file(m_updateZipPath);
        }

        log("Success");

        log("Extracting update: ");

        if (unzip_file(m_updateZipPath, m_path))
        {
            log("Success");

            log("Update complete - Relaunching client.exe!");

            start_application(m_updateExecPath);

            exit(0);
        }
        else
        {
            log("Failed");
        }

        log("Failed to update Kanan.");
    }

    void Kanan::applyDefaultMods()
    {
        Config cfg{ m_modConfigPath };
        cfg.set<bool>("AssistantCharacterLocation.Enabled", true);
        cfg.set<bool>("AuctionMessageToChat.Enabled", true);
        cfg.set<bool>("AutoMute.Enabled", true);
        cfg.set<bool>("BlockSpam.Enabled", true);
        cfg.set<bool>("BlockPetPickupMessages.Enabled", true);
        cfg.set<bool>("BlockPetStatusMessages.Enabled", true);
        cfg.set<bool>("ChatTime.Enabled", true);
        cfg.set<bool>("DelagSkill.Enabled", true);
        cfg.set<bool>("DisableNagle.Enabled", true);
        cfg.set<bool>("DisableSkillLocks.Enabled", true);
        cfg.set<bool>("DisableSkillRankUpMessage.Enabled", true);
        cfg.set<bool>("FastFlight.Enabled", true);
        cfg.set<bool>("FastNao.Enabled", true);
        cfg.set<bool>("FieldBossMessageToChat.Enabled", true);
        cfg.set<bool>("FieldBossNotify.Enabled", true);
        cfg.set<bool>("FixGiantCamera.Enabled", true);
        cfg.set<int>("GoldFormat.Style", GoldFormat::LETTERS);
        cfg.set<bool>("KeepPetWindowOpen.Enabled", true);
        cfg.set<bool>("NoPetIdle.Enabled", true);
        cfg.set<bool>("NoSMClear/FailMessage.Enabled", true);
        cfg.set<bool>("RemoveChatRestrictions.Enabled", true);
		cfg.set<bool>("UncapAlchemyAutoProduction.Enabled", true);

        // AstralWorld's recommended options, now part of Kanan.
        cfg.set<bool>("NameColoring.Enabled", true);
        cfg.set<bool>("ModifyZoomLimit.Enabled", true);
        cfg.set<int>("ModifyZoomLimit.Limit", 15000);
        cfg.set<bool>("ModifyRenderDistance.Enabled", true);
        cfg.set<int>("ModifyRenderDistance.Distance", 20000);
        cfg.set<bool>("ShowCombatPower.CombatPower", true);
        cfg.set<bool>("ShowTrueDurability.Enabled", true);
        cfg.set<bool>("ShowTrueDurability.ShowItemColor", true);
        cfg.set<bool>("ShowTrueHP.Enabled", true);
        cfg.set<bool>("ShowItemID.Enabled", true);
        cfg.set<bool>("UncapAutoProduction.Enabled", true);
        cfg.set<bool>("TimeAlarm.Enabled", true);
        cfg.set<bool>("TimeAlarm.Alarm1.Enabled", true);
        cfg.set("TimeAlarm.Alarm1.Text", "TRANSFORMATION TIME!");
        cfg.set<int>("TimeAlarm.Alarm1.Hour", 5);
        cfg.set<int>("TimeAlarm.Alarm1.Minute", 50);
        cfg.set<int>("TimeAlarm.Alarm1.Style", 9);
        cfg.set<bool>("InstantConversation.Enabled", true);
        cfg.set<bool>("NoWindowCloseOnTalk.Enabled", true);
        cfg.set<bool>("ShowUnknownQuestObjectives.Enabled", true);
        cfg.set<bool>("ShowUnknownSkillRequirements.Enabled", true);
        cfg.set<bool>("ShowUnknownTitles.Enabled", true);
        cfg.set<bool>("ShowUnknownUpgrades.Enabled", true);
        cfg.set<bool>("UnicodeClipboard.Enabled", true);
        cfg.set<bool>("MiddleClickCameraFix.Enabled", true);


        if (!cfg.save(m_modConfigPath)) {
            log("Failed to save the config %s", m_modConfigPath.c_str());
        }

        loadConfig();
    }

    void Kanan::loadConfig() {
        // If a persisted profile was requested earlier (before Kanan/window was ready),
        // apply it now by setting the active config path to the profile file (no copy).
        if (m_pendingApplySelectedProfile) {
            m_pendingApplySelectedProfile = false;
            if (m_selectedConfigIndex > 0 && m_selectedConfigIndex < (int)m_configProfiles.size()) {
                auto name = m_configProfiles[m_selectedConfigIndex];
                auto profilePath = std::filesystem::path(m_configsDirPath) / (name + ".txt");
                if (std::filesystem::exists(profilePath)) {
                    m_modConfigPath = profilePath.string();
                    m_configStatusMsg = "Applied persisted profile: " + name;
                }
                else {
                    // fall back to Default
                    m_modConfigPath = m_path + "/config.txt";
                    m_configStatusMsg = "Persisted profile missing, using Default";
                }
            }
            else {
                m_modConfigPath = m_path + "/config.txt";
            }
            persistSelectedProfile();
        }

        log("Loading config %s", m_modConfigPath.c_str());

        struct stat buf;
        m_defaultMods = stat(m_modConfigPath.c_str(), &buf) != 0;

        Config cfg{ m_modConfigPath };
        m_isUIOpenByDefault = cfg.get<bool>("UI.OpenByDefault").value_or(true);
        m_isNotifyUpdate = cfg.get<bool>("UI.NotifyUpdate").value_or(true);
        m_ignoredMabiProRelease = cfg.get("MabiProVersion.IgnoredRelease").value_or("");
        m_isMp3Fixed = cfg.get<bool>("UI.Mp3Fixed").value_or(false);
        m_interactiveWindows = cfg.get<bool>("UI.InteractiveWindows").value_or(true);
        m_useModernUI = cfg.get<bool>("UI.ModernLayout").value_or(true);
        m_uiTheme = cfg.get<int>("UI.Theme").value_or(static_cast<int>(UITheme::SlateBlue));
        if (m_uiTheme < 0 || m_uiTheme >= static_cast<int>(UITheme::Count)) {
            m_uiTheme = static_cast<int>(UITheme::SlateBlue);
        }
        setUILanguage(cfg.get<int>("UI.Language").value_or(0));
        m_pendingLanguage = m_uiLanguage;
        m_favoriteMods.clear();
        if (auto favStr = cfg.get("UI.Favorites"); favStr && !favStr->empty()) {
            size_t start = 0;
            while (start < favStr->size()) {
                size_t sep = favStr->find('|', start);
                std::string token = (sep == std::string::npos)
                    ? favStr->substr(start)
                    : favStr->substr(start, sep - start);
                if (!token.empty()) {
                    m_favoriteMods.insert(std::move(token));
                }
                if (sep == std::string::npos) break;
                start = sep + 1;
            }
        }
        m_fontSize = cfg.get<int>("UI.FontSize").value_or(16);
        m_tmpFontSize = m_fontSize;
        m_key.hotkey = cfg.get<int>("UI.Keybind").value_or(VK_INSERT);
        m_housingKey.hotkey = cfg.get<int>("UI.HousingKey").value_or(0);
        m_isUIOpen = m_isUIOpenByDefault || m_isUpdate;

		if (m_key.hotkey == 0)
			m_isUIOpen = true;

        if (!m_isVersionChecked) {
            m_isVersionChecked = true;

            // Delete the batch file a previous update created.
            std::error_code ec{};
            std::filesystem::remove(m_updateExecPath, ec);

            // Downloading the latest version number would hold up the game's frame, so it's done on
            // its own thread; the next frame after it finds a newer one opens the update message.
            if (m_isNotifyUpdate) {
                std::thread{ [this] {
                    auto com = CoInitializeEx(nullptr, COINIT_MULTITHREADED);

                    if (checkVersion()) {
                        m_isNewVersion = true;
                    }

                    if (SUCCEEDED(com)) {
                        CoUninitialize();
                    }
                } }.detach();
            }
        }

        for (auto& mod : m_mods.getMods()) {
            mod->onConfigLoad(cfg);
        }

        for (auto& mod : m_mods.m_messageMods) {
            mod->onConfigLoad(cfg);
        }

        // Patch mods.
        for (auto& mods : m_mods.getPatchMods()) {
            for (auto& mod : mods.second) {
                mod->onConfigLoad(cfg);
            }
        }

        log("Config loading done.");

        m_areModsLoaded = true;
        refreshModStatusCache(true);
        applyTheme(true);
    }

    void Kanan::saveConfig() {
        log("Saving config %s", m_modConfigPath.c_str());

        if (m_pendingLanguage != m_uiLanguage) {
            setUILanguage(m_pendingLanguage);
        }

        Config cfg{};

        cfg.set<bool>("UI.OpenByDefault", m_isUIOpenByDefault);
        cfg.set<bool>("UI.NotifyUpdate", m_isNotifyUpdate);
        if (!m_ignoredMabiProRelease.empty()) {
            cfg.set("MabiProVersion.IgnoredRelease", m_ignoredMabiProRelease);
        }
        cfg.set<bool>("UI.Mp3Fixed", m_isMp3Fixed);
        cfg.set<bool>("UI.InteractiveWindows", m_interactiveWindows);
        cfg.set<bool>("UI.ModernLayout", m_useModernUI);
        cfg.set<int>("UI.Theme", m_uiTheme);
        cfg.set<int>("UI.Language", m_uiLanguage);
        {
            std::string favSerialized;
            for (const auto& fav : m_favoriteMods) {
                if (!favSerialized.empty()) favSerialized.push_back('|');
                favSerialized += fav;
            }
            cfg.set("UI.Favorites", favSerialized);
        }
        cfg.set<int>("UI.FontSize", m_fontSize);
		cfg.set<int>("UI.Keybind", m_key.hotkey);
		cfg.set<int>("UI.HousingKey", m_housingKey.hotkey);

        for (auto& mod : m_mods.getMods()) {
            mod->onConfigSave(cfg);
        }

        for (auto& mod : m_mods.m_messageMods) {
            mod->onConfigSave(cfg);
        }

        // Patch mods.
        for (auto& mods : m_mods.getPatchMods()) {
            for (auto& mod : mods.second) {
                mod->onConfigSave(cfg);
            }
        }

        if (!cfg.save(m_modConfigPath)) {
            log("Failed to save the config %s", m_modConfigPath.c_str());
        }
        else {
            m_lastSaveTick = GetTickCount64();
            // If a profile is selected (not Default), also update the profile file
            if (m_selectedConfigIndex > 0 && m_selectedConfigIndex < (int)m_configProfiles.size()) {
                auto name = m_configProfiles[m_selectedConfigIndex];
                auto dest = std::filesystem::path(m_configsDirPath) / (name + ".txt");
                std::error_code ec;
                try {
                    std::filesystem::copy_file(m_modConfigPath, dest, std::filesystem::copy_options::overwrite_existing, ec);
                    if (!ec) {
                        log("Updated profile %s", name.c_str());
                    }
                    else {
                        log("Failed to update profile %s: %s", name.c_str(), ec.message().c_str());
                    }
                }
                catch (...) {
                    log("Exception while updating profile %s", name.c_str());
                }
            }
        }

        log("Config saving done.");
    }

    bool Kanan::isAmbientMp3(string path) {
        const string ambientMp3s[3] = { "battle_field_01.mp3", "camp.mp3", "Silence.mp3" };
        bool knownAmbientMp3 = false;

        for each (string mp3 in ambientMp3s) {
            knownAmbientMp3 |= path.compare(mp3) == 0;
        }

        knownAmbientMp3 |= path.find("ambient") != std::string::npos;

        return knownAmbientMp3;
    }

    void Kanan::fixMabiProMp3() {
        log("Attempting to fix MabiPro mp3 files.");

        mp3_status_fix status = no_mp3_found;

        // No ambient folder means no mp3 in the wrong place.
        std::error_code ec{};
        std::filesystem::directory_iterator ambient{ m_path + "/mp3/ambient", ec };

        for (const auto& entry : ec ? std::filesystem::directory_iterator{} : ambient) {
            if (!isAmbientMp3(entry.path().filename().generic_string())) {
                status = mp3_move_success;
                string newMp3Path = m_path + "/mp3/" + entry.path().filename().string();
                try {
                    if (!std::filesystem::exists(newMp3Path)) {
                        std::filesystem::rename(entry.path(), newMp3Path);
                    }
                    else {
                        log("Existing mp3 at %s, skipping to next file.", newMp3Path.c_str());
                    }
                }
                catch (std::filesystem::filesystem_error& e) {
                    status = mp3_move_failure;
                    break;
                }
            }
        }

        switch (status) {
        case no_mp3_found:
            log("Did not find out of place mp3 files in ambient.");
            m_isMp3Fixed = true;
            saveConfig();
            break;
        case mp3_move_success:
            log("Successfully moved mp3 files out of ambient.");
            m_isMp3Fixed = true;
            saveConfig();
            break;
        case mp3_move_failure:
            log("Failed to move mp3 files out of ambient.");
            break;
        }
    }

    // 700.2 x64 (Pleione.dll): FUN_180247954 (0x180247954, 142 bytes) - opens the Housing Board
    // window (window id 0x80000025; the window object grew 0x184 -> 0x230 in x64). The function
    // takes no arguments and doesn't use rcx (it loads the CWindowMgr / console singletons
    // RIP-relative itself), so it is called as a plain void(void) and returns through the
    // security-cookie check. Pattern hits the function entry.
    void Kanan::housingBoard() {

        static auto housing = (void(*)())scan("Pleione.dll",
            "56 57 48 83 EC 38 48 8B 05 ? ? ? ? 48 31 E0 48 89 44 24 30 48 8B 0D ? ? ? ? BA 25 00 00 80 E8 ? ? ? ? 48 85 C0 75 ? 48 8B 0D ? ? ? ? BA 30 02 00 00").value_or(0);

        if (housing != nullptr) {
            housing();
        }
    }

    // Buttons for the pages Kanan opens in the browser: the Mabinogi Wiki and the Erinn Tracker (as
    // .wiki and .tracker in chat; the wiki button opens MabiWiki_Standalone.html). Both pages
    // are in the mods list too, with more about them.
    void Kanan::drawPageButtons() {
        auto wiki = MabiWiki::instance();
        auto tracker = MabiTrackers::instance();
        auto sim = MabiCharSim::instance();
        auto& style = ImGui::GetStyle();
        auto third = (ImGui::GetContentRegionAvail().x - style.ItemSpacing.x * 2) / 3;
        std::wstring message{};

        if (ImGui::Button("Mabinogi Wiki", ImVec2(third, 32))) {
            m_pagesStatus = wiki == nullptr ? "The Mabinogi Wiki is not available."
                : wiki->open(message) ? "Opened the Mabinogi Wiki in your browser." : narrow(message);
        }

        ImGui::SameLine();

        if (ImGui::Button("Erinn Tracker", ImVec2(third, 32))) {
            m_pagesStatus = tracker == nullptr ? "The Erinn Tracker is not available."
                : tracker->open(message) ? "Opened the Erinn Tracker in your browser." : narrow(message);
        }

        ImGui::SameLine();

        if (ImGui::Button("Char Simulator", ImVec2(third, 32))) {
            m_pagesStatus = sim == nullptr ? "The Character Simulator is not available."
                : sim->open(message) ? "Opened the Character Simulator in your browser." : narrow(message);
        }

        auto& status = m_pagesStatus;

        if (!status.empty()) {
            ImGui::TextWrapped("%s", status.c_str());
        }
    }

    namespace {
        struct ThemePalette {
            ImVec4 windowBg;
            ImVec4 sidebarBg;
            ImVec4 cardBg;
            ImVec4 cardHoverBg;
            ImVec4 border;
            ImVec4 accent;
            ImVec4 accentHover;
            ImVec4 accentActive;
            ImVec4 accentSoft;
            ImVec4 textPrimary;
            ImVec4 textMuted;
            ImVec4 statusOn;
            ImVec4 statusOff;
            ImVec4 starOn;
            ImVec4 starOff;
        };

        ThemePalette getPaletteForTheme(int theme) {
            if (theme == 1) { // Erinn Gold
                return {
                    ImVec4(0.086f, 0.078f, 0.071f, 0.97f),
                    ImVec4(0.066f, 0.059f, 0.053f, 1.00f),
                    ImVec4(0.125f, 0.112f, 0.098f, 1.00f),
                    ImVec4(0.165f, 0.146f, 0.125f, 1.00f),
                    ImVec4(0.255f, 0.218f, 0.175f, 0.85f),
                    ImVec4(0.851f, 0.643f, 0.255f, 1.00f),
                    ImVec4(0.910f, 0.718f, 0.345f, 1.00f),
                    ImVec4(0.741f, 0.545f, 0.176f, 1.00f),
                    ImVec4(0.851f, 0.643f, 0.255f, 0.18f),
                    ImVec4(0.950f, 0.925f, 0.885f, 1.00f),
                    ImVec4(0.650f, 0.598f, 0.525f, 1.00f),
                    ImVec4(0.290f, 0.850f, 0.520f, 1.00f),
                    ImVec4(0.390f, 0.355f, 0.315f, 0.90f),
                    ImVec4(0.960f, 0.750f, 0.260f, 1.00f),
                    ImVec4(0.450f, 0.410f, 0.360f, 0.80f),
                };
            }
            if (theme == 3) { // Emerald
                return {
                    ImVec4(0.075f, 0.114f, 0.091f, 0.97f),
                    ImVec4(0.059f, 0.092f, 0.073f, 1.00f),
                    ImVec4(0.106f, 0.165f, 0.131f, 1.00f),
                    ImVec4(0.138f, 0.218f, 0.171f, 1.00f),
                    ImVec4(0.185f, 0.285f, 0.227f, 0.85f),
                    ImVec4(0.235f, 0.780f, 0.500f, 1.00f),
                    ImVec4(0.357f, 0.815f, 0.580f, 1.00f),
                    ImVec4(0.179f, 0.624f, 0.430f, 1.00f),
                    ImVec4(0.235f, 0.780f, 0.500f, 0.18f),
                    ImVec4(0.935f, 0.965f, 0.967f, 1.00f),
                    ImVec4(0.560f, 0.669f, 0.654f, 1.00f),
                    ImVec4(0.204f, 0.827f, 0.600f, 1.00f),
                    ImVec4(0.320f, 0.381f, 0.411f, 0.90f),
                    ImVec4(0.961f, 0.725f, 0.259f, 1.00f),
                    ImVec4(0.390f, 0.469f, 0.490f, 0.85f),
                };
            }
            if (theme == 4) { // Crimson
                return {
                    ImVec4(0.114f, 0.075f, 0.083f, 0.97f),
                    ImVec4(0.092f, 0.059f, 0.066f, 1.00f),
                    ImVec4(0.165f, 0.106f, 0.118f, 1.00f),
                    ImVec4(0.218f, 0.138f, 0.154f, 1.00f),
                    ImVec4(0.285f, 0.185f, 0.205f, 0.85f),
                    ImVec4(0.930f, 0.320f, 0.420f, 1.00f),
                    ImVec4(0.941f, 0.429f, 0.513f, 1.00f),
                    ImVec4(0.707f, 0.256f, 0.361f, 1.00f),
                    ImVec4(0.930f, 0.320f, 0.420f, 0.18f),
                    ImVec4(0.958f, 0.943f, 0.962f, 1.00f),
                    ImVec4(0.647f, 0.582f, 0.635f, 1.00f),
                    ImVec4(0.204f, 0.827f, 0.600f, 1.00f),
                    ImVec4(0.353f, 0.348f, 0.404f, 0.90f),
                    ImVec4(0.961f, 0.725f, 0.259f, 1.00f),
                    ImVec4(0.442f, 0.417f, 0.478f, 0.85f),
                };
            }
            if (theme == 5) { // Amethyst
                return {
                    ImVec4(0.093f, 0.075f, 0.114f, 0.97f),
                    ImVec4(0.074f, 0.059f, 0.092f, 1.00f),
                    ImVec4(0.134f, 0.106f, 0.165f, 1.00f),
                    ImVec4(0.175f, 0.138f, 0.218f, 1.00f),
                    ImVec4(0.232f, 0.185f, 0.285f, 0.85f),
                    ImVec4(0.655f, 0.420f, 0.975f, 1.00f),
                    ImVec4(0.710f, 0.513f, 0.979f, 1.00f),
                    ImVec4(0.498f, 0.336f, 0.839f, 1.00f),
                    ImVec4(0.655f, 0.420f, 0.975f, 0.18f),
                    ImVec4(0.946f, 0.943f, 0.980f, 1.00f),
                    ImVec4(0.601f, 0.582f, 0.705f, 1.00f),
                    ImVec4(0.204f, 0.827f, 0.600f, 1.00f),
                    ImVec4(0.335f, 0.348f, 0.430f, 0.90f),
                    ImVec4(0.961f, 0.725f, 0.259f, 1.00f),
                    ImVec4(0.414f, 0.417f, 0.520f, 0.85f),
                };
            }
            if (theme == 6) { // Teal
                return {
                    ImVec4(0.075f, 0.110f, 0.114f, 0.97f),
                    ImVec4(0.059f, 0.089f, 0.092f, 1.00f),
                    ImVec4(0.106f, 0.159f, 0.165f, 1.00f),
                    ImVec4(0.138f, 0.210f, 0.218f, 1.00f),
                    ImVec4(0.185f, 0.275f, 0.285f, 0.85f),
                    ImVec4(0.235f, 0.760f, 0.820f, 1.00f),
                    ImVec4(0.357f, 0.798f, 0.849f, 1.00f),
                    ImVec4(0.179f, 0.608f, 0.705f, 1.00f),
                    ImVec4(0.235f, 0.760f, 0.820f, 0.18f),
                    ImVec4(0.935f, 0.963f, 0.980f, 1.00f),
                    ImVec4(0.560f, 0.660f, 0.705f, 1.00f),
                    ImVec4(0.204f, 0.827f, 0.600f, 1.00f),
                    ImVec4(0.320f, 0.378f, 0.430f, 0.90f),
                    ImVec4(0.961f, 0.725f, 0.259f, 1.00f),
                    ImVec4(0.390f, 0.464f, 0.520f, 0.85f),
                };
            }
            if (theme == 2) { // Classic ImGui
                return {
                    ImVec4(0.060f, 0.060f, 0.060f, 0.94f),
                    ImVec4(0.080f, 0.080f, 0.085f, 1.00f),
                    ImVec4(0.115f, 0.120f, 0.135f, 1.00f),
                    ImVec4(0.160f, 0.175f, 0.205f, 1.00f),
                    ImVec4(0.300f, 0.300f, 0.350f, 0.65f),
                    ImVec4(0.260f, 0.590f, 0.980f, 1.00f),
                    ImVec4(0.360f, 0.660f, 0.990f, 1.00f),
                    ImVec4(0.180f, 0.480f, 0.880f, 1.00f),
                    ImVec4(0.260f, 0.590f, 0.980f, 0.20f),
                    ImVec4(1.000f, 1.000f, 1.000f, 1.00f),
                    ImVec4(0.580f, 0.580f, 0.600f, 1.00f),
                    ImVec4(0.260f, 0.840f, 0.540f, 1.00f),
                    ImVec4(0.380f, 0.390f, 0.420f, 0.90f),
                    ImVec4(0.960f, 0.740f, 0.250f, 1.00f),
                    ImVec4(0.450f, 0.450f, 0.480f, 0.80f),
                };
            }
            // Slate Blue (default)
            return {
                ImVec4(0.075f, 0.088f, 0.114f, 0.97f),
                ImVec4(0.059f, 0.070f, 0.092f, 1.00f),
                ImVec4(0.106f, 0.125f, 0.165f, 1.00f),
                ImVec4(0.138f, 0.165f, 0.218f, 1.00f),
                ImVec4(0.185f, 0.220f, 0.285f, 0.85f),
                ImVec4(0.306f, 0.553f, 0.961f, 1.00f),
                ImVec4(0.396f, 0.627f, 0.980f, 1.00f),
                ImVec4(0.231f, 0.475f, 0.878f, 1.00f),
                ImVec4(0.306f, 0.553f, 0.961f, 0.18f),
                ImVec4(0.935f, 0.950f, 0.980f, 1.00f),
                ImVec4(0.560f, 0.615f, 0.705f, 1.00f),
                ImVec4(0.204f, 0.827f, 0.600f, 1.00f),
                ImVec4(0.320f, 0.360f, 0.430f, 0.90f),
                ImVec4(0.961f, 0.725f, 0.259f, 1.00f),
                ImVec4(0.390f, 0.435f, 0.520f, 0.85f),
            };
        }

        // Vector 5-point star drawn with ImDrawList (never shows '?' on missing font glyphs)
        void drawVectorStar(ImDrawList* dl, ImVec2 center, float outerR, ImU32 color, bool filled) {
            constexpr float kPi = 3.14159265f;
            const float innerR = outerR * 0.44f;
            ImVec2 pts[10];
            for (int i = 0; i < 10; ++i) {
                float angle = -kPi * 0.5f + i * (kPi / 5.0f);
                float r = (i % 2 == 0) ? outerR : innerR;
                pts[i] = ImVec2(center.x + cosf(angle) * r, center.y + sinf(angle) * r);
            }
            if (filled) {
                for (int i = 0; i < 5; ++i) {
                    int outerIdx = i * 2;
                    int prevIn = (outerIdx + 9) % 10;
                    int nextIn = (outerIdx + 1) % 10;
                    dl->AddTriangleFilled(center, pts[prevIn], pts[outerIdx], color);
                    dl->AddTriangleFilled(center, pts[outerIdx], pts[nextIn], color);
                }
            }
            else {
                dl->AddPolyline(pts, 10, color, ImDrawFlags_Closed, 1.35f);
            }
        }

        bool drawStarToggleButton(const char* id, bool isFav, const ThemePalette& pal) {
            const float sz = 24.0f;
            ImVec2 pos = ImGui::GetCursorScreenPos();
            bool clicked = ImGui::InvisibleButton(id, ImVec2(sz, sz));
            bool hovered = ImGui::IsItemHovered();
            auto* dl = ImGui::GetWindowDrawList();
            if (hovered) {
                dl->AddRectFilled(pos, ImVec2(pos.x + sz, pos.y + sz),
                    ImGui::GetColorU32(ImVec4(1.0f, 1.0f, 1.0f, 0.08f)), 5.0f);
            }
            ImVec2 center(pos.x + sz * 0.5f, pos.y + sz * 0.5f);
            ImU32 col = ImGui::GetColorU32(isFav ? pal.starOn : (hovered ? pal.textPrimary : pal.starOff));
            drawVectorStar(dl, center, 6.2f, col, isFav);
            if (hovered) {
                ImGui::SetTooltip("%s", isFav ? trUI("Remove from Favorites") : trUI("Add to Favorites"));
            }
            return clicked;
        }

        // UTF-8 safe ASCII-only lowercasing (never mutates multi-byte CJK code units)
        void asciiLowerInPlace(std::string& s) {
            for (char& ch : s) {
                if (ch >= 'A' && ch <= 'Z') {
                    ch = static_cast<char>(ch + ('a' - 'A'));
                }
            }
        }

        std::string asciiLowerCopy(std::string s) {
            asciiLowerInPlace(s);
            return s;
        }

        void drawRecPill(ImDrawList* dl, ImVec2 pos, float pillH, const ThemePalette& pal) {
            const char* label = trUI("Rec");
            ImVec2 tsz = ImGui::CalcTextSize(label);
            float pillW = tsz.x + 10.0f;
            ImVec2 pMax(pos.x + pillW, pos.y + pillH);
            dl->AddRectFilled(pos, pMax, ImGui::GetColorU32(pal.accentSoft), pillH * 0.5f);
            dl->AddRect(pos, pMax, ImGui::GetColorU32(ImVec4(pal.accent.x, pal.accent.y, pal.accent.z, 0.50f)), pillH * 0.5f, 0, 1.0f);
            dl->AddText(ImVec2(pos.x + (pillW - tsz.x) * 0.5f, pos.y + (pillH - tsz.y) * 0.5f),
                ImGui::GetColorU32(pal.accent), label);
        }

        void drawStatusIndicator(ImDrawList* dl, ImVec2 center, int statusKind, const ThemePalette& pal) {
            if (statusKind == 2) { // Enabled
                ImVec4 glow = pal.statusOn;
                glow.w = 0.22f;
                dl->AddCircleFilled(center, 6.5f, ImGui::GetColorU32(glow), 16);
                dl->AddCircleFilled(center, 4.0f, ImGui::GetColorU32(pal.statusOn), 16);
            }
            else if (statusKind == 1) { // Disabled
                dl->AddCircle(center, 3.8f, ImGui::GetColorU32(pal.statusOff), 16, 1.5f);
            }
            else { // Utility / always-available action
                float r = 4.0f;
                ImVec2 d[4] = {
                    ImVec2(center.x, center.y - r),
                    ImVec2(center.x + r, center.y),
                    ImVec2(center.x, center.y + r),
                    ImVec2(center.x - r, center.y)
                };
                dl->AddConvexPolyFilled(d, 4, ImGui::GetColorU32(pal.accent));
            }
        }

        bool drawSidebarRow(const char* id, const char* label, bool selected, int badgeCount,
            const ThemePalette& pal, int iconKind /* 0=none, 1=greenDot, 2=star */)
        {
            const float h = 30.0f;
            const float w = ImGui::GetContentRegionAvail().x;
            ImVec2 pos = ImGui::GetCursorScreenPos();
            bool clicked = ImGui::InvisibleButton(id, ImVec2(w, h));
            bool hovered = ImGui::IsItemHovered();
            auto* dl = ImGui::GetWindowDrawList();

            if (selected) {
                dl->AddRectFilled(pos, ImVec2(pos.x + w, pos.y + h), ImGui::GetColorU32(pal.accentSoft), 6.0f);
                dl->AddRectFilled(ImVec2(pos.x, pos.y + 5.0f), ImVec2(pos.x + 3.0f, pos.y + h - 5.0f),
                    ImGui::GetColorU32(pal.accent), 2.0f);
            }
            else if (hovered) {
                dl->AddRectFilled(pos, ImVec2(pos.x + w, pos.y + h),
                    ImGui::GetColorU32(ImVec4(1.0f, 1.0f, 1.0f, 0.055f)), 6.0f);
            }

            float textX = pos.x + 12.0f;
            if (iconKind == 1) {
                dl->AddCircleFilled(ImVec2(pos.x + 16.0f, pos.y + h * 0.5f), 4.0f, ImGui::GetColorU32(pal.statusOn), 12);
                textX = pos.x + 28.0f;
            }
            else if (iconKind == 2) {
                drawVectorStar(dl, ImVec2(pos.x + 16.0f, pos.y + h * 0.5f), 5.5f, ImGui::GetColorU32(pal.starOn), true);
                textX = pos.x + 28.0f;
            }

            char badgeBuf[16]{};
            float badgeReserve = 8.0f;
            if (badgeCount > 0) {
                snprintf(badgeBuf, sizeof(badgeBuf), "%d", badgeCount);
                ImVec2 bsz = ImGui::CalcTextSize(badgeBuf);
                float pillW = (bsz.x + 12.0f) > 22.0f ? (bsz.x + 12.0f) : 22.0f;
                float pillH = bsz.y + 4.0f;
                ImVec2 bMin(pos.x + w - pillW - 6.0f, pos.y + (h - pillH) * 0.5f);
                ImVec2 bMax(bMin.x + pillW, bMin.y + pillH);
                ImVec4 pillBg = selected ? pal.accent : ImVec4(1.0f, 1.0f, 1.0f, 0.08f);
                ImVec4 pillFg = selected ? ImVec4(1.0f, 1.0f, 1.0f, 1.0f) : pal.textMuted;
                dl->AddRectFilled(bMin, bMax, ImGui::GetColorU32(pillBg), pillH * 0.5f);
                dl->AddText(ImVec2(bMin.x + (pillW - bsz.x) * 0.5f, bMin.y + (pillH - bsz.y) * 0.5f),
                    ImGui::GetColorU32(pillFg), badgeBuf);
                badgeReserve = pillW + 14.0f;
            }

            ImVec2 tsz = ImGui::CalcTextSize(label);
            ImVec4 labelCol = selected ? pal.textPrimary : (hovered ? pal.textPrimary : pal.textMuted);
            ImVec2 clipMax(pos.x + w - badgeReserve, pos.y + h);
            dl->PushClipRect(pos, clipMax, true);
            dl->AddText(ImVec2(textX, pos.y + (h - tsz.y) * 0.5f), ImGui::GetColorU32(labelCol), label);
            dl->PopClipRect();

            return clicked;
        }
    }

    void Kanan::applyTheme(bool force) {
        if (ImGui::GetCurrentContext() == nullptr) {
            return;
        }
        const int targetTheme = m_uiTheme;
        if (!force && m_appliedTheme == targetTheme) {
            return;
        }
        m_appliedTheme = targetTheme;

        ImGuiStyle& style = ImGui::GetStyle();
        style = ImGuiStyle{};
        ImGui::StyleColorsDark(&style);

        if (targetTheme == static_cast<int>(UITheme::Classic)) {
            return;
        }

        const auto pal = getPaletteForTheme(targetTheme);
        style.WindowRounding = 8.0f;
        style.ChildRounding = 6.0f;
        style.FrameRounding = 5.0f;
        style.PopupRounding = 6.0f;
        style.ScrollbarRounding = 6.0f;
        style.GrabRounding = 4.0f;
        style.TabRounding = 5.0f;
        style.WindowBorderSize = 1.0f;
        style.ChildBorderSize = 1.0f;
        style.FrameBorderSize = 1.0f;
        style.WindowPadding = ImVec2(12.0f, 10.0f);
        style.FramePadding = ImVec2(8.0f, 5.0f);
        style.ItemSpacing = ImVec2(8.0f, 7.0f);
        style.ScrollbarSize = 11.0f;

        auto* c = style.Colors;
        c[ImGuiCol_Text] = pal.textPrimary;
        c[ImGuiCol_TextDisabled] = pal.textMuted;
        c[ImGuiCol_WindowBg] = pal.windowBg;
        c[ImGuiCol_ChildBg] = ImVec4(0.0f, 0.0f, 0.0f, 0.0f);
        c[ImGuiCol_PopupBg] = pal.cardBg;
        c[ImGuiCol_Border] = pal.border;
        c[ImGuiCol_BorderShadow] = ImVec4(0.0f, 0.0f, 0.0f, 0.0f);
        c[ImGuiCol_FrameBg] = ImVec4(pal.sidebarBg.x * 1.15f, pal.sidebarBg.y * 1.15f, pal.sidebarBg.z * 1.15f, 1.0f);
        c[ImGuiCol_FrameBgHovered] = pal.cardHoverBg;
        c[ImGuiCol_FrameBgActive] = ImVec4(pal.cardHoverBg.x * 1.15f, pal.cardHoverBg.y * 1.15f, pal.cardHoverBg.z * 1.15f, 1.0f);
        c[ImGuiCol_TitleBg] = pal.sidebarBg;
        c[ImGuiCol_TitleBgActive] = pal.sidebarBg;
        c[ImGuiCol_TitleBgCollapsed] = pal.sidebarBg;
        c[ImGuiCol_MenuBarBg] = pal.sidebarBg;
        c[ImGuiCol_ScrollbarBg] = ImVec4(0.0f, 0.0f, 0.0f, 0.0f);
        c[ImGuiCol_ScrollbarGrab] = ImVec4(pal.border.x * 1.25f, pal.border.y * 1.25f, pal.border.z * 1.25f, 0.85f);
        c[ImGuiCol_ScrollbarGrabHovered] = pal.accent;
        c[ImGuiCol_ScrollbarGrabActive] = pal.accentActive;
        c[ImGuiCol_CheckMark] = pal.accent;
        c[ImGuiCol_SliderGrab] = pal.accent;
        c[ImGuiCol_SliderGrabActive] = pal.accentActive;
        c[ImGuiCol_Button] = ImVec4(pal.cardBg.x * 1.30f, pal.cardBg.y * 1.30f, pal.cardBg.z * 1.30f, 1.0f);
        c[ImGuiCol_ButtonHovered] = pal.accent;
        c[ImGuiCol_ButtonActive] = pal.accentActive;
        c[ImGuiCol_Header] = pal.accentSoft;
        c[ImGuiCol_HeaderHovered] = ImVec4(pal.accent.x, pal.accent.y, pal.accent.z, 0.32f);
        c[ImGuiCol_HeaderActive] = ImVec4(pal.accent.x, pal.accent.y, pal.accent.z, 0.45f);
        c[ImGuiCol_Separator] = pal.border;
        c[ImGuiCol_SeparatorHovered] = pal.accent;
        c[ImGuiCol_SeparatorActive] = pal.accentActive;
        c[ImGuiCol_ResizeGrip] = ImVec4(pal.accent.x, pal.accent.y, pal.accent.z, 0.25f);
        c[ImGuiCol_ResizeGripHovered] = pal.accent;
        c[ImGuiCol_ResizeGripActive] = pal.accentActive;
        c[ImGuiCol_Tab] = pal.cardBg;
        c[ImGuiCol_TabHovered] = pal.accent;
        c[ImGuiCol_TabSelected] = pal.accentActive;
    }

    void Kanan::setUILanguage(int lang) {
        if (lang < 0 || lang >= static_cast<int>(MenuLanguage::Count)) {
            lang = 0;
        }
        m_uiLanguage = lang;
        setMenuLanguageInt(lang);
        m_indexedLanguage = -1;
    }

    void Kanan::ensureMenuIndexBuilt() {
        const auto& menu = m_mods.getMenu();
        const auto& sections = m_mods.getSections();
        if (m_menuSearchHaystacks.size() == menu.size() &&
            m_sectionCounts.size() == sections.size() &&
            m_indexedLanguage == m_uiLanguage)
        {
            return;
        }

        m_indexedLanguage = m_uiLanguage;
        m_menuSearchHaystacks.clear();
        m_menuSearchHaystacks.reserve(menu.size());
        m_menuSectionIndices.clear();
        m_menuSectionIndices.reserve(menu.size());
        m_sectionCounts.assign(sections.size(), SectionCounts{});

        const bool includeLocalized = (getMenuLanguage() != MenuLanguage::English);
        for (const auto& entry : menu) {
            std::string hay = entry.name + " " + entry.description + " " + entry.section;
            if (includeLocalized) {
                hay += " ";
                hay += trModName(entry.name);
                hay += " ";
                hay += trModDesc(entry.name, entry.description);
                hay += " ";
                hay += trSection(entry.section);
            }
            asciiLowerInPlace(hay);
            m_menuSearchHaystacks.push_back(std::move(hay));

            int secIdx = -1;
            for (size_t i = 0; i < sections.size(); ++i) {
                if (sections[i] == entry.section) {
                    secIdx = static_cast<int>(i);
                    break;
                }
            }
            m_menuSectionIndices.push_back(secIdx);
        }
        m_statusCacheDirty = true;
    }

    void Kanan::recomputeSidebarCounts() {
        ensureMenuIndexBuilt();
        const auto& menu = m_mods.getMenu();
        m_totalAvailableMods = 0;
        m_totalEnabledMods = 0;
        m_totalFavoriteMods = 0;
        for (auto& sc : m_sectionCounts) {
            sc.total = 0;
            sc.enabled = 0;
        }

        for (size_t i = 0; i < menu.size(); ++i) {
            const auto& entry = menu[i];
            if (!entry.mod || !entry.mod->isAvailable()) {
                continue;
            }
            ++m_totalAvailableMods;
            int secIdx = m_menuSectionIndices[i];
            if (secIdx >= 0 && secIdx < (int)m_sectionCounts.size()) {
                ++m_sectionCounts[secIdx].total;
            }
            if (getModStatus(entry.mod) == ModStatus::Enabled) {
                ++m_totalEnabledMods;
                if (secIdx >= 0 && secIdx < (int)m_sectionCounts.size()) {
                    ++m_sectionCounts[secIdx].enabled;
                }
            }
            if (isFavoriteMod(entry.name)) {
                ++m_totalFavoriteMods;
            }
        }
    }

    void Kanan::refreshModStatusCache(bool force) {
        ensureMenuIndexBuilt();
        if (!force && !m_statusCacheDirty) {
            return;
        }
        m_statusCacheDirty = false;
        m_modStatusCache.clear();

        auto lowerStr = [](std::string s) {
            std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return (char)std::tolower(c); });
            return s;
        };

        for (const auto& entry : m_mods.getMenu()) {
            if (!entry.mod || !entry.mod->isAvailable()) {
                continue;
            }

            // O(1) fast path for simple PatchMods (avoids Config map allocation entirely)
            int quick = entry.mod->getQuickEnabledState();
            if (quick >= 0) {
                m_modStatusCache[entry.mod] = (quick != 0) ? ModStatus::Enabled : ModStatus::Disabled;
                continue;
            }

            Config probe{};
            entry.mod->onConfigSave(probe);
            const auto& kvs = probe.getKeyValues();
            if (kvs.empty()) {
                m_modStatusCache[entry.mod] = ModStatus::Unknown;
                continue;
            }

            // 1. Prefer the shortest key ending in ".enabled" (primary toggle, e.g. TimeAlarm.Enabled vs TimeAlarm.Alarm1.Enabled)
            std::string bestEnabledKey;
            std::string bestEnabledVal;
            for (const auto& [k, v] : kvs) {
                std::string lk = lowerStr(k);
                if (lk == "enabled" || (lk.size() > 8 && lk.compare(lk.size() - 8, 8, ".enabled") == 0)) {
                    if (bestEnabledKey.empty() || k.size() < bestEnabledKey.size()) {
                        bestEnabledKey = k;
                        bestEnabledVal = v;
                    }
                }
            }
            if (!bestEnabledKey.empty()) {
                m_modStatusCache[entry.mod] = (bestEnabledVal == "true") ? ModStatus::Enabled : ModStatus::Disabled;
                continue;
            }

            // 2. Fallback for mods whose enable state is a boolean flag (e.g. ShowCombatPower.CombatPower)
            //    or a non-zero style/skill selector (e.g. GoldFormat.Style, FontStyle.Style, DefaultRangedSwap.Skill)
            bool sawToggleLikeKey = false;
            bool anyActive = false;
            for (const auto& [k, v] : kvs) {
                if (v == "true" || v == "false") {
                    sawToggleLikeKey = true;
                    if (v == "true") anyActive = true;
                }
                else {
                    std::string lk = lowerStr(k);
                    if (lk.find(".style") != std::string::npos ||
                        lk.find(".skill") != std::string::npos ||
                        lk.find(".mode") != std::string::npos ||
                        lk.find(".choice") != std::string::npos)
                    {
                        sawToggleLikeKey = true;
                        try {
                            if (std::stoi(v) != 0) anyActive = true;
                        }
                        catch (...) {}
                    }
                }
            }
            m_modStatusCache[entry.mod] = sawToggleLikeKey
                ? (anyActive ? ModStatus::Enabled : ModStatus::Disabled)
                : ModStatus::Unknown;
        }

        recomputeSidebarCounts();
    }

    Kanan::ModStatus Kanan::getModStatus(const Mod* mod) const {
        auto it = m_modStatusCache.find(mod);
        return (it != m_modStatusCache.end()) ? it->second : ModStatus::Unknown;
    }

    bool Kanan::isFavoriteMod(const std::string& name) const {
        return m_favoriteMods.find(name) != m_favoriteMods.end();
    }

    void Kanan::toggleFavoriteMod(const std::string& name) {
        auto it = m_favoriteMods.find(name);
        if (it != m_favoriteMods.end()) {
            m_favoriteMods.erase(it);
        }
        else {
            m_favoriteMods.insert(name);
        }
        recomputeSidebarCounts();
    }

    void Kanan::drawKananSettingsBody() {
        auto idLbl = [](const char* key, const char* id) {
            return std::string(trUI(key)) + "###" + id;
        };

        // Appearance & Layout
        if (ImGui::TreeNodeEx(idLbl("Appearance & Layout", "SettingsAppearance").c_str(), ImGuiTreeNodeFlags_DefaultOpen)) {
            if (ImGui::Checkbox(idLbl("Use Modern Menu Layout", "UseModernLayout").c_str(), &m_useModernUI)) {
                m_resizeForLayoutSwitch = true;
                m_selectedMod = nullptr;
            }
            if (ImGui::IsItemHovered()) {
                ImGui::BeginTooltip();
                ImGui::PushTextWrapPos(ImGui::GetFontSize() * 24.0f);
                ImGui::TextUnformatted(trUI("Two-pane layout with sidebar categories, sticky search, and mod detail view.\nUncheck to use the classic single-column list."));
                ImGui::PopTextWrapPos();
                ImGui::EndTooltip();
            }

            // Display order (Classic ImGui last) is not the enum order: the UI.Theme values stay
            // as they are in existing configs, so the combo's items are drawn by hand.
            const int themeOrder[static_cast<int>(UITheme::Count)] = {
                static_cast<int>(UITheme::SlateBlue),
                static_cast<int>(UITheme::ErinnGold),
                static_cast<int>(UITheme::Emerald),
                static_cast<int>(UITheme::Crimson),
                static_cast<int>(UITheme::Amethyst),
                static_cast<int>(UITheme::Teal),
                static_cast<int>(UITheme::Classic)
            };
            const char* themeLabels[static_cast<int>(UITheme::Count)] = {
                trUI("Slate Blue (Modern)"),
                trUI("Erinn Gold (Modern)"),
                trUI("Emerald (Modern)"),
                trUI("Crimson (Modern)"),
                trUI("Amethyst (Modern)"),
                trUI("Teal (Modern)"),
                trUI("Classic ImGui")
            };

            int themeIndex = 0;

            for (int i = 0; i < static_cast<int>(UITheme::Count); ++i) {
                if (themeOrder[i] == m_uiTheme) {
                    themeIndex = i;
                    break;
                }
            }

            if (ImGui::BeginCombo(idLbl("Color Theme", "ColorTheme").c_str(), themeLabels[themeIndex])) {
                for (int i = 0; i < static_cast<int>(UITheme::Count); ++i) {
                    if (ImGui::Selectable(themeLabels[i], i == themeIndex)) {
                        m_uiTheme = themeOrder[i];
                        applyTheme(true);
                    }

                    if (i == themeIndex) {
                        ImGui::SetItemDefaultFocus();
                    }
                }

                ImGui::EndCombo();
            }

            ImGui::Combo(idLbl("Menu Language", "MenuLang").c_str(), &m_pendingLanguage,
                getMenuLanguageLabels(), static_cast<int>(MenuLanguage::Count));
            if (m_pendingLanguage != m_uiLanguage) {
                ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.96f, 0.75f, 0.26f, 1.0f));
                ImGui::TextWrapped("%s", trUI("Save config to apply language"));
                ImGui::PopStyleColor();
            }

            ImGui::Spacing();
            ImGui::InputInt(idLbl("Font Size", "FontSize").c_str(), &m_tmpFontSize, 1, 2);
            if (m_tmpFontSize < 12) {
                m_fontSize = 12;
            }
            else if (m_tmpFontSize > 50) {
                m_tmpFontSize = 50;
                m_fontSize = 50;
            }
            else {
                m_fontSize = m_tmpFontSize;
            }
            ImGui::PushStyleColor(ImGuiCol_Text, ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled));
            ImGui::TextWrapped("%s", trUI("Some floating mod windows may need to be reopened for the new font size."));
            ImGui::PopStyleColor();

            ImGui::Spacing();
            ImGui::Checkbox(idLbl("UI Open By Default", "OpenByDefault").c_str(), &m_isUIOpenByDefault);
            ImGui::Checkbox(idLbl("Notify Updates", "NotifyUpdates").c_str(), &m_isNotifyUpdate);
            ImGui::Checkbox(idLbl("Apply Recommended Settings", "ApplyRecPrompt").c_str(), &m_defaultMods);
            if (ImGui::IsItemHovered()) {
                ImGui::BeginTooltip();
                ImGui::PushTextWrapPos(ImGui::GetFontSize() * 24.0f);
                ImGui::TextUnformatted(trUI("Only enables recommended settings; does not disable existing settings."));
                ImGui::PopTextWrapPos();
                ImGui::EndTooltip();
            }
            if (ImGui::Button(idLbl("Apply Recommended Now", "ApplyRecNowBtn").c_str())) {
                applyDefaultMods();
                m_defaultMods = false;
            }
            if (ImGui::IsItemHovered()) {
                ImGui::BeginTooltip();
                ImGui::PushTextWrapPos(ImGui::GetFontSize() * 24.0f);
                ImGui::TextUnformatted(trUI("Only enables recommended settings; does not disable existing settings."));
                ImGui::PopTextWrapPos();
                ImGui::EndTooltip();
            }
            ImGui::TreePop();
        }

        // Config profiles UI
        if (ImGui::TreeNode(idLbl("Config Profiles", "SettingsProfiles").c_str())) {
            std::vector<const char*> items;
            items.reserve(m_configProfiles.size());
            for (const auto& s : m_configProfiles) items.push_back(s.c_str());

            int prev = m_selectedConfigIndex;
            if (!items.empty()) {
                ImGui::TextUnformatted(trUI("Active Profile"));
                ImGui::SetNextItemWidth(-FLT_MIN);
                ImGui::Combo("##ActiveConfig", &m_selectedConfigIndex, items.data(), (int)items.size());
                if (m_selectedConfigIndex != prev) {
                    selectConfig(m_selectedConfigIndex);
                }
            }
            else {
                ImGui::TextDisabled("%s", trUI("No profiles available"));
            }

            ImGui::Spacing();
            if (!m_configStatusMsg.empty()) {
                ImGui::TextWrapped("%s", m_configStatusMsg.c_str());
                ImGui::Spacing();
            }

            ImGui::TextWrapped("%s", trUI("Create a new profile from the active configuration."));
            ImGui::SetNextItemWidth(-FLT_MIN);
            ImGui::InputTextWithHint("##NewProfileName", trUI("New profile name..."), m_newConfigName, sizeof(m_newConfigName));

            if (ImGui::Button(idLbl("Add", "AddProfileBtn").c_str(), ImVec2(-FLT_MIN, 0))) {
                std::string name = m_newConfigName;
                name.erase(name.begin(), std::find_if(name.begin(), name.end(), [](unsigned char ch) { return !std::isspace(ch); }));
                name.erase(std::find_if(name.rbegin(), name.rend(), [](unsigned char ch) { return !std::isspace(ch); }).base(), name.end());

                if (name.empty()) {
                    m_configStatusMsg = "Profile name cannot be empty";
                }
                else {
                    bool invalid = false;
                    for (char c : name) {
                        if (c == '/' || c == '\\' || c == ':' || c == '*' || c == '?' || c == '"' || c == '<' || c == '>' || c == '|') {
                            invalid = true;
                            break;
                        }
                    }
                    if (invalid) {
                        m_configStatusMsg = "Profile name contains invalid characters";
                    }
                    else {
                        auto dest = std::filesystem::path(m_configsDirPath) / (name + ".txt");
                        std::error_code ec;
                        bool ok = false;
                        try {
                            if (std::filesystem::exists(m_modConfigPath, ec)) {
                                std::filesystem::copy_file(m_modConfigPath, dest, std::filesystem::copy_options::overwrite_existing, ec);
                                ok = !ec;
                            }
                            else {
                                std::ofstream ofs(dest.string(), std::ios::trunc);
                                ok = !!ofs;
                            }
                        }
                        catch (const std::exception& e) {
                            log("Failed to create profile %s: %s", name.c_str(), e.what());
                            ok = false;
                        }

                        if (ok) {
                            refreshConfigProfiles();
                            for (int i = 0; i < (int)m_configProfiles.size(); ++i) {
                                if (m_configProfiles[i] == name) {
                                    selectConfig(i);
                                    break;
                                }
                            }
                            m_configStatusMsg = "Profile created: " + name;
                            memset(m_newConfigName, 0, sizeof(m_newConfigName));
                        }
                        else {
                            m_configStatusMsg = "Failed to create profile";
                        }
                    }
                }
            }

            ImGui::Spacing();
            ImGui::BeginDisabled(m_selectedConfigIndex < 1);
            float avail = ImGui::GetContentRegionAvail().x;
            float gap = 8.0f;
            float half = (avail - gap) * 0.5f;

            if (ImGui::Button(idLbl("Delete", "DeleteProfileBtn").c_str(), ImVec2(half, 0))) {
                m_pendingDeleteIndex = m_selectedConfigIndex;
                ImGui::OpenPopup("Confirm Delete Profile");
            }
            ImGui::SameLine();
            if (ImGui::Button(idLbl("Save to profile", "SaveProfileBtn").c_str(), ImVec2(half, 0))) {
                std::string name = m_configProfiles[m_selectedConfigIndex];
                auto dest = std::filesystem::path(m_configsDirPath) / (name + ".txt");
                std::error_code ec;
                bool ok = false;
                try {
                    if (std::filesystem::exists(m_modConfigPath, ec)) {
                        std::filesystem::copy_file(m_modConfigPath, dest, std::filesystem::copy_options::overwrite_existing, ec);
                        ok = !ec;
                    }
                    else {
                        std::ofstream ofs(dest.string(), std::ios::trunc);
                        ok = !!ofs;
                    }
                }
                catch (...) {
                    ok = false;
                }
                m_configStatusMsg = ok ? std::string("Saved to profile: ") + name : "Failed saving to profile";
            }
            ImGui::EndDisabled();

            if (ImGui::BeginPopupModal("Confirm Delete Profile", nullptr, ImGuiWindowFlags_AlwaysAutoResize)) {
                if (m_pendingDeleteIndex >= 0 && m_pendingDeleteIndex < (int)m_configProfiles.size()) {
                    auto name = m_configProfiles[m_pendingDeleteIndex];
                    ImGui::TextWrapped("Are you sure you want to delete the profile \"%s\"?", name.c_str());
                    ImGui::Spacing();
                    if (ImGui::Button("Yes", ImVec2(120, 0))) {
                        auto path = std::filesystem::path(m_configsDirPath) / (name + ".txt");
                        std::error_code ec;
                        bool ok = false;
                        try {
                            ok = std::filesystem::remove(path, ec);
                        }
                        catch (...) {
                            ok = false;
                        }
                        if (ok) {
                            m_configStatusMsg = "Deleted profile: " + name;
                            if (m_selectedConfigIndex == m_pendingDeleteIndex) {
                                selectConfig(0);
                            }
                            else {
                                refreshConfigProfiles();
                                if (m_selectedConfigIndex >= (int)m_configProfiles.size()) {
                                    selectConfig(0);
                                }
                            }
                            persistSelectedProfile();
                        }
                        else {
                            m_configStatusMsg = "Failed to delete profile";
                        }
                        m_pendingDeleteIndex = -1;
                        ImGui::CloseCurrentPopup();
                    }
                    ImGui::SameLine();
                    if (ImGui::Button("No", ImVec2(120, 0))) {
                        m_pendingDeleteIndex = -1;
                        ImGui::CloseCurrentPopup();
                    }
                }
                else {
                    ImGui::TextWrapped("Invalid profile selected.");
                    if (ImGui::Button("Close")) {
                        m_pendingDeleteIndex = -1;
                        ImGui::CloseCurrentPopup();
                    }
                }
                ImGui::EndPopup();
            }

            ImGui::TreePop();
        }

        if (ImGui::TreeNode(idLbl("Hotkeys", "SettingsHotkeys").c_str())) {
            ImGui::TextWrapped("%s", trUI("Press Esc Key to delete a hotkey\n\nHotkey combos such as Ctrl+G are not supported"));
            ImGui::Spacing();
            ImGui::Separator();
            m_key.Display(trUI("Open/Close/Save Kanan"), ImVec2(ImGui::GetContentRegionAvail().x - 25, 25));
            m_housingKey.Display(trUI("Open Housing Board"), ImVec2(ImGui::GetContentRegionAvail().x - 25, 25));
            ImGui::TreePop();
        }

        if (ImGui::TreeNode(idLbl("Interactive Mod Windows", "SettingsInteractive").c_str())) {
            ImGui::TextWrapped("%s", trUI("Allows Kanan mod windows to be moved without opening the main Kanan window."));
            ImGui::TextWrapped("%s", trUI("If this is disabled you will need to open the main Kanan UI to move mod windows such as ChatLog or TickTimer."));
            ImGui::Dummy(ImVec2{ 10.0f, 10.0f });
            ImGui::Checkbox(idLbl("Enable interactive windows", "EnableInteractive").c_str(), &m_interactiveWindows);
            ImGui::Dummy(ImVec2{ 10.0f, 10.0f });
            ImGui::TextWrapped("WARNING: Although not common, enabling this can result in performance decrease depending on hardware.");
            ImGui::TextWrapped("To test for performance decrease look at your FPS and move your mouse around.");
            ImGui::TextWrapped("If there is a performance issue your FPS should get lower the faster the mouse is moved and the difference in FPS should be noticeable.");
            ImGui::TextWrapped("If this is an issue with your hardware it will always occur when the main Kanan UI is open, regardless of this setting.");
            ImGui::TextWrapped("To fix the issue make sure this setting is disabled and close the main Kanan UI by pressing %s.", KeyNames[m_key.hotkey]);
            ImGui::TreePop();
        }
    }

    void Kanan::drawUI() {
        applyTheme(false);
        if (m_useModernUI) {
            drawModernUI();
        }
        else {
            drawClassicUI();
        }
    }

    void Kanan::drawClassicUI() {
        ImGuiCond sizeCond = m_resizeForLayoutSwitch ? ImGuiCond_Always : ImGuiCond_FirstUseEver;
        m_resizeForLayoutSwitch = false;
        ImGui::SetNextWindowSize(ImVec2{ 500.0f, 700.0f }, sizeCond);

        if (!ImGui::Begin("Kanan for MabiPro", &m_isUIOpen, ImGuiWindowFlags_MenuBar)) {
            ImGui::End();
            return;
        }

        if (ImGui::BeginMenuBar()) {
            if (ImGui::BeginMenu((std::string(trUI("File")) + "###MenuFile").c_str())) {
                if (ImGui::MenuItem(trUI("New Client"))) {
                    launch_client_with_args(m_path);
                }
                if (ImGui::MenuItem(trUI("Save Config"))) {
                    saveConfig();
                }
                if (ImGui::MenuItem(trUI("Force close Game"))) {
                    ExitProcess(0);
                }
                ImGui::EndMenu();
            }

            if (ImGui::BeginMenu((std::string(trUI("View")) + "###MenuView").c_str())) {
                if (ImGui::MenuItem(trUI("Modern Menu Layout"), nullptr, &m_useModernUI)) {
                    m_resizeForLayoutSwitch = true;
                    m_selectedMod = nullptr;
                }
                if (ImGui::BeginMenu((std::string(trUI("Color Theme")) + "###MenuTheme").c_str())) {
                    if (ImGui::MenuItem(trUI("Slate Blue"), nullptr, m_uiTheme == 0)) { m_uiTheme = 0; applyTheme(true); }
                    if (ImGui::MenuItem(trUI("Erinn Gold"), nullptr, m_uiTheme == 1)) { m_uiTheme = 1; applyTheme(true); }
                    if (ImGui::MenuItem(trUI("Emerald"), nullptr, m_uiTheme == 3)) { m_uiTheme = 3; applyTheme(true); }
                    if (ImGui::MenuItem(trUI("Crimson"), nullptr, m_uiTheme == 4)) { m_uiTheme = 4; applyTheme(true); }
                    if (ImGui::MenuItem(trUI("Amethyst"), nullptr, m_uiTheme == 5)) { m_uiTheme = 5; applyTheme(true); }
                    if (ImGui::MenuItem(trUI("Teal"), nullptr, m_uiTheme == 6)) { m_uiTheme = 6; applyTheme(true); }
                    if (ImGui::MenuItem(trUI("Classic ImGui"), nullptr, m_uiTheme == 2)) { m_uiTheme = 2; applyTheme(true); }
                    ImGui::EndMenu();
                }
                ImGui::Separator();
                ImGui::MenuItem(trUI("Show Log"), nullptr, &m_isLogOpen);
                ImGui::MenuItem(trUI("Metrics"), nullptr, &m_ismetricsopen);
                ImGui::EndMenu();
            }

            if (ImGui::BeginMenu((std::string(trUI("Language")) + "###MenuLang").c_str())) {
                for (int i = 0; i < static_cast<int>(MenuLanguage::Count); ++i) {
                    if (ImGui::MenuItem(getMenuLanguageLabel(i), nullptr, m_pendingLanguage == i)) {
                        m_pendingLanguage = i;
                    }
                }
                if (m_pendingLanguage != m_uiLanguage) {
                    ImGui::Separator();
                    ImGui::TextDisabled("%s", trUI("Save config to apply language"));
                }
                ImGui::EndMenu();
            }

            if (ImGui::BeginMenu((std::string(trUI("Help")) + "###MenuHelp").c_str())) {
                ImGui::MenuItem(trUI("About Kanan"), nullptr, &m_isAboutOpen);
                ImGui::EndMenu();
            }

            if (m_lastSaveTick != 0 && (GetTickCount64() - m_lastSaveTick) < 2200) {
                const char* savedTxt = trUI("Saved!");
                float w = ImGui::CalcTextSize(savedTxt).x + 12.0f;
                ImGui::SameLine(ImGui::GetWindowWidth() - w - 12.0f);
                ImGui::TextColored(ImVec4(0.25f, 0.88f, 0.52f, 1.0f), "%s", savedTxt);
            }
            else if (m_pendingLanguage != m_uiLanguage) {
                const char* pendingTxt = trUI("Save config to apply language");
                float w = ImGui::CalcTextSize(pendingTxt).x + 12.0f;
                float x = ImGui::GetWindowWidth() - w - 12.0f;
                if (x > ImGui::GetCursorPosX()) {
                    ImGui::SameLine(x);
                }
                ImGui::TextColored(ImVec4(0.96f, 0.75f, 0.26f, 1.0f), "%s", pendingTxt);
            }

            ImGui::EndMenuBar();
        }

        ImGui::TextWrapped(
            "Input to the game is blocked while interacting with this UI. \n\n"
            "Press the %s key to toggle this UI. \n"
            "Configuration is saved every time the %s key is used to close the UI. \n"
            "You can also save the configuration by using File->Save Config. \n\n"
            "You can stop Kanan from opening on start by using Settings->UI Open By Default. ", KeyNames[m_key.hotkey], KeyNames[m_key.hotkey]
        );
        ImGui::Spacing();
        ImGui::Separator();
        ImGui::Dummy(ImVec2{ 10.0f, 10.0f });
        if (ImGui::Button("Housing Board", ImVec2(ImGui::GetContentRegionAvail().x, 50))) {
            housingBoard();
        }
        ImGui::Spacing();
        drawPageButtons();
        ImGui::Dummy(ImVec2{ 10.0f, 10.0f });

        if (ImGui::CollapsingHeader((std::string(trUI("Kanan Settings")) + "###ClassicSettings").c_str())) {
            drawKananSettingsBody();
        }
        drawMods();

        ImGui::End();
    }

    void Kanan::drawModernUI() {
        const auto pal = getPaletteForTheme(m_uiTheme);
        // Event-driven status cache: only refreshes on open, config change, or user interaction
        const bool userInteracted = ImGui::IsMouseReleased(ImGuiMouseButton_Left) ||
            ImGui::IsKeyPressed(ImGuiKey_Space) || ImGui::IsKeyPressed(ImGuiKey_Enter);
        refreshModStatusCache(userInteracted);

        const ImVec2 dispSize = ImGui::GetIO().DisplaySize;
        const float maxWinW = (dispSize.x > 200.0f) ? (dispSize.x - 16.0f) : FLT_MAX;
        const float maxWinH = (dispSize.y > 200.0f) ? (dispSize.y - 16.0f) : FLT_MAX;
        const float minWinW = (maxWinW < 620.0f) ? maxWinW : 620.0f;
        const float minWinH = (maxWinH < 400.0f) ? maxWinH : 400.0f;
        const float defaultW = (dispSize.x > 200.0f) ? ((dispSize.x * 0.62f < 940.0f) ? dispSize.x * 0.62f : 940.0f) : 900.0f;
        const float defaultH = (dispSize.y > 200.0f) ? ((dispSize.y * 0.72f < 660.0f) ? dispSize.y * 0.72f : 660.0f) : 620.0f;

        ImGui::SetNextWindowSizeConstraints(ImVec2{ minWinW, minWinH }, ImVec2{ maxWinW, maxWinH });
        ImGuiCond sizeCond = m_resizeForLayoutSwitch ? ImGuiCond_Always : ImGuiCond_FirstUseEver;
        m_resizeForLayoutSwitch = false;
        ImGui::SetNextWindowSize(ImVec2{ defaultW < minWinW ? minWinW : defaultW, defaultH < minWinH ? minWinH : defaultH }, sizeCond);

        if (!ImGui::Begin("Kanan for MabiPro", &m_isUIOpen, ImGuiWindowFlags_MenuBar)) {
            ImGui::End();
            return;
        }

        // Menu bar
        if (ImGui::BeginMenuBar()) {
            if (ImGui::BeginMenu((std::string(trUI("File")) + "###MenuFile").c_str())) {
                if (ImGui::MenuItem(trUI("New Client"))) {
                    launch_client_with_args(m_path);
                }
                if (ImGui::MenuItem(trUI("Save Config"))) {
                    saveConfig();
                }
                if (ImGui::MenuItem(trUI("Force close Game"))) {
                    ExitProcess(0);
                }
                ImGui::EndMenu();
            }

            if (ImGui::BeginMenu((std::string(trUI("View")) + "###MenuView").c_str())) {
                if (ImGui::MenuItem(trUI("Modern Menu Layout"), nullptr, &m_useModernUI)) {
                    m_resizeForLayoutSwitch = true;
                    m_selectedMod = nullptr;
                }
                if (ImGui::BeginMenu((std::string(trUI("Color Theme")) + "###MenuTheme").c_str())) {
                    if (ImGui::MenuItem(trUI("Slate Blue"), nullptr, m_uiTheme == 0)) { m_uiTheme = 0; applyTheme(true); }
                    if (ImGui::MenuItem(trUI("Erinn Gold"), nullptr, m_uiTheme == 1)) { m_uiTheme = 1; applyTheme(true); }
                    if (ImGui::MenuItem(trUI("Emerald"), nullptr, m_uiTheme == 3)) { m_uiTheme = 3; applyTheme(true); }
                    if (ImGui::MenuItem(trUI("Crimson"), nullptr, m_uiTheme == 4)) { m_uiTheme = 4; applyTheme(true); }
                    if (ImGui::MenuItem(trUI("Amethyst"), nullptr, m_uiTheme == 5)) { m_uiTheme = 5; applyTheme(true); }
                    if (ImGui::MenuItem(trUI("Teal"), nullptr, m_uiTheme == 6)) { m_uiTheme = 6; applyTheme(true); }
                    if (ImGui::MenuItem(trUI("Classic ImGui"), nullptr, m_uiTheme == 2)) { m_uiTheme = 2; applyTheme(true); }
                    ImGui::EndMenu();
                }
                ImGui::Separator();
                ImGui::MenuItem(trUI("Show Log"), nullptr, &m_isLogOpen);
                ImGui::MenuItem(trUI("Metrics"), nullptr, &m_ismetricsopen);
                ImGui::EndMenu();
            }

            if (ImGui::BeginMenu((std::string(trUI("Language")) + "###MenuLang").c_str())) {
                for (int i = 0; i < static_cast<int>(MenuLanguage::Count); ++i) {
                    if (ImGui::MenuItem(getMenuLanguageLabel(i), nullptr, m_pendingLanguage == i)) {
                        m_pendingLanguage = i;
                    }
                }
                if (m_pendingLanguage != m_uiLanguage) {
                    ImGui::Separator();
                    ImGui::TextDisabled("%s", trUI("Save config to apply language"));
                }
                ImGui::EndMenu();
            }

            if (ImGui::BeginMenu((std::string(trUI("Help")) + "###MenuHelp").c_str())) {
                ImGui::MenuItem(trUI("About Kanan"), nullptr, &m_isAboutOpen);
                ImGui::EndMenu();
            }

            if (m_lastSaveTick != 0 && (GetTickCount64() - m_lastSaveTick) < 2200) {
                const char* savedTxt = trUI("Saved!");
                float w = ImGui::CalcTextSize(savedTxt).x + 12.0f;
                ImGui::SameLine(ImGui::GetWindowWidth() - w - 12.0f);
                ImGui::TextColored(ImVec4(0.25f, 0.88f, 0.52f, 1.0f), "%s", savedTxt);
            }
            else if (m_pendingLanguage != m_uiLanguage) {
                const char* pendingTxt = trUI("Save config to apply language");
                float w = ImGui::CalcTextSize(pendingTxt).x + 12.0f;
                float x = ImGui::GetWindowWidth() - w - 12.0f;
                if (x > ImGui::GetCursorPosX()) {
                    ImGui::SameLine(x);
                }
                ImGui::TextColored(ImVec4(0.96f, 0.75f, 0.26f, 1.0f), "%s", pendingTxt);
            }

            ImGui::EndMenuBar();
        }

        // Ctrl+F focuses the search box from anywhere in Kanan's window
        if (ImGui::IsWindowFocused(ImGuiFocusedFlags_RootAndChildWindows) &&
            ImGui::GetIO().KeyCtrl && ImGui::IsKeyPressed(ImGuiKey_F, false))
        {
            if (m_selectedMod != nullptr) {
                m_selectedMod = nullptr;
            }
            if (m_sidebarView == SidebarView::Settings) {
                m_sidebarView = SidebarView::AllMods;
            }
            m_focusSearchNextFrame = true;
        }

        const auto& menu = m_mods.getMenu();
        const auto& sections = m_mods.getSections();

        // Ensure selected section points to an existing non-empty section (O(N_sections), zero allocs)
        if (m_sidebarView == SidebarView::Section) {
            bool selectedValid = false;
            for (size_t i = 0; i < sections.size(); ++i) {
                if (sections[i] == m_selectedSection && i < m_sectionCounts.size() && m_sectionCounts[i].total > 0) {
                    selectedValid = true;
                    break;
                }
            }
            if (!selectedValid) {
                for (size_t i = 0; i < sections.size() && i < m_sectionCounts.size(); ++i) {
                    if (m_sectionCounts[i].total > 0) {
                        m_selectedSection = sections[i];
                        break;
                    }
                }
            }
        }

        // Compute sidebar width dynamically from actual localized font metrics and clamp to window width
        float maxSecTextW = ImGui::CalcTextSize(trUI("Kanan Settings")).x;
        for (size_t i = 0; i < sections.size() && i < m_sectionCounts.size(); ++i) {
            if (m_sectionCounts[i].total > 0) {
                float w = ImGui::CalcTextSize(trSection(sections[i])).x;
                if (w > maxSecTextW) maxSecTextW = w;
            }
        }
        float toolsMinW = ImGui::CalcTextSize(trUI("Wiki")).x + ImGui::CalcTextSize(trUI("Tracker")).x +
            ImGui::CalcTextSize(trUI("CharSim")).x + 52.0f;
        float sidebarW = maxSecTextW + 66.0f;
        if (sidebarW < toolsMinW) sidebarW = toolsMinW;
        if (sidebarW < 244.0f) sidebarW = 244.0f;
        const float maxSidebarByWin = ImGui::GetContentRegionAvail().x * 0.36f;
        if (maxSidebarByWin > 180.0f && sidebarW > maxSidebarByWin) sidebarW = maxSidebarByWin;
        if (sidebarW > 320.0f) sidebarW = 320.0f;

        // ===== LEFT SIDEBAR =====
        ImGui::PushStyleColor(ImGuiCol_ChildBg, pal.sidebarBg);
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(8.0f, 8.0f));
        if (ImGui::BeginChild("##KananSidebar", ImVec2(sidebarW, 0.0f), ImGuiChildFlags_Borders)) {
            const float lineH = ImGui::GetTextLineHeightWithSpacing();
            const float footerH = (m_pagesStatus.empty() ? 98.0f : (98.0f + lineH)) + lineH * 1.35f;

            // Scrollable navigation list
            if (ImGui::BeginChild("##SidebarNav", ImVec2(0.0f, -footerH), ImGuiChildFlags_None)) {
                if (drawSidebarRow("##NavAll", trUI("All Mods"),
                        m_sidebarView == SidebarView::AllMods && m_selectedMod == nullptr,
                        m_totalAvailableMods, pal, 0))
                {
                    m_sidebarView = SidebarView::AllMods;
                    m_selectedMod = nullptr;
                }
                if (drawSidebarRow("##NavEnabled", trUI("Enabled"),
                        m_sidebarView == SidebarView::EnabledMods && m_selectedMod == nullptr,
                        m_totalEnabledMods, pal, 1))
                {
                    m_sidebarView = SidebarView::EnabledMods;
                    m_selectedMod = nullptr;
                }
                if (drawSidebarRow("##NavFav", trUI("Favorites"),
                        m_sidebarView == SidebarView::Favorites && m_selectedMod == nullptr,
                        m_totalFavoriteMods, pal, 2))
                {
                    m_sidebarView = SidebarView::Favorites;
                    m_selectedMod = nullptr;
                }

                ImGui::Spacing();
                ImGui::Separator();
                ImGui::Spacing();

                if (drawSidebarRow("##NavSettings", trUI("Kanan Settings"),
                        m_sidebarView == SidebarView::Settings, 0, pal, 0))
                {
                    m_sidebarView = SidebarView::Settings;
                    m_selectedMod = nullptr;
                }

                ImGui::Spacing();
                ImGui::Separator();
                ImGui::Spacing();
                ImGui::PushStyleColor(ImGuiCol_Text, pal.textMuted);
                ImGui::TextUnformatted(trUI("  CATEGORIES"));
                ImGui::PopStyleColor();
                ImGui::Spacing();

                for (size_t i = 0; i < sections.size() && i < m_sectionCounts.size(); ++i) {
                    if (m_sectionCounts[i].total == 0) {
                        continue;
                    }
                    const auto& sec = sections[i];
                    ImGui::PushID(static_cast<int>(i));
                    bool isSecSelected = (m_sidebarView == SidebarView::Section && m_selectedSection == sec);
                    if (drawSidebarRow("##SecNav", trSection(sec), isSecSelected, m_sectionCounts[i].enabled, pal, 0)) {
                        m_sidebarView = SidebarView::Section;
                        m_selectedSection = sec;
                        m_selectedMod = nullptr;
                    }
                    ImGui::PopID();
                }

            }
            ImGui::EndChild();

            // Pinned quick tools & status footer
            ImGui::Separator();
            ImGui::Spacing();

            ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(pal.accent.x, pal.accent.y, pal.accent.z, 0.24f));
            ImGui::PushStyleColor(ImGuiCol_ButtonHovered, pal.accent);
            ImGui::PushStyleColor(ImGuiCol_ButtonActive, pal.accentActive);
            if (ImGui::Button((std::string(trUI("Housing Board")) + "###SidebarHousing").c_str(), ImVec2(-FLT_MIN, 28.0f))) {
                housingBoard();
            }
            ImGui::PopStyleColor(3);

            {
                auto wiki = MabiWiki::instance();
                auto tracker = MabiTrackers::instance();
                auto sim = MabiCharSim::instance();
                ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(4.0f, 4.0f));
                ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(4.0f, 6.0f));
                float third = (ImGui::GetContentRegionAvail().x - 8.0f) / 3.0f;
                std::wstring message{};

                if (ImGui::Button((std::string(trUI("Wiki")) + "###SidebarWiki").c_str(), ImVec2(third, 26.0f))) {
                    m_pagesStatus = wiki == nullptr ? "Mabinogi Wiki unavailable."
                        : wiki->open(message) ? "Opened Mabinogi Wiki." : narrow(message);
                }
                if (ImGui::IsItemHovered()) ImGui::SetTooltip("%s", trUI("Open offline Mabinogi Wiki in browser"));
                ImGui::SameLine();

                if (ImGui::Button((std::string(trUI("Tracker")) + "###SidebarTracker").c_str(), ImVec2(third, 26.0f))) {
                    m_pagesStatus = tracker == nullptr ? "Erinn Tracker unavailable."
                        : tracker->open(message) ? "Opened Erinn Tracker." : narrow(message);
                }
                if (ImGui::IsItemHovered()) ImGui::SetTooltip("%s", trUI("Open Erinn Tracker (weather, gates, NPCs)"));
                ImGui::SameLine();

                if (ImGui::Button((std::string(trUI("CharSim")) + "###SidebarSim").c_str(), ImVec2(third, 26.0f))) {
                    m_pagesStatus = sim == nullptr ? "Char Simulator unavailable."
                        : sim->open(message) ? "Opened Char Simulator." : narrow(message);
                }
                if (ImGui::IsItemHovered()) ImGui::SetTooltip("%s", trUI("Open 3D Character Simulator in browser"));
                ImGui::PopStyleVar(2);
            }

            if (!m_pagesStatus.empty()) {
                ImGui::TextDisabled("%s", m_pagesStatus.c_str());
            }

            ImGui::Spacing();
            std::string activeProfile = (m_selectedConfigIndex >= 0 && m_selectedConfigIndex < (int)m_configProfiles.size())
                ? m_configProfiles[m_selectedConfigIndex]
                : "Default";
            ImGui::TextDisabled("%s: %s", KeyNames[m_key.hotkey], trUI("Save & Hide"));
            ImGui::TextDisabled("%s: %s", trUI("Profile"), activeProfile.c_str());
        }
        ImGui::EndChild();
        ImGui::PopStyleVar();
        ImGui::PopStyleColor();

        ImGui::SameLine();

        // ===== RIGHT MAIN PANE =====
        if (ImGui::BeginChild("##KananMainPane", ImVec2(0.0f, 0.0f), ImGuiChildFlags_None)) {
            // Sticky Header Bar (never scrolls away)
            if (m_selectedMod != nullptr) {
                float backW = ImGui::CalcTextSize(trUI("< Back")).x + ImGui::GetStyle().FramePadding.x * 2.0f + 8.0f;
                if (backW < 76.0f) backW = 76.0f;
                if (ImGui::Button((std::string(trUI("< Back")) + "###DetailBack").c_str(), ImVec2(backW, 0.0f))) {
                    m_selectedMod = nullptr;
                }
                // Escape returns from detail view when not typing in an input field
                if (m_selectedMod != nullptr && !ImGui::GetIO().WantTextInput &&
                    !ImGui::IsPopupOpen(nullptr, ImGuiPopupFlags_AnyPopupId) &&
                    ImGui::IsKeyPressed(ImGuiKey_Escape))
                {
                    m_selectedMod = nullptr;
                }
            }

            if (m_selectedMod != nullptr) {
                ImGui::SameLine();
                ImGui::TextDisabled("%s  /", trSection(m_selectedMod->section));
                ImGui::SameLine();
                ImGui::TextUnformatted(trModName(m_selectedMod->name));

                auto st = getModStatus(m_selectedMod->mod);
                bool fav = isFavoriteMod(m_selectedMod->name);

                const char* badgeText = (st == ModStatus::Enabled) ? trUI("ON") : ((st == ModStatus::Disabled) ? trUI("OFF") : trUI("TOOL"));
                float pillW = ImGui::CalcTextSize(badgeText).x + 16.0f;
                float rightGroupW = pillW + 8.0f + 24.0f + 4.0f;
                float availX = ImGui::GetContentRegionAvail().x;
                if (availX > rightGroupW) {
                    ImGui::SameLine(ImGui::GetWindowContentRegionMax().x - rightGroupW);
                }
                else {
                    ImGui::SameLine();
                }

                // Status pill
                {
                    ImVec2 p = ImGui::GetCursorScreenPos();
                    float h = ImGui::GetFrameHeight();
                    ImVec4 bg = (st == ModStatus::Enabled)
                        ? ImVec4(pal.statusOn.x, pal.statusOn.y, pal.statusOn.z, 0.22f)
                        : ((st == ModStatus::Disabled)
                            ? ImVec4(pal.statusOff.x, pal.statusOff.y, pal.statusOff.z, 0.22f)
                            : pal.accentSoft);
                    ImVec4 fg = (st == ModStatus::Enabled) ? pal.statusOn : ((st == ModStatus::Disabled) ? pal.textMuted : pal.accent);
                    auto* dl = ImGui::GetWindowDrawList();
                    dl->AddRectFilled(p, ImVec2(p.x + pillW, p.y + h), ImGui::GetColorU32(bg), h * 0.5f);
                    ImVec2 tsz = ImGui::CalcTextSize(badgeText);
                    dl->AddText(ImVec2(p.x + (pillW - tsz.x) * 0.5f, p.y + (h - tsz.y) * 0.5f),
                        ImGui::GetColorU32(fg), badgeText);
                    ImGui::Dummy(ImVec2(pillW, h));
                }
                ImGui::SameLine();
                if (drawStarToggleButton("##DetailFav", fav, pal)) {
                    toggleFavoriteMod(m_selectedMod->name);
                }
            }
            else if (m_sidebarView == SidebarView::Settings) {
                ImGui::AlignTextToFramePadding();
                ImGui::TextUnformatted(trUI("Kanan Settings"));
                const bool showSaved = (m_lastSaveTick != 0 && (GetTickCount64() - m_lastSaveTick) < 2200);
                const char* saveLbl = trUI("Save Config");
                float saveBtnW = ImGui::CalcTextSize(saveLbl).x + ImGui::GetStyle().FramePadding.x * 2.0f + 12.0f;
                if (saveBtnW < 100.0f) saveBtnW = 100.0f;
                float savedW = showSaved ? (ImGui::CalcTextSize(trUI("Saved!")).x + 12.0f) : 0.0f;
                ImGui::SameLine(ImGui::GetWindowContentRegionMax().x - saveBtnW - savedW - 4.0f);
                if (showSaved) {
                    ImGui::AlignTextToFramePadding();
                    ImGui::TextColored(pal.statusOn, "%s", trUI("Saved!"));
                    ImGui::SameLine();
                }
                if (ImGui::Button((std::string(saveLbl) + "###SettingsSaveBtn").c_str(), ImVec2(saveBtnW, 0.0f))) {
                    saveConfig();
                }
            }
            else {
                // Sticky Search Bar + Quick Filter Pills
                const bool showQuickPills = (m_sidebarView == SidebarView::Section || m_sidebarView == SidebarView::AllMods);
                const char* filterLabels[3] = { trUI("All"), trUI("On"), trUI("Fav") };
                const float sp = ImGui::GetStyle().ItemSpacing.x;
                float pillBtnW = 54.0f;
                for (int i = 0; i < 3; ++i) {
                    float w = ImGui::CalcTextSize(filterLabels[i]).x + ImGui::GetStyle().FramePadding.x * 2.0f + 4.0f;
                    if (w > pillBtnW) pillBtnW = w;
                }
                const float pillsW = showQuickPills ? (pillBtnW * 3.0f + sp * 2.0f) : 0.0f;
                const bool hasSearch = (m_search[0] != '\0');
                float clearW = hasSearch ? (ImGui::CalcTextSize(trUI("Clear")).x + ImGui::GetStyle().FramePadding.x * 2.0f + 6.0f) : 0.0f;
                if (hasSearch && clearW < 56.0f) clearW = 56.0f;
                float searchW = ImGui::GetContentRegionAvail().x - (hasSearch ? clearW + sp : 0.0f) - (showQuickPills ? pillsW + sp : 0.0f);
                if (searchW < 140.0f) searchW = 140.0f;

                ImGui::SetNextItemWidth(searchW);
                if (m_focusSearchNextFrame) {
                    ImGui::SetKeyboardFocusHere();
                    m_focusSearchNextFrame = false;
                }
                ImGui::InputTextWithHint("##ModernSearch", trUI("Search mods by name, feature, or category... (Ctrl+F)"), m_search, sizeof(m_search));
                if (ImGui::IsItemActive() && ImGui::IsKeyPressed(ImGuiKey_Escape)) {
                    m_search[0] = '\0';
                }
                if (hasSearch) {
                    ImGui::SameLine();
                    if (ImGui::Button((std::string(trUI("Clear")) + "###SearchClear").c_str(), ImVec2(clearW, 0.0f))) {
                        m_search[0] = '\0';
                    }
                }
                if (showQuickPills) {
                    for (int i = 0; i < 3; ++i) {
                        ImGui::SameLine();
                        bool active = (m_quickFilter == i);
                        if (active) {
                            ImGui::PushStyleColor(ImGuiCol_Button, pal.accent);
                            ImGui::PushStyleColor(ImGuiCol_ButtonHovered, pal.accentHover);
                            ImGui::PushStyleColor(ImGuiCol_ButtonActive, pal.accentActive);
                        }
                        char btnId[64];
                        snprintf(btnId, sizeof(btnId), "%s###FilterPill%d", filterLabels[i], i);
                        if (ImGui::Button(btnId, ImVec2(pillBtnW, 0.0f))) {
                            m_quickFilter = i;
                        }
                        if (active) {
                            ImGui::PopStyleColor(3);
                        }
                    }
                }
            }

            ImGui::Spacing();
            ImGui::Separator();
            ImGui::Spacing();

            // ===== SCROLLABLE BODY =====
            if (ImGui::BeginChild("##ContentScroll", ImVec2(0.0f, 0.0f), ImGuiChildFlags_None)) {
                if (m_selectedMod != nullptr) {
                    const char* detailDesc = trModDesc(m_selectedMod->name, m_selectedMod->description);
                    if (detailDesc != nullptr && detailDesc[0] != '\0') {
                        ImGui::PushStyleColor(ImGuiCol_ChildBg, pal.cardBg);
                        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(12.0f, 9.0f));
                        if (ImGui::BeginChild("##ModDescBanner", ImVec2(0.0f, 0.0f),
                                ImGuiChildFlags_Borders | ImGuiChildFlags_AutoResizeY))
                        {
                            ImGui::PushStyleColor(ImGuiCol_Text, pal.textMuted);
                            ImGui::TextWrapped("%s", detailDesc);
                            ImGui::PopStyleColor();
                        }
                        ImGui::EndChild();
                        ImGui::PopStyleVar();
                        ImGui::PopStyleColor();
                        ImGui::Spacing();
                    }

                    ImGui::PushStyleColor(ImGuiCol_ChildBg, pal.cardBg);
                    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(12.0f, 12.0f));
                    if (ImGui::BeginChild("##ModDetailBody", ImVec2(0.0f, 0.0f),
                            ImGuiChildFlags_Borders | ImGuiChildFlags_AutoResizeY))
                    {
                        ImGui::PushID(m_detailOpenSeq);
                        ImGui::PushTextWrapPos(0.0f);
                        float detailItemW = ImGui::GetContentRegionAvail().x * 0.52f;
                        if (detailItemW > 320.0f) detailItemW = 320.0f;
                        if (detailItemW < 140.0f) detailItemW = 140.0f;
                        ImGui::PushItemWidth(detailItemW);
                        // Automatically expand mods whose onUI() starts with TreeNode / CollapsingHeader
                        ImGui::SetNextItemOpen(true, ImGuiCond_Once);
                        m_selectedMod->mod->onUI();
                        ImGui::PopItemWidth();
                        ImGui::PopTextWrapPos();
                        ImGui::PopID();
                    }
                    ImGui::EndChild();
                    ImGui::PopStyleVar();
                    ImGui::PopStyleColor();
                }
                else if (m_sidebarView == SidebarView::Settings) {
                    ImGui::PushStyleColor(ImGuiCol_ChildBg, pal.cardBg);
                    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(12.0f, 12.0f));
                    if (ImGui::BeginChild("##SettingsCard", ImVec2(0.0f, 0.0f),
                            ImGuiChildFlags_Borders | ImGuiChildFlags_AutoResizeY))
                    {
                        ImGui::PushTextWrapPos(0.0f);
                        float settingsItemW = ImGui::GetContentRegionAvail().x * 0.52f;
                        if (settingsItemW > 300.0f) settingsItemW = 300.0f;
                        if (settingsItemW < 140.0f) settingsItemW = 140.0f;
                        ImGui::PushItemWidth(settingsItemW);
                        drawKananSettingsBody();
                        ImGui::PopItemWidth();
                        ImGui::PopTextWrapPos();
                    }
                    ImGui::EndChild();
                    ImGui::PopStyleVar();
                    ImGui::PopStyleColor();
                }
                else {
                    // Re-tokenize search query ONLY when m_search text changes (zero per-frame string allocs)
                    if (m_cachedSearchQuery != m_search) {
                        m_cachedSearchQuery = m_search;
                        m_cachedSearchWords.clear();
                        std::string lowered = asciiLowerCopy(m_cachedSearchQuery);
                        std::istringstream query{ lowered };
                        for (std::string word{}; query >> word; ) {
                            m_cachedSearchWords.push_back(std::move(word));
                        }
                    }
                    const bool isSearching = !m_cachedSearchWords.empty();

                    auto matchesEntry = [&](size_t idx, const Mods::MenuEntry& entry) -> bool {
                        if (!entry.mod || !entry.mod->isAvailable()) return false;

                        if (!isSearching) {
                            if (m_sidebarView == SidebarView::Section && entry.section != m_selectedSection) return false;
                            if (m_sidebarView == SidebarView::EnabledMods && getModStatus(entry.mod) != ModStatus::Enabled) return false;
                            if (m_sidebarView == SidebarView::Favorites && !isFavoriteMod(entry.name)) return false;
                        }

                        if (m_sidebarView == SidebarView::Section || m_sidebarView == SidebarView::AllMods) {
                            if (m_quickFilter == 1 && getModStatus(entry.mod) != ModStatus::Enabled) return false;
                            if (m_quickFilter == 2 && !isFavoriteMod(entry.name)) return false;
                        }

                        if (isSearching && idx < m_menuSearchHaystacks.size()) {
                            const auto& hay = m_menuSearchHaystacks[idx];
                            for (const auto& w : m_cachedSearchWords) {
                                if (hay.find(w) == std::string::npos) return false;
                            }
                        }
                        return true;
                    };

                    const bool multiSection = isSearching || m_sidebarView != SidebarView::Section;
                    bool anyShown = false;

                    auto renderConfigurableCards = [&](const std::vector<const Mods::MenuEntry*>& configs) {
                        const float cardW = ImGui::GetContentRegionAvail().x;
                        const float lineH = ImGui::GetTextLineHeight();
                        const float fontSz = ImGui::GetFontSize();
                        ImFont* font = ImGui::GetFont();
                        const char* cfgLabel = trUI("Configure >");
                        const float cfgBtnW = ImGui::CalcTextSize(cfgLabel).x + ImGui::GetStyle().FramePadding.x * 2.0f + 6.0f;
                        const float cfgBtnH = lineH + ImGui::GetStyle().FramePadding.y * 2.0f;
                        const float starW = 24.0f;
                        const float rightReserve = cfgBtnW + starW + 24.0f;
                        const float textMaxW = (cardW - 32.0f - rightReserve) > 80.0f ? (cardW - 32.0f - rightReserve) : 80.0f;
                        auto* dl = ImGui::GetWindowDrawList();

                        for (const auto* entry : configs) {
                            const char* locName = trModName(entry->name);
                            const char* locDesc = trModDesc(entry->name, entry->description);
                            const bool hasDesc = (locDesc != nullptr && locDesc[0] != '\0');
                            float descH = 0.0f;
                            if (hasDesc) {
                                descH = ImGui::CalcTextSize(locDesc, nullptr, false, textMaxW).y;
                            }
                            float minCardH = (cfgBtnH + 16.0f > lineH + 22.0f) ? (cfgBtnH + 16.0f) : (lineH + 22.0f);
                            float contentH = hasDesc ? (lineH + 4.0f + descH + 18.0f) : minCardH;
                            const float cardH = (contentH > minCardH) ? contentH : minCardH;

                            ImVec2 pos = ImGui::GetCursorScreenPos();
                            ImVec2 cardMax(pos.x + cardW, pos.y + cardH);

                            // Off-screen culling: skip all widget/drawlist work for scrolled-away cards
                            if (!ImGui::IsRectVisible(pos, cardMax)) {
                                ImGui::Dummy(ImVec2(cardW, cardH + 6.0f));
                                continue;
                            }

                            ImGui::PushID(entry);
                            auto st = getModStatus(entry->mod);
                            bool fav = isFavoriteMod(entry->name);
                            bool rec = isRecommendedMod(entry->name);

                            bool cardClicked = ImGui::InvisibleButton("##CardHit", ImVec2((cardW - rightReserve) > 60.0f ? (cardW - rightReserve) : cardW, cardH));
                            bool cardHovered = ImGui::IsItemHovered();

                            dl->AddRectFilled(pos, cardMax, ImGui::GetColorU32(cardHovered ? pal.cardHoverBg : pal.cardBg), 6.0f);
                            dl->AddRect(pos, cardMax, ImGui::GetColorU32(cardHovered ? pal.accent : pal.border), 6.0f, 0, 1.0f);

                            int statusKind = (st == ModStatus::Enabled) ? 2 : ((st == ModStatus::Disabled) ? 1 : 0);
                            float titleY = hasDesc ? (pos.y + 9.0f) : (pos.y + (cardH - lineH) * 0.5f);
                            drawStatusIndicator(dl, ImVec2(pos.x + 18.0f, titleY + lineH * 0.5f), statusKind, pal);

                            float textLeft = pos.x + 32.0f;
                            float textRight = cardMax.x - rightReserve;
                            dl->PushClipRect(ImVec2(textLeft, pos.y), ImVec2(textRight, cardMax.y), true);
                            dl->AddText(font, fontSz, ImVec2(textLeft, titleY),
                                ImGui::GetColorU32(pal.textPrimary), locName);
                            if (rec) {
                                float titleW = ImGui::CalcTextSize(locName).x;
                                float pillH = lineH + 1.0f;
                                float pillX = textLeft + titleW + 8.0f;
                                float pillW = ImGui::CalcTextSize(trUI("Rec")).x + 10.0f;
                                if (pillX + pillW < textRight) {
                                    drawRecPill(dl, ImVec2(pillX, titleY - 0.5f), pillH, pal);
                                }
                            }
                            if (hasDesc) {
                                dl->AddText(font, fontSz, ImVec2(textLeft, titleY + lineH + 4.0f),
                                    ImGui::GetColorU32(pal.textMuted), locDesc, nullptr, textMaxW);
                            }
                            dl->PopClipRect();

                            ImGui::SetCursorScreenPos(ImVec2(cardMax.x - cfgBtnW - starW - 16.0f, pos.y + (cardH - 24.0f) * 0.5f));
                            if (drawStarToggleButton("##Fav", fav, pal)) {
                                toggleFavoriteMod(entry->name);
                            }
                            ImGui::SetCursorScreenPos(ImVec2(cardMax.x - cfgBtnW - 10.0f, pos.y + (cardH - cfgBtnH) * 0.5f));
                            bool cfgClicked = ImGui::Button((std::string(cfgLabel) + "###CfgBtn").c_str(), ImVec2(cfgBtnW, cfgBtnH));

                            ImGui::SetCursorScreenPos(ImVec2(pos.x, cardMax.y + 6.0f));
                            ImGui::Dummy(ImVec2(0.0f, 0.0f));

                            if (cardClicked || cfgClicked) {
                                m_selectedMod = entry;
                                ++m_detailOpenSeq;
                            }
                            ImGui::PopID();
                        }
                    };

                    // Zero-BeginChild 2-column card grid using ImDrawListSplitter with matched row heights
                    // and exact window-local PushTextWrapPos so descriptions never clip past card borders.
                    auto renderToggleCards = [&](const std::vector<const Mods::MenuEntry*>& toggles) {
                        if (toggles.empty()) return;
                        const float availW = ImGui::GetContentRegionAvail().x;
                        const int cols = (availW >= 500.0f) ? 2 : 1;
                        const float gap = 8.0f;
                        const float colW = (cols == 2) ? (availW - gap) * 0.5f : availW;
                        const float winX = ImGui::GetWindowPos().x;
                        const float recPillW = ImGui::CalcTextSize(trUI("Rec")).x + 10.0f;
                        const float lineH = ImGui::GetTextLineHeight();
                        const bool isNonEnglish = (getMenuLanguage() != MenuLanguage::English);
                        auto* dl = ImGui::GetWindowDrawList();

                        for (size_t i = 0; i < toggles.size(); i += static_cast<size_t>(cols)) {
                            ImVec2 rowStart = ImGui::GetCursorScreenPos();
                            float rowMaxY = rowStart.y + 38.0f;
                            ImVec2 cardMins[2]{};
                            int rowCount = 0;

                            // Draw all cards in this row into Channel 1 first so we can equalize row card heights in Channel 0
                            dl->ChannelsSplit(2);
                            dl->ChannelsSetCurrent(1);

                            for (int col = 0; col < cols && (i + static_cast<size_t>(col)) < toggles.size(); ++col) {
                                const auto* entry = toggles[i + static_cast<size_t>(col)];
                                ImVec2 cardMin(rowStart.x + col * (colW + gap), rowStart.y);
                                cardMins[col] = cardMin;
                                ++rowCount;

                                const bool rec = isRecommendedMod(entry->name);
                                const float topRightReserve = 36.0f + (rec ? (recPillW + 6.0f) : 0.0f);

                                ImGui::PushID(entry);
                                ImGui::SetCursorScreenPos(ImVec2(cardMin.x + 10.0f, cardMin.y + 8.0f));
                                ImGui::BeginGroup();
                                // Leave clearance for star + optional Rec badge on the first line
                                float widgetWrapX = (cardMin.x - winX) + colW - topRightReserve;
                                float descWrapX = (cardMin.x - winX) + colW - 12.0f;
                                ImGui::PushTextWrapPos(widgetWrapX);
                                const float cardInnerW = colW - topRightReserve - 16.0f;
                                const float nameW = ImGui::CalcTextSize(entry->name.c_str()).x + ImGui::GetStyle().ItemInnerSpacing.x + 8.0f;
                                const float labelReserve = (nameW > cardInnerW * 0.38f) ? nameW : (cardInnerW * 0.38f);
                                float itemW = cardInnerW - labelReserve;
                                if (itemW < 80.0f) {
                                    itemW = (cardInnerW * 0.50f > 60.0f) ? (cardInnerW * 0.50f) : 60.0f;
                                }
                                ImGui::PushItemWidth(itemW);
                                resetLastPatchUILocalized();
                                entry->mod->onPatchUI();
                                ImGui::PopItemWidth();
                                ImGui::PopTextWrapPos();

                                ImGui::PushTextWrapPos(descWrapX);
                                if (isNonEnglish && !wasLastPatchUILocalized()) {
                                    const char* locName = trModName(entry->name);
                                    if (locName != entry->name.c_str()) {
                                        ImGui::PushStyleColor(ImGuiCol_Text, pal.accent);
                                        ImGui::TextWrapped("%s", locName);
                                        ImGui::PopStyleColor();
                                    }
                                }
                                const char* locDesc = trModDesc(entry->name, entry->description);
                                if (locDesc != nullptr && locDesc[0] != '\0') {
                                    ImGui::PushStyleColor(ImGuiCol_Text, pal.textMuted);
                                    ImGui::TextWrapped("%s", locDesc);
                                    ImGui::PopStyleColor();
                                }
                                ImGui::PopTextWrapPos();
                                ImGui::EndGroup();

                                float contentBottom = ImGui::GetItemRectMax().y;
                                if (rec) {
                                    float pillH = lineH + 1.0f;
                                    ImVec2 pillPos(cardMin.x + colW - 34.0f - recPillW - 4.0f, cardMin.y + 6.0f + (24.0f - pillH) * 0.5f);
                                    drawRecPill(dl, pillPos, pillH, pal);
                                }
                                bool fav = isFavoriteMod(entry->name);
                                ImGui::SetCursorScreenPos(ImVec2(cardMin.x + colW - 32.0f, cardMin.y + 6.0f));
                                if (drawStarToggleButton("##TFav", fav, pal)) {
                                    toggleFavoriteMod(entry->name);
                                }

                                float cardBottom = contentBottom + 9.0f;
                                if (cardBottom > rowMaxY) {
                                    rowMaxY = cardBottom;
                                }
                                ImGui::PopID();
                            }

                            // Draw matched-height backgrounds & borders behind the row in Channel 0
                            dl->ChannelsSetCurrent(0);
                            for (int col = 0; col < rowCount; ++col) {
                                ImVec2 cardMax(cardMins[col].x + colW, rowMaxY);
                                dl->AddRectFilled(cardMins[col], cardMax, ImGui::GetColorU32(pal.cardBg), 6.0f);
                                dl->AddRect(cardMins[col], cardMax, ImGui::GetColorU32(pal.border), 6.0f, 0, 1.0f);
                            }
                            dl->ChannelsMerge();

                            ImGui::SetCursorScreenPos(ImVec2(rowStart.x, rowMaxY + 6.0f));
                            ImGui::Dummy(ImVec2(0.0f, 0.0f));
                        }
                    };

                    for (size_t secIdx = 0; secIdx < sections.size(); ++secIdx) {
                        const auto& sec = sections[secIdx];
                        if (!multiSection && sec != m_selectedSection) {
                            continue;
                        }
                        m_scratchConfigs.clear();
                        m_scratchToggles.clear();

                        for (size_t i = 0; i < menu.size(); ++i) {
                            if (m_menuSectionIndices[i] != static_cast<int>(secIdx) || !matchesEntry(i, menu[i])) {
                                continue;
                            }
                            if (menu[i].isToggle) {
                                m_scratchToggles.push_back(&menu[i]);
                            }
                            else {
                                m_scratchConfigs.push_back(&menu[i]);
                            }
                        }

                        if (m_scratchConfigs.empty() && m_scratchToggles.empty()) {
                            continue;
                        }
                        anyShown = true;

                        ImGui::PushID(static_cast<int>(secIdx));
                        if (multiSection) {
                            ImGui::SeparatorText(trSection(sec));
                            ImGui::Spacing();
                        }
                        else {
                            ImGui::PushStyleColor(ImGuiCol_Text, pal.textPrimary);
                            ImGui::TextUnformatted(trSection(sec));
                            ImGui::PopStyleColor();
                            ImGui::Spacing();
                        }

                        if (!m_scratchConfigs.empty()) {
                            if (!m_scratchToggles.empty() && !multiSection) {
                                ImGui::PushStyleColor(ImGuiCol_Text, pal.textMuted);
                                ImGui::TextUnformatted(trUI("CONFIGURABLE MODS"));
                                ImGui::PopStyleColor();
                                ImGui::Spacing();
                            }
                            renderConfigurableCards(m_scratchConfigs);
                            if (!m_scratchToggles.empty()) {
                                ImGui::Spacing();
                            }
                        }

                        if (!m_scratchToggles.empty()) {
                            if (!m_scratchConfigs.empty() && !multiSection) {
                                ImGui::PushStyleColor(ImGuiCol_Text, pal.textMuted);
                                ImGui::TextUnformatted(trUI("QUICK TOGGLES"));
                                ImGui::PopStyleColor();
                                ImGui::Spacing();
                            }
                            renderToggleCards(m_scratchToggles);
                        }

                        if (multiSection) {
                            ImGui::Spacing();
                        }
                        ImGui::PopID();
                    }

                    if (!anyShown) {
                        ImGui::Spacing();
                        if (isSearching) {
                            ImGui::TextDisabled("%s \"%s\".", trUI("No mods match"), m_search);
                        }
                        else if (m_sidebarView == SidebarView::Favorites || m_quickFilter == 2) {
                            ImGui::TextDisabled("%s", trUI("No favorite mods yet - click the star on any mod to pin it here."));
                        }
                        else if (m_sidebarView == SidebarView::EnabledMods || m_quickFilter == 1) {
                            ImGui::TextDisabled("%s", trUI("No enabled mods in this view."));
                        }
                        else {
                            ImGui::TextDisabled("%s", trUI("No mods in this category."));
                        }
                    }
                }
            }
            ImGui::EndChild();
        }
        ImGui::EndChild();

        ImGui::End();
    }

    void Kanan::drawMods() {
        ImGui::Spacing();
        ImGui::SetNextItemWidth(-FLT_MIN);
        if (ImGui::IsWindowFocused(ImGuiFocusedFlags_RootAndChildWindows) &&
            ImGui::GetIO().KeyCtrl && ImGui::IsKeyPressed(ImGuiKey_F, false))
        {
            ImGui::SetKeyboardFocusHere();
        }
        ImGui::InputTextWithHint("##SearchMods", trUI("Search mods (name or what they do)..."), m_search, sizeof(m_search));
        if (ImGui::IsItemActive() && ImGui::IsKeyPressed(ImGuiKey_Escape)) {
            m_search[0] = '\0';
        }

        // Every word typed must appear somewhere in the mod's name, description or section (English or active language).
        vector<string> words{};
        istringstream query{ asciiLowerCopy(m_search) };

        for (string word{}; query >> word; ) {
            words.push_back(word);
        }

        auto isSearching = !words.empty();
        auto wasSearchCleared = m_wasSearching && !isSearching;

        m_wasSearching = isSearching;

        const bool includeLoc = (getMenuLanguage() != MenuLanguage::English);
        auto isMatch = [&](const Mods::MenuEntry& entry) {
            if (!isSearching) {
                return true;
            }

            std::string raw = entry.name + " " + entry.description + " " + entry.section;
            if (includeLoc) {
                raw += " ";
                raw += trModName(entry.name);
                raw += " ";
                raw += trModDesc(entry.name, entry.description);
                raw += " ";
                raw += trSection(entry.section);
            }
            auto text = asciiLowerCopy(std::move(raw));

            return all_of(words.begin(), words.end(), [&](const string& word) { return text.find(word) != string::npos; });
        };

        auto& menu = m_mods.getMenu();
        auto isAnyMatch = false;

        for (auto& section : m_mods.getSections()) {
            vector<const Mods::MenuEntry*> entries{};

            for (auto& entry : menu) {
                if (entry.section == section && isMatch(entry)) {
                    entries.push_back(&entry);
                }
            }

            if (entries.empty()) {
                continue;
            }

            isAnyMatch = true;

            // Searching opens the sections and mods it finds; clearing the search closes them again.
            if (isSearching || wasSearchCleared) {
                ImGui::SetNextItemOpen(isSearching);
            }

            std::string secHeader = std::string(trSection(section)) + "###ClassicSec_" + section;
            if (!ImGui::CollapsingHeader(secHeader.c_str())) {
                continue;
            }

            ImGui::PushID(section.c_str());

            auto wasToggle = true;

            for (auto entry : entries) {
                // A little room between the section's on/off patches and its mods with settings.
                if (!entry->isToggle && wasToggle && entry != entries.front()) {
                    ImGui::Spacing();
                }

                wasToggle = entry->isToggle;

                if (entry->isToggle) {
                    entry->mod->onPatchUI();
                }
                else {
                    if (isSearching || wasSearchCleared) {
                        ImGui::SetNextItemOpen(isSearching);
                    }

                    entry->mod->onUI();
                }
            }

            ImGui::PopID();
        }

        if (isSearching && !isAnyMatch) {
            ImGui::TextDisabled("%s \"%s\".", trUI("No mods match"), m_search);
        }
    }

    void Kanan::drawAbout() {
        ImGui::SetNextWindowSize(ImVec2{ 475.0f, 275.0f }, ImGuiCond_Appearing);

        if (!ImGui::Begin("About", &m_isAboutOpen)) {
            ImGui::End();
            return;
        }
        
        ImGui::Text("Kanan's New Mabinogi Mod");
        ImGui::Text("https://github.com/cursey/kanan-new");
		ImGui::Text("Modified for MabiPro by Acros");
        ImGui::Text("https://github.com/ryuugana/kanan-mabipro");
        ImGui::Spacing();
        ImGui::TextWrapped(
            "Please come by the repository and let us know if there are "
            "any problems or mods you would like to see added. Contributors "
            "are always welcome!"
        );
        ImGui::Spacing();
        ImGui::Text("Kanan uses the following third-party libraries");
        ImGui::Text("    Dear ImGui (https://github.com/ocornut/imgui)");
        ImGui::Text("    FreeType (https://www.freetype.org/)");
        ImGui::Text("    JSON for Modern C++ (https://github.com/nlohmann/json)");
        ImGui::Text("    MinHook (https://github.com/TsudaKageyu/minhook)");
        ImGui::Text("    Roboto Font (https://fonts.google.com/specimen/Roboto)");
        ImGui::Text("    Metrics GUI (https://github.com/GameTechDev/MetricsGui)");

        ImGui::End();
    }

    void Kanan::drawUpdateMessage()
    {
        ImGui::SetNextWindowSize(ImVec2{ 475.0f, 275.0f }, ImGuiCond_Appearing);
        ImVec2 center = ImGui::GetMainViewport()->GetCenter();
        ImGui::SetNextWindowPos(center, ImGuiCond_Always, ImVec2(0.5f, 0.5f));

        if (!ImGui::Begin("Kanan is not up to date", &m_isUpdateOpen)) {
            ImGui::End();
            return;
        }

        ImGui::Text("Would you like to close MabiPro and auto-update now?");
        ImGui::Dummy(ImVec2{ 30.0f, 30.0f });

        if (ImGui::Button("Yes", ImVec2(ImGui::GetContentRegionAvail().x , 50))) {
            m_isLogOpen = true;
            m_isUpdate = false;
            m_thread = std::thread(&Kanan::updateKanan, this);
        }

        ImGui::Dummy(ImVec2{ 5.0f, 5.0f });

        if (ImGui::Button("Update Later", ImVec2(ImGui::GetContentRegionAvail().x , 50))) {
            m_isUpdate = false;
            ImGui::CloseCurrentPopup();
        }

        ImGui::Dummy(ImVec2{ 5.0f, 5.0f });

        if (ImGui::Button("Disable Updates", ImVec2(ImGui::GetContentRegionAvail().x , 50))) {
            m_isUpdate = false;
            m_isNotifyUpdate = false;
            ImGui::CloseCurrentPopup();
        }

        ImGui::End();
    }

    void Kanan::drawDefaultMods()
    {
        ImGui::SetNextWindowSize(ImVec2{ 475.0f, 275.0f }, ImGuiCond_Appearing);
        ImVec2 center = ImGui::GetMainViewport()->GetCenter();
        ImGui::SetNextWindowPos(center, ImGuiCond_Appearing, ImVec2(0.5f, 0.5f));

        if (!ImGui::Begin("Default Mods", &m_defaultMods)) {
            ImGui::End();
            return;
        }

        ImGui::Text("Would you like to apply recommended default mods?");
        ImGui::Dummy(ImVec2{ 30.0f, 30.0f });

        if (ImGui::Button("Yes", ImVec2(ImGui::GetContentRegionAvail().x , 50))) {
            applyDefaultMods();
            m_defaultMods = false;
            ImGui::CloseCurrentPopup();
        }

        ImGui::Dummy(ImVec2{ 5.0f, 5.0f });

        if (ImGui::Button("No", ImVec2(ImGui::GetContentRegionAvail().x , 50))) {
            m_defaultMods = false;
            ImGui::CloseCurrentPopup();
        }

        ImGui::End();
    }

    void Kanan::Drawmetrics() {

        //different style for if kanan is open or if kanan is closed. if metric is showing is true it will always render on screen.
        ImGui::SetNextWindowSize(ImVec2{ 619.0f, 186.0f }, ImGuiCond_FirstUseEver);
        if (m_isUIOpen) {
            if (!ImGui::Begin("Metrics display", &m_ismetricsopen)) {
                ImGui::End();
                return;
            }
        }
        else {
            if (!ImGui::Begin("Metrics display", nullptr, ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoScrollbar)) {
                ImGui::End();
                return;
            }
        }

        frameTimePlot.DrawList();
        frameTimePlot.DrawHistory();



        ImGui::End();
    }

}

#pragma once

#include <atomic>
#include <memory>
#include <set>
#include <string>
#include <unordered_map>
#include <vector>

#include <Windows.h>

#include "D3D9Hook.hpp"
#include "SDL3GPUHook.hpp"
#include "DInputHook.hpp"
#include "MabiMessageHook.hpp"
#include "WindowsMessageHook.hpp"
#include "Game.hpp"
#include "Mods.hpp"

namespace kanan {
    // This is the main object that sets up all the patches and stuff.
    class Kanan {
    public:
        Kanan(std::string path, HMODULE hmod);

        auto getGame() const {
            return m_game.get();
        }

        auto& getMods() const {
            return m_mods;
        }

		auto& getPath() const {
			return m_path;
		}

        auto getWindow() const {
            return m_wnd;
        }

        auto getD3D9Hook() const {
            return m_d3d9Hook.get();
        }

        auto isUIOpen() {
            return m_isUIOpen;
        }

        auto getHModule() const {
            return m_hmod;
        }

        UINT64 characterId;

    private:
        std::string m_path;
        std::string m_uiConfigPath;
        std::string m_modConfigPath;
        std::string m_updateExecPath;
        std::string m_updateZipPath;
        std::unique_ptr<D3D9Hook> m_d3d9Hook;
        std::unique_ptr<SDL3GPUHook> m_sdl3Hook;
        SDL_GPUCommandBuffer* m_sdlCommandBuffer;
        SDL_GPUTexture* m_sdlSwapchain;
        bool m_isImGuiRendererReady;
        std::unique_ptr<DInputHook> m_dinputHook;
        std::unique_ptr<WindowsMessageHook> m_wmHook;
        std::unique_ptr<MabiMessageHook> m_mesHook;
        std::unique_ptr<Game> m_game;
        Mods m_mods;

        std::thread m_thread;

        bool m_isUIOpen;
        bool m_isLogOpen;
        bool m_isAboutOpen;
        bool m_ismetricsopen;
        bool m_isUpdateOpen;
        bool m_isUpdate;
        bool m_isNotifyUpdate;
        bool m_isMp3Fixed;
        bool m_isMp3Tried{};
        bool m_isVersionChecked{};
        std::atomic_bool m_isNewVersion{};
        // The MabiPro release the client-version warning was ignored for (MabiProVersion.IgnoredRelease).
        std::string m_ignoredMabiProRelease{};
        bool m_interactiveWindows;
        bool m_defaultMods;
        int m_fontSize;
        int m_tmpFontSize;

        bool m_isInitialized;
        std::atomic_bool m_areModsReady;
        bool m_areModsLoaded;
        HMODULE m_hmod;
        HWND m_wnd;
        bool m_modWindowEnabled;

        bool m_isUIOpenByDefault{};

        // The last wiki / tracker button's outcome, shown under the buttons.
        std::string m_pagesStatus{};

        // The mod search box's text, and whether it had any last frame (to collapse what a search
        // opened once it's cleared).
        char m_search[128]{};
        bool m_wasSearching{};

        // Modern UI layout & theme state (persisted in config.txt)
        enum class UITheme : int {
            SlateBlue = 0,
            ErinnGold = 1,
            Classic = 2,
            Emerald = 3,
            Crimson = 4,
            Amethyst = 5,
            Teal = 6,
            Count = 7
        };

        enum class ModStatus {
            Unknown,
            Disabled,
            Enabled
        };

        enum class SidebarView {
            AllMods,
            EnabledMods,
            Favorites,
            Section,
            Settings
        };

        bool m_useModernUI{ true };
        bool m_resizeForLayoutSwitch{ false };
        int m_uiTheme{ static_cast<int>(UITheme::SlateBlue) };
        int m_appliedTheme{ -1 };
        int m_uiLanguage{ 0 };
        int m_pendingLanguage{ 0 };
        int m_indexedLanguage{ -1 };
        bool m_focusSearchNextFrame{ false };
        ULONGLONG m_lastSaveTick{ 0 };
        SidebarView m_sidebarView{ SidebarView::Section };
        std::string m_selectedSection{ "Interface" };
        int m_quickFilter{ 0 }; // 0 = All, 1 = Enabled, 2 = Favorites
        const Mods::MenuEntry* m_selectedMod{ nullptr };
        int m_detailOpenSeq{ 0 };
        std::set<std::string> m_favoriteMods{};
        std::unordered_map<const Mod*, ModStatus> m_modStatusCache{};
        bool m_statusCacheDirty{ true };
        bool m_wasUIOpenLastFrame{ false };

        // Precomputed per-menu-entry search haystacks and cached sidebar counts (zero per-frame allocs)
        struct SectionCounts {
            int total = 0;
            int enabled = 0;
        };
        std::vector<std::string> m_menuSearchHaystacks{};
        std::vector<int> m_menuSectionIndices{};
        std::vector<SectionCounts> m_sectionCounts{};
        int m_totalAvailableMods{ 0 };
        int m_totalEnabledMods{ 0 };
        int m_totalFavoriteMods{ 0 };
        std::string m_cachedSearchQuery{};
        std::vector<std::string> m_cachedSearchWords{};
        std::vector<const Mods::MenuEntry*> m_scratchConfigs{};
        std::vector<const Mods::MenuEntry*> m_scratchToggles{};

        void applyTheme(bool force = false);
        void setUILanguage(int lang);
        void ensureMenuIndexBuilt();
        void refreshModStatusCache(bool force = false);
        void recomputeSidebarCounts();
        ModStatus getModStatus(const Mod* mod) const;
        bool isFavoriteMod(const std::string& name) const;
        void toggleFavoriteMod(const std::string& name);

        void drawClassicUI();
        void drawModernUI();
        void drawKananSettingsBody();

        // Keys like Insert share their virtual-key code with a numpad key when Num Lock is off
        // (Numpad 0 is Insert then), so for those the hotkeys go by DirectInput, which tells the
        // dedicated key from the numpad one: pressed since the last frame.
        bool m_dedicatedKeyPressed[256]{};

        bool wasHotkeyPressed(int key);

        void drawMods();

        void initializeMods();

        // These are callbacks that get called from the hooks that get created.
        void onInitialize();
        void onFrame();
        bool onMessage(HWND wnd, UINT message, WPARAM wParam, LPARAM lParam);

        bool checkVersion();
        void updateKanan();

        void applyDefaultMods();

        void loadConfig();
        void saveConfig();

        bool isAmbientMp3(std::string path);
        void fixMabiProMp3();

        void housingBoard();
        void drawPageButtons();

        void drawUI();
        void drawAbout();
        void drawUpdateMessage();
        void drawDefaultMods();
        void Drawmetrics();

        // Config profiles
        std::string m_configsDirPath;
        std::string m_selectedProfileFile;
        std::vector<std::string> m_configProfiles; // includes "Default" at index 0
        int m_selectedConfigIndex;
        char m_newConfigName[64]{};
        std::string m_configStatusMsg;

        // Pending delete index for confirmation popup (-1 = none)
        int m_pendingDeleteIndex;

        // If true, apply the persisted selected profile when it's safe (deferred until loadConfig)
        bool m_pendingApplySelectedProfile;

        void refreshConfigProfiles();
        void selectConfig(int index);
        void persistSelectedProfile();
        void loadPersistedProfile();

        enum mp3_status_fix {
            no_mp3_found,
            mp3_move_success,
            mp3_move_failure
        };
    };

    extern std::unique_ptr<Kanan> g_kanan;
}

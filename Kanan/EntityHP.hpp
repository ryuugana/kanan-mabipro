#pragma once

#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <unordered_map>

#include <imgui.h>

#include "Mod.hpp"

namespace kanan {
    // Shows the true (unrounded) HP of characters above their in-world name.
    class EntityHP : public Mod {
    public:
        EntityHP();
        virtual ~EntityHP();

        std::string getName() override { return "Entity HP"; }

        void onFrame() override;

        void onUI() override;

        void onConfigLoad(const Config& cfg) override;
        void onConfigSave(Config& cfg) override;

        // Where the labels are drawn.
        enum Mode : int {
            MODE_OVERLAY, // Kanan's overlay, on top of everything
            MODE_IN_GAME, // the client's own name tag layer and font, covered by the interface like names are
        };

    private:
        struct Label {
            float x{ 0.0f };
            float y{ 0.0f };
            float life{ 0.0f };
            float lifeMax{ 0.0f };
            DWORD tick{ 0 };
            // Cached formatted text and measured size so stationary HP values skip snprintf + CalcTextSizeA.
            bool textValid{ false };
            float cachedLife{ 0.0f };
            float cachedLifeMax{ 0.0f };
            float cachedFontSize{ 0.0f };
            int cachedDecimals{ -1 };
            bool cachedShowMax{ false };
            ImVec2 cachedSize{ 0.0f, 0.0f };
            char cachedText[64]{};
        };

        bool m_isEnabled;
        int m_mode;
        bool m_showPlayers;
        bool m_showMonsters;
        bool m_showMax;
        bool m_colorByHP;
        bool m_textShadow;
        bool m_showBox;
        int m_decimals;
        float m_offsetY;
        float m_fontSize;
        float m_boxPadding;
        float m_boxRounding;
        ImVec4 m_textColor;
        ImVec4 m_boxColor;

        bool m_isHooked;
        bool m_canDrawInGame;
        uintptr_t m_nameRangeLoad;

        // Screen pixels per pixel of the name tags and of the interface (MabiPro's Bexon.dll sizes
        // them separately).
        float m_tagScale;
        float m_interfaceScale;
        DWORD m_scaleTick;

        // Chat balloons up over characters, in the name tags' pixels; they hide HP labels behind them.
        struct Balloon {
            float x1, y1, x2, y2;
            DWORD tick;
        };

        // Logs window and chat balloon details for diagnosing which elements hide HP labels.
        // Off by default and not in the menu: set EntityHP.DebugLog=true in config.txt.
        bool m_debugLog;

        // Logs, once a second, how long Entity HP takes per frame and in character updates. Off by
        // default and not in the menu: set EntityHP.PerfLog=true in config.txt.
        bool m_perfLog;

        struct PerfStats {
            int64_t frameTicks;         // QueryPerformanceCounter ticks spent in onFrame
            int64_t frameMaxTicks;
            int64_t updateTicks;        // ticks spent in character updates
            uint32_t frames;
            uint32_t updates;
            uint32_t labels;            // labels drawn
            uint32_t pieces;            // partial pieces drawn for labels behind windows
            uint32_t windows;           // windows read
            DWORD tick;
        };

        PerfStats m_perf;

        // DEBUG LOG: raw chat balloon fields per character, to find which mean "showing" and where
        // the balloon is drawn.
        struct BalloonRaw {
            int16_t anchorX, anchorY;   // the name tag's screen position
            uint8_t created, visible;   // CBalloon window +0xC4, +0xC5 (700.2)
            int16_t window[8];          // CWindow +0x68..+0x76: x, y, width, height and the pick rect
            uint16_t cbWord;            // CBalloon +0x14E (16-bit field zeroed by the CBalloon ctor)
            DWORD tick;
        };

        std::mutex m_labelsMutex;
        std::atomic<bool> m_hasOverlayData{ false };
        std::unordered_map<uintptr_t, Label> m_labels;
        std::unordered_map<uintptr_t, Balloon> m_balloons;
        std::unordered_map<uintptr_t, BalloonRaw> m_balloonDebug;

        void onCharacterUpdate(uintptr_t character);
        void updateScales();
        void formatLabel(float life, float lifeMax, char* text, size_t size) const;
        uint32_t labelColor(float life, float lifeMax) const;
    };
}

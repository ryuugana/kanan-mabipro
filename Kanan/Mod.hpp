#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include <Windows.h>

#include <Config.hpp>

namespace kanan {
    class Mod {
    public:
        virtual std::string getName() { return ""; }

        virtual void onFrame() {}
        // After Kanan has drawn, just before the frame is shown.
        virtual void onFrameDrawn() {}

        virtual void onUI() {}
        virtual void onPatchUI() {}
        virtual bool isAvailable() const { return true; }
        // Fast-path enabled state check: -1 = fall back to config probe, 0 = disabled, 1 = enabled.
        virtual int getQuickEnabledState() const { return -1; }

        virtual bool onWindow() { return false; }

        virtual void onConfigLoad(const Config& cfg) {}
        virtual void onConfigSave(Config& cfg) {}

        virtual bool onMessage(HWND wnd, UINT message, WPARAM wParam, LPARAM lParam) { return true; }

        virtual void onKeyDown(DWORD key) {}
        virtual void onKeyUp(DWORD key) {}
    };
}

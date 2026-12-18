#pragma once

#include <functional>
#include <memory>
#include <vector>

#define DIRECTINPUT_VERSION 0x0800
#include <dinput.h>

#include <FunctionHook.hpp>

namespace kanan {
    class DInputHook {
    public:
        // Callbacks.
        std::function<void(DInputHook&, DWORD key)> onKeyDown{};
        std::function<void(DInputHook&, DWORD key)> onKeyUp{};
        // Every key press, also while Kanan is taking input (onKeyDown isn't called then): for
        // Kanan's own hotkeys.
        std::function<void(DInputHook&, DWORD key)> onAnyKeyDown{};

        DInputHook() = delete;
        DInputHook(const DInputHook& other) = delete;
        DInputHook(DInputHook&& other) = delete;
        DInputHook(HWND wnd);
        virtual ~DInputHook();

        void ignoreInput() {
            m_isIgnoringInput = true;
        }

        void acknowledgeInput() {
            m_isIgnoringInput = false;
        }

        auto isIgnoringInput() const {
            return m_isIgnoringInput;
        }

        auto isValid() const {
            return m_getDeviceDataHook != nullptr && m_getDeviceDataHook->isValid();
        }

        DInputHook& operator=(const DInputHook& other) = delete;
        DInputHook& operator=(DInputHook&& other) = delete;

    private:
        HWND m_wnd;

        std::unique_ptr<FunctionHook> m_getDeviceDataHook;
        std::unique_ptr<FunctionHook> m_setCooperativeLevelHook;

        std::vector<DIDEVICEOBJECTDATA> m_deviceObjectData;

        // The devices already switched to non exclusive since Kanan started taking input.
        std::vector<IDirectInputDevice*> m_reacquiredDevices;

        bool m_isIgnoringInput;

        bool hook();

        static HRESULT WINAPI getDeviceData(IDirectInputDevice* device, DWORD size, LPDIDEVICEOBJECTDATA data, LPDWORD numElements, DWORD flags);
        static HRESULT WINAPI setCooperativeLevel(IDirectInputDevice* device, HWND hwnd, DWORD flags);
    };
}

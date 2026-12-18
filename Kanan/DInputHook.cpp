#define INITGUID

#include <algorithm>

#include <String.hpp>

#include "DInputHook.hpp"
#include "Log.hpp"

using namespace std;

namespace kanan {
static DInputHook* g_dinputHook{nullptr};

DInputHook::DInputHook(HWND wnd)
    : m_wnd{wnd}, m_getDeviceDataHook{nullptr}, m_setCooperativeLevelHook{nullptr}, m_deviceObjectData{}, m_isIgnoringInput{false} {
    if (g_dinputHook == nullptr) {
        g_dinputHook = this;
        if (hook()) {
            log("DInputHook hooked successfully.");
        } else {
            log("DInputHook failed to hook.");
            g_dinputHook = nullptr;
        }
    }
}

DInputHook::~DInputHook() {
    // Explicitly unhook the methods we hooked so we can reset g_dinputHook.
    m_setCooperativeLevelHook.reset();
    m_getDeviceDataHook.reset();

    g_dinputHook = nullptr;
}

bool DInputHook::hook() {
    log("Entering DInputHook::hook().");

    // All we do here is create an IDirectInputDevice so that we can get the
    // addresses of the methods we want to hook from its vtable.
    using DirectInput8CreateFn = HRESULT(WINAPI*)(HINSTANCE, DWORD, REFIID, LPVOID*, LPUNKNOWN);

    auto dinput8 = LoadLibrary(widen("dinput8.dll").c_str());
    auto dinput8Create = (DirectInput8CreateFn)GetProcAddress(dinput8, "DirectInput8Create");

    if (dinput8Create == nullptr) {
        log("Failed to find DirectInput8Create.");
        return false;
    }

    log("Got DirectInput8Create %p", dinput8Create);

    auto instance = (HINSTANCE)GetModuleHandle(nullptr);
    IDirectInput* dinput{nullptr};

    if (FAILED(dinput8Create(instance, DIRECTINPUT_VERSION, IID_IDirectInput8W, (LPVOID*)&dinput, nullptr))) {
        log("Failed to create IDirectInput.");
        return false;
    }

    log("Got IDirectInput %p", dinput);

    IDirectInputDevice* device{nullptr};

    if (FAILED(dinput->CreateDevice(GUID_SysKeyboard, &device, nullptr))) {
        log("Failed to create IDirectInputDevice.");
        dinput->Release();
        return false;
    }

    log("Got IDirectInputDevice %p", device);

    // Get the addresses of the methods we want to hook.
    // Verified in EXL.dll: GetDeviceData is vtable +0x28 (slot 10), SetCooperativeLevel is +0x34 (slot 13).
    auto getDeviceData = (*(uintptr_t**)device)[10];
    auto setCoopLevel = (*(uintptr_t**)device)[13];

    log("Got IDirectInputDevice::GetDeviceData %p", getDeviceData);
    log("Got IDirectInputDevice::SetCooperativeLevel %p", setCoopLevel);

    device->Release();
    dinput->Release();

    // Hook them.
    m_getDeviceDataHook = make_unique<FunctionHook>(getDeviceData, (uintptr_t)&DInputHook::getDeviceData);
    m_setCooperativeLevelHook = make_unique<FunctionHook>(setCoopLevel, (uintptr_t)&DInputHook::setCooperativeLevel);

    return m_getDeviceDataHook->isValid();
}

HRESULT WINAPI DInputHook::setCooperativeLevel(IDirectInputDevice* device, HWND hwnd, DWORD flags) {
    auto dinput = g_dinputHook;
    auto originalSetCooperativeLevel = (decltype(DInputHook::setCooperativeLevel)*)dinput->m_setCooperativeLevelHook->getOriginal();

    // MabiPro's EXL!CConsole switches the DirectInput keyboard back to DISCL_EXCLUSIVE on
    // SetActive (Alt-Tab), LeaveIME (blurring in-game chat), and SetWindowMode. In exclusive
    // mode Windows stops delivering WM_CHAR to WndProc, breaking typing in Kanan's search box.
    // Keep it non-exclusive while Kanan is taking input, and invalidate the reacquired cache
    // whenever the game switches back to exclusive mode.
    if (dinput->m_isIgnoringInput && (flags & DISCL_EXCLUSIVE) != 0) {
        flags = (flags & ~(DISCL_EXCLUSIVE | DISCL_NOWINKEY)) | DISCL_NONEXCLUSIVE;
    }

    auto result = originalSetCooperativeLevel(device, hwnd, flags);

    if ((flags & DISCL_EXCLUSIVE) != 0) {
        auto& reacquired = dinput->m_reacquiredDevices;
        reacquired.erase(remove(reacquired.begin(), reacquired.end(), device), reacquired.end());
    }

    return result;
}

HRESULT DInputHook::getDeviceData(
    IDirectInputDevice* device, DWORD size, LPDIDEVICEOBJECTDATA data, LPDWORD numElements, DWORD flags) {
    auto dinput = g_dinputHook;
    auto originalGetDeviceData = (decltype(DInputHook::getDeviceData)*)dinput->m_getDeviceDataHook->getOriginal();

    // If we are ignoring input then we call the original to remove buffered
    // input events from the devices queue without modifying the out parameters.
    if (dinput->m_isIgnoringInput) {
        // Once per device each time Kanan starts taking input, rather than on every read.
        auto& reacquired = dinput->m_reacquiredDevices;

        if (find(reacquired.begin(), reacquired.end(), device) == reacquired.end()) {
            device->Unacquire();
            device->SetCooperativeLevel(dinput->m_wnd, DISCL_FOREGROUND | DISCL_NONEXCLUSIVE);

            if (SUCCEEDED(device->Acquire())) {
                reacquired.push_back(device);
            }
        }

        if (*numElements == -1 || data == nullptr) // detect buffer flush
        {
            auto hr = originalGetDeviceData(device, size, data, numElements, flags);
            if (FAILED(hr)) {
                reacquired.erase(remove(reacquired.begin(), reacquired.end(), device), reacquired.end());
            }
            return hr;
        } else {
            dinput->m_deviceObjectData.resize(*numElements);

            auto hr = originalGetDeviceData(device, size, dinput->m_deviceObjectData.data(), numElements, flags);
            if (FAILED(hr)) {
                reacquired.erase(remove(reacquired.begin(), reacquired.end(), device), reacquired.end());
                *numElements = 0;
                return DI_OK;
            }

            if (flags == 0 && dinput->onAnyKeyDown && size <= sizeof(DIDEVICEOBJECTDATA)) {
                auto start = (uintptr_t)dinput->m_deviceObjectData.data();

                for (DWORD i = 0; i < *numElements; ++i) {
                    auto obj_data = (DIDEVICEOBJECTDATA*)(start + i * size);

                    if (obj_data->dwData & (1 << 7)) {
                        dinput->onAnyKeyDown(*dinput, obj_data->dwOfs);
                    }
                }
            }
        }

        *numElements = 0;

        return DI_OK;
    }

    dinput->m_reacquiredDevices.clear();

    auto result = originalGetDeviceData(device, size, data, numElements, flags);

    if (flags == 0) {
        // Call callbacks for key presses and releases.
        // Note: DIDEVICEOBJECTDATA can have different sizes based on what version of DInput was used, so we go through
        // them in a way that the size of the struct doesn't matter.
        struct DeviceObjectData {
            DWORD key;
            DWORD data;
        };

        auto start = (uintptr_t)data;
        auto end = start + size * *numElements;

        for (auto i = start; i < end; i += size) {
            auto obj_data = (DeviceObjectData*)i;

            // According to the documentation for DIDEVICEOBJECTDATA:
            // For button input, only the low byte of dwData is significant. The high bit of the low byte is set if the
            // button was pressed; it is clear if the button was released.
            if (obj_data->data & (1 << 7)) {
                if (dinput->onKeyDown) {
                    dinput->onKeyDown(*dinput, obj_data->key);
                }

                if (dinput->onAnyKeyDown) {
                    dinput->onAnyKeyDown(*dinput, obj_data->key);
                }
            } else {
                if (dinput->onKeyUp) {
                    dinput->onKeyUp(*dinput, obj_data->key);
                }
            }
        }
    }

    return result;
}
} // namespace kanan

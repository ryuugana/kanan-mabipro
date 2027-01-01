#include <Windows.h>

#include <SDL3/SDL_gpu.h>
#include <SDL3/SDL_properties.h>
#include <SDL3/SDL_video.h>

#include <cstring>
#include <memory>
#include <mutex>

#include <FunctionHook.hpp>

#include "Log.hpp"
#include "SDL3GPUHook.hpp"

namespace kanan {
    using CreateGPUDeviceWithPropertiesFn = SDL_GPUDevice* (SDLCALL*)(SDL_PropertiesID);
    using ClaimWindowForGPUDeviceFn = bool (SDLCALL*)(SDL_GPUDevice*, SDL_Window*);
    using WaitAndAcquireGPUSwapchainTextureFn = bool (SDLCALL*)(SDL_GPUCommandBuffer*, SDL_Window*, SDL_GPUTexture**, Uint32*, Uint32*);
    using SubmitGPUCommandBufferFn = bool (SDLCALL*)(SDL_GPUCommandBuffer*);
    using SubmitAndAcquireFenceFn = SDL_GPUFence* (SDLCALL*)(SDL_GPUCommandBuffer*);
    using WaitForGPUFencesFn = bool (SDLCALL*)(SDL_GPUDevice*, bool, SDL_GPUFence* const*, Uint32);
    using AcquireGPUCommandBufferFn = SDL_GPUCommandBuffer* (SDLCALL*)(SDL_GPUDevice*);
    using BlitGPUTextureFn = void (SDLCALL*)(SDL_GPUCommandBuffer*, const SDL_GPUBlitInfo*);

    static SDL3GPUHook* g_sdl3Hook{ nullptr };
    static std::unique_ptr<FunctionHook> g_createHook{};
    static std::unique_ptr<FunctionHook> g_claimHook{};
    static std::unique_ptr<FunctionHook> g_waitHook{};
    static std::unique_ptr<FunctionHook> g_submitHook{};
    static std::unique_ptr<FunctionHook> g_submitFenceHook{};
    static std::unique_ptr<FunctionHook> g_waitFencesHook{};
    static std::unique_ptr<FunctionHook> g_acquireCmdHook{};
    static std::unique_ptr<FunctionHook> g_blitHook{};
    static std::mutex g_frameMutex{};

    static SDL_GPUDevice* g_device{ nullptr };
    static SDL_Window* g_window{ nullptr };
    static SDL_GPUTextureFormat g_swapchainFormat{ SDL_GPU_TEXTUREFORMAT_INVALID };

    // The game keeps several command buffers in flight: SDL_WaitAndAcquireGPUSwapchainTexture is
    // called with one (often not the one it submits right after), and that command buffer is
    // submitted a few frames later. So remember every acquired swapchain (command buffer ->
    // texture/size) and consume the matching one when its command buffer is submitted.
    struct PendingSwapchain {
        SDL_GPUCommandBuffer* commandBuffer;
        SDL_GPUTexture* texture;
        uint32_t width;
        uint32_t height;
    };

    static PendingSwapchain g_pending[16]{};
    static int g_pendingCount{ 0 };
    static int g_waitCount{ 0 };
    static int g_hitCount{ 0 };

    static void addPendingSwapchain(SDL_GPUCommandBuffer* commandBuffer, SDL_GPUTexture* texture, uint32_t width, uint32_t height) {
        // Drop an entry for the same command buffer (a re-acquire).
        for (int i = 0; i < g_pendingCount; ++i) {
            if (g_pending[i].commandBuffer == commandBuffer) {
                g_pending[i].texture = texture;
                g_pending[i].width = width;
                g_pending[i].height = height;
                return;
            }
        }

        if (g_pendingCount == (int)(sizeof(g_pending) / sizeof(g_pending[0]))) {
            memmove(&g_pending[0], &g_pending[1], sizeof(g_pending[0]) * (g_pendingCount - 1));
            --g_pendingCount;
        }

        g_pending[g_pendingCount++] = { commandBuffer, texture, width, height };
    }

    static bool takePendingSwapchain(SDL_GPUCommandBuffer* commandBuffer, SDL_GPUTexture** texture, uint32_t* width, uint32_t* height) {
        for (int i = 0; i < g_pendingCount; ++i) {
            if (g_pending[i].commandBuffer == commandBuffer && g_pending[i].texture != nullptr) {
                *texture = g_pending[i].texture;
                *width = g_pending[i].width;
                *height = g_pending[i].height;
                g_pending[i] = g_pending[--g_pendingCount];
                return true;
            }
        }

        return false;
    }

    // 701.1 on Wine/Proton: the game can create its SDL GPU device and claim the window before
    // Kanan's SDL3 GPU hooks are installed, so the create/claim detours never run. Record the
    // device / window from whichever hooked call still gets them (the game acquires its command
    // buffers with SDL_AcquireGPUCommandBuffer and waits with SDL_WaitForGPUFences).
    static void rememberDevice(SDL_GPUDevice* device) {
        if (device == nullptr) {
            return;
        }

        if (device != g_device) {
            log("[SDL3GPUHook] device %p (seen by a later SDL3 GPU call)", (void*)device);
            g_device = device;
        }

        if (g_window != nullptr) {
            g_swapchainFormat = SDL_GetGPUSwapchainTextureFormat(g_device, g_window);
        }
    }

    static void rememberWindow(SDL_Window* window) {
        if (window == nullptr) {
            return;
        }

        if (window != g_window) {
            log("[SDL3GPUHook] window %p (seen by a later SDL3 GPU call)", (void*)window);
            g_window = window;
        }

        if (g_device != nullptr) {
            g_swapchainFormat = SDL_GetGPUSwapchainTextureFormat(g_device, g_window);
        }
    }

    static SDL_GPUDevice* SDLCALL detourCreateGPUDeviceWithProperties(SDL_PropertiesID props) {
        auto original = (CreateGPUDeviceWithPropertiesFn)g_createHook->getOriginal();
        auto device = original(props);

        if (device != nullptr) {
            g_device = device;
            log("[SDL3GPUHook] SDL_CreateGPUDeviceWithProperties -> device %p", (void*)device);
        }

        return device;
    }

    static bool SDLCALL detourClaimWindowForGPUDevice(SDL_GPUDevice* device, SDL_Window* window) {
        auto original = (ClaimWindowForGPUDeviceFn)g_claimHook->getOriginal();
        auto ok = original(device, window);

        if (ok) {
            if (device != nullptr) {
                g_device = device;
            }

            if (window != nullptr) {
                g_window = window;

                if (g_device != nullptr) {
                    g_swapchainFormat = SDL_GetGPUSwapchainTextureFormat(g_device, g_window);
                }
            }

            log("[SDL3GPUHook] SDL_ClaimWindowForGPUDevice -> device %p window %p format %d",
                (void*)g_device, (void*)g_window, (int)g_swapchainFormat);
        }

        return ok;
    }

    static bool SDLCALL detourWaitAndAcquireGPUSwapchainTexture(SDL_GPUCommandBuffer* commandBuffer, SDL_Window* window,
        SDL_GPUTexture** texture, Uint32* width, Uint32* height) {
        auto original = (WaitAndAcquireGPUSwapchainTextureFn)g_waitHook->getOriginal();
        auto ok = original(commandBuffer, window, texture, width, height);

        if (ok) {
            rememberWindow(window);
        }

        if (ok && texture != nullptr && *texture != nullptr) {
            ++g_waitCount;
            addPendingSwapchain(commandBuffer, *texture, width != nullptr ? *width : 0, height != nullptr ? *height : 0);
        }

        return ok;
    }

    // The game renders each frame into its own scene texture and then blits that into the
    // swapchain texture (SDL_BlitGPUTexture), so this is Kanan's frame point: when the blit's
    // destination is the swapchain texture of the frame, onPresentBlit runs first and draws the
    // overlay into the scene texture, and the game's own blit carries it to the screen.
    // (Drawing our own render pass straight onto the swapchain texture made D3D12's Present fail
    // with DXGI_ERROR_ACCESS_DENIED: device removal -> the game reset its GPU device every frame.)
    static void SDLCALL detourBlitGPUTexture(SDL_GPUCommandBuffer* commandBuffer, const SDL_GPUBlitInfo* info) {
        auto original = (BlitGPUTextureFn)g_blitHook->getOriginal();
        auto self = g_sdl3Hook;

        if (self != nullptr && info != nullptr && info->destination.texture != nullptr && self->onPresentBlit) {
            SDL_GPUTexture* dst = info->destination.texture;
            SDL_GPUTexture* src = info->source.texture;
            uint32_t width = 0;
            uint32_t height = 0;
            bool isSwapchain = false;

            for (int i = 0; i < g_pendingCount; ++i) {
                if (g_pending[i].texture == dst) {
                    width = g_pending[i].width;
                    height = g_pending[i].height;
                    isSwapchain = true;
                    break;
                }
            }

            if (isSwapchain) {
                ++g_hitCount;
                if (g_hitCount <= 3 || g_hitCount % 120 == 0) {
                    log("[SDL3GPUHook] present blit #%d cmd %p src %p dst %p", (int)g_hitCount, (void*)commandBuffer, (void*)src, (void*)dst);
                }

                std::unique_lock<std::mutex> lock(g_frameMutex, std::try_to_lock);

                if (lock.owns_lock()) {
                    self->onPresentBlit(commandBuffer, src, dst, width, height);
                }
            }
        }

        original(commandBuffer, info);
    }

    static bool SDLCALL detourSubmitGPUCommandBuffer(SDL_GPUCommandBuffer* commandBuffer) {
        auto original = (SubmitGPUCommandBufferFn)g_submitHook->getOriginal();

        const bool ok = original(commandBuffer);
        if (!ok) {
            static int dbgFails = 0;
            if (++dbgFails <= 20) log("[SDL3GPUHook] SDL_SubmitGPUCommandBuffer FAILED: %s", SDL_GetError());
        }
        return ok;
    }

    static SDL_GPUFence* SDLCALL detourSubmitAndAcquireFence(SDL_GPUCommandBuffer* commandBuffer) {
        auto original = (SubmitAndAcquireFenceFn)g_submitFenceHook->getOriginal();
        auto fence = original(commandBuffer);
        if (fence == nullptr) {
            static int dbgFails = 0;
            if (++dbgFails <= 10) log("[SDL3GPUHook] SDL_SubmitGPUCommandBufferAndAcquireFence FAILED: %s", SDL_GetError());
        }
        return fence;
    }

    static bool SDLCALL detourWaitForGPUFences(SDL_GPUDevice* device, bool waitAll, SDL_GPUFence* const* fences, Uint32 numFences) {
        auto original = (WaitForGPUFencesFn)g_waitFencesHook->getOriginal();
        auto ok = original(device, waitAll, fences, numFences);
        rememberDevice(device);
        if (!ok) {
            static int dbgFails = 0;
            if (++dbgFails <= 10) log("[SDL3GPUHook] SDL_WaitForGPUFences FAILED: %s", SDL_GetError());
        }
        return ok;
    }

    static SDL_GPUCommandBuffer* SDLCALL detourAcquireGPUCommandBuffer(SDL_GPUDevice* device) {
        auto original = (AcquireGPUCommandBufferFn)g_acquireCmdHook->getOriginal();
        auto cmd = original(device);
        if (cmd != nullptr) {
            rememberDevice(device);
        }
        if (cmd == nullptr) {
            static int dbgFails = 0;
            if (++dbgFails <= 10) log("[SDL3GPUHook] SDL_AcquireGPUCommandBuffer FAILED: %s", SDL_GetError());
        }
        return cmd;
    }

    SDL3GPUHook::SDL3GPUHook()
        : m_isValid{ false } {
        g_sdl3Hook = this;

        // SDL3.dll is an import of Renderer2.dll; it may still be loading when Kanan's thread
        // starts, so give it a few seconds.
        HMODULE sdl3 = nullptr;

        for (int i = 0; i < 200 && sdl3 == nullptr; ++i) {
            sdl3 = GetModuleHandleA("SDL3.dll");

            if (sdl3 == nullptr) {
                Sleep(50);
            }
        }

        if (sdl3 == nullptr) {
            log("[SDL3GPUHook] SDL3.dll is not loaded; the frame hook is off.");
            return;
        }

        auto create = (uintptr_t)GetProcAddress(sdl3, "SDL_CreateGPUDeviceWithProperties");
        auto claim = (uintptr_t)GetProcAddress(sdl3, "SDL_ClaimWindowForGPUDevice");
        auto wait = (uintptr_t)GetProcAddress(sdl3, "SDL_WaitAndAcquireGPUSwapchainTexture");
        auto submit = (uintptr_t)GetProcAddress(sdl3, "SDL_SubmitGPUCommandBuffer");
        auto blit = (uintptr_t)GetProcAddress(sdl3, "SDL_BlitGPUTexture");

        if (create == 0 || claim == 0 || wait == 0 || submit == 0 || blit == 0) {
            log("[SDL3GPUHook] SDL3 GPU entry points not found (%p %p %p %p %p).",
                (void*)create, (void*)claim, (void*)wait, (void*)submit, (void*)blit);
            return;
        }

        g_createHook = std::make_unique<FunctionHook>(create, (uintptr_t)&detourCreateGPUDeviceWithProperties);
        g_claimHook = std::make_unique<FunctionHook>(claim, (uintptr_t)&detourClaimWindowForGPUDevice);
        g_waitHook = std::make_unique<FunctionHook>(wait, (uintptr_t)&detourWaitAndAcquireGPUSwapchainTexture);
        g_submitHook = std::make_unique<FunctionHook>(submit, (uintptr_t)&detourSubmitGPUCommandBuffer);

        if (auto fn = (uintptr_t)GetProcAddress(sdl3, "SDL_SubmitGPUCommandBufferAndAcquireFence")) {
            g_submitFenceHook = std::make_unique<FunctionHook>(fn, (uintptr_t)&detourSubmitAndAcquireFence);
        }
        if (auto fn = (uintptr_t)GetProcAddress(sdl3, "SDL_WaitForGPUFences")) {
            g_waitFencesHook = std::make_unique<FunctionHook>(fn, (uintptr_t)&detourWaitForGPUFences);
        }
        if (auto fn = (uintptr_t)GetProcAddress(sdl3, "SDL_AcquireGPUCommandBuffer")) {
            g_acquireCmdHook = std::make_unique<FunctionHook>(fn, (uintptr_t)&detourAcquireGPUCommandBuffer);
        }
        if (auto fn = (uintptr_t)GetProcAddress(sdl3, "SDL_BlitGPUTexture")) {
            g_blitHook = std::make_unique<FunctionHook>(fn, (uintptr_t)&detourBlitGPUTexture);
        }

        m_isValid = g_createHook->isValid() && g_claimHook->isValid() && g_waitHook->isValid() &&
            g_submitHook->isValid() && g_blitHook != nullptr && g_blitHook->isValid();

        log("[SDL3GPUHook] %s (create %p, claim %p, wait %p, submit %p, blit %p)",
            m_isValid ? "Hooked the SDL3 GPU frame" : "Failed to hook the SDL3 GPU frame",
            (void*)create, (void*)claim, (void*)wait, (void*)submit, (void*)blit);
    }

    SDL3GPUHook::~SDL3GPUHook() {
        g_createHook.reset();
        g_claimHook.reset();
        g_waitHook.reset();
        g_submitHook.reset();
        g_submitFenceHook.reset();
        g_waitFencesHook.reset();
        g_acquireCmdHook.reset();
        g_blitHook.reset();

        if (g_sdl3Hook == this) {
            g_sdl3Hook = nullptr;
        }
    }

    bool SDL3GPUHook::isValid() const {
        return m_isValid;
    }

    SDL_GPUDevice* SDL3GPUHook::getDevice() const {
        return g_device;
    }

    SDL_Window* SDL3GPUHook::getWindow() const {
        return g_window;
    }

    int SDL3GPUHook::getSwapchainFormat() const {
        return (int)g_swapchainFormat;
    }

    void* SDL3GPUHook::getHWND() const {
        SDL_Window* window = g_window;

        if (window == nullptr) {
            // The claim hook may have missed the window (the device was made before Kanan's hooks
            // were in, see rememberWindow). SDL knows its windows; the game's is the one there is.
            int count = 0;
            SDL_Window** windows = SDL_GetWindows(&count);

            if (windows != nullptr && count > 0) {
                window = windows[0];
            }

            SDL_free(windows);
        }

        if (window == nullptr) {
            return nullptr;
        }

        auto props = SDL_GetWindowProperties(window);

        return SDL_GetPointerProperty(props, SDL_PROP_WINDOW_WIN32_HWND_POINTER, nullptr);
    }
}

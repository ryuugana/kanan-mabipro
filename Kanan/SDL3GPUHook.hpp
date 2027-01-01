#pragma once

#include <cstdint>
#include <functional>

struct SDL_GPUDevice;
struct SDL_GPUCommandBuffer;
struct SDL_GPUTexture;
struct SDL_GPURenderPass;
struct SDL_Window;

namespace kanan {
    // 701.1: Renderer2.dll renders through SDL3's GPU API (SDL_GPU, D3D12 backend) instead of
    // D3D9, so there is no IDirect3DDevice9::Present to hook any more. This hooks the SDL3.dll
    // exports Renderer2 calls:
    //   SDL_CreateGPUDeviceWithProperties     -> the SDL_GPUDevice* (the game makes several)
    //   SDL_ClaimWindowForGPUDevice           -> the SDL_Window* and the swapchain format
    //   SDL_WaitAndAcquireGPUSwapchainTexture -> the frame's command buffer + swapchain texture
    //   SDL_BlitGPUTexture                    -> the frame's present blit (scene texture ->
    //                                            swapchain texture): onPresentBlit runs first
    // The game renders the scene into its own scene texture and then blits that into the swapchain
    // texture, so onFrame runs inside the present-blit hook (builds the ImGui frame and records
    // its uploads in the command buffer), and onPresentBlit(cmd, sceneTexture, swapchain, w, h)
    // then draws the overlay into the scene texture before the game's blit copies it out.
    // Drawing our own render pass straight onto the swapchain texture is not an option: it makes
    // D3D12's Present fail (DXGI_ERROR_ACCESS_DENIED -> device removal).
    class SDL3GPUHook {
    public:
        // command buffer, swapchain texture, width, height
        std::function<void(SDL_GPUCommandBuffer*, SDL_GPUTexture*, uint32_t, uint32_t)> onFrame;
        // Called just before the game blits its scene texture into the swapchain texture
        // (command buffer, scene/source texture, swapchain texture, width, height).
        std::function<void(SDL_GPUCommandBuffer*, SDL_GPUTexture*, SDL_GPUTexture*, uint32_t, uint32_t)> onPresentBlit;

        SDL3GPUHook();
        ~SDL3GPUHook();

        bool isValid() const;

        SDL_GPUDevice* getDevice() const;
        SDL_Window* getWindow() const;
        int getSwapchainFormat() const;   // SDL_GPUTextureFormat, 0 while unknown
        void* getHWND() const;            // the game window (from the SDL window properties)

    private:
        bool m_isValid;
    };
}

#pragma once

#include <cstdint>
#include <cstring>

#include <imgui.h>

// From imgui_internal.h (declared here rather than included: Core/Config.hpp defines
// IMGUI_DEFINE_MATH_OPERATORS after imgui.h may already have been included, which makes
// imgui_internal.h fail with an #error).
namespace ImGui {
    IMGUI_API void RegisterUserTexture(ImTextureData* tex);
    IMGUI_API void UnregisterUserTexture(ImTextureData* tex);
}

namespace kanan {
    // An ImGui texture built from RGBA32 pixels (4 bytes a pixel: R, G, B, A), for the ImGui
    // backend in use. ImGui 1.92 owns the GPU texture: the backend creates it and uploads the
    // pixels from the ImTextureData on the next frame (DX9 on x86, SDL_GPU on 701.1 x64).
    //
    // The mods used to make IDirect3DTexture9 with the game's D3D9 device and pass it as
    // ImTextureID. On 701.1 that device is only the dummy Kanan made to read the vtable, and the
    // SDL_GPU backend wants an SDL_GPUTexture* - drawing such a texture bound garbage (or did
    // nothing). Draw with tex->GetTexRef(); free with destroyImGuiTexture.
    inline ImTextureData* createImGuiTextureRGBA(const void* rgba, int width, int height) {
        if (rgba == nullptr || width <= 0 || height <= 0) {
            return nullptr;
        }

        auto tex = IM_NEW(ImTextureData)();
        tex->Create(ImTextureFormat_RGBA32, width, height);
        memcpy(tex->GetPixels(), rgba, (size_t)width * height * 4);
        tex->SetStatus(ImTextureStatus_WantCreate);
        ImGui::RegisterUserTexture(tex);

        return tex;
    }

    inline void destroyImGuiTexture(ImTextureData*& tex) {
        if (tex == nullptr) {
            return;
        }

        ImGui::UnregisterUserTexture(tex);
        tex->SetStatus(ImTextureStatus_WantDestroy);
        IM_DELETE(tex);
        tex = nullptr;
    }

    // D3DCOLOR (0xAARRGGBB, what the mods' pixel readers produce) to RGBA32 bytes.
    inline void d3dColorBytesToRgba(uint32_t argb, uint8_t* out) {
        out[0] = (uint8_t)((argb >> 16) & 0xFF);
        out[1] = (uint8_t)((argb >> 8) & 0xFF);
        out[2] = (uint8_t)(argb & 0xFF);
        out[3] = (uint8_t)((argb >> 24) & 0xFF);
    }
}

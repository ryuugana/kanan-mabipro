#include "CookingOverlay.hpp"
#include "ImGuiTexture.hpp"
#include "Kanan.hpp"
#include "Log.hpp"
#include "resource.h"

#include <Windows.h>
#include <vector>
#include <algorithm> // for clamp

using namespace kanan;

CookingOverlay::CookingOverlay()
    : m_isEnabled(false),
    m_texture(nullptr),
    m_w(0),
    m_h(0),
    m_scale(1.0f),
    m_replaceColor(0.0f, 0.0f, 0.0f, 1.0f)
{
}

CookingOverlay::~CookingOverlay() {
    releaseTexture();
}

void CookingOverlay::onUI() {
    if (ImGui::TreeNode(getName().c_str())) {
        ImGui::TextWrapped("Displays a cooking ruler in a transparent window.");
        ImGui::Dummy(ImVec2{ 5.0f, 5.0f });

        ImGui::Checkbox("Enable Cooking Overlay", &m_isEnabled);

        // Scale control: 1.0 = original size. Allow some reasonable range.
        ImGui::Spacing();
        ImGui::Text("Scale:");
        if (ImGui::InputFloat("##CookingOverlayScale", &m_scale, 0.05f, 0.25f, "%.2f")) {
            // clamp to avoid zero/negative sizes
            m_scale = std::max(0.05f, m_scale);
        }
        ImGui::SameLine();
        if (ImGui::Button("Reset")) {
            m_scale = 1.0f;
        }

        ImGui::Spacing();
        ImGui::Text("Color:");
        // ColorEdit4 returns true when the color was changed; if changed, drop texture so it will be recreated with new color
        if (ImGui::ColorEdit4("##CookingOverlayReplaceColor", reinterpret_cast<float*>(&m_replaceColor))) {
            releaseTexture();
        }

        ImGui::TreePop();
    }
}

bool CookingOverlay::onWindow() {
    if (!m_isEnabled) {
        // ensure we don't keep GPU resources when disabled
        if (m_texture) {
            releaseTexture();
        }
        return false;
    }

    // Try to create texture if needed
    ensureTexture();

    drawWindow();

    return m_isEnabled;
}

void CookingOverlay::drawWindow() {
    // Transparent background
    ImGui::PushStyleColor(ImGuiCol_WindowBg, IM_COL32(0, 0, 0, 0));

    // Compute scaled size
    const float baseW = (m_w > 0) ? static_cast<float>(m_w) : 256.0f;
    const float baseH = (m_h > 0) ? static_cast<float>(m_h) : 256.0f;
    const float scaledW = baseW * m_scale;
    const float scaledH = baseH * m_scale;

    // Set the window size slightly larger to the scaled texture size so it fits.
    ImGui::SetNextWindowSize(ImVec2{ scaledW + 15, scaledH + 20 }, ImGuiCond_Always);

    // No title bar/resize to resemble an overlay
    if (!ImGui::Begin("CookingOverlay", &m_isEnabled,
        ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoScrollbar)) {
        ImGui::End();
        ImGui::PopStyleColor();
        return;
    }

    if (m_texture) {
        ImGui::Image(m_texture->GetTexRef(), ImVec2{ scaledW, scaledH });
    }
    else {
        ImGui::Text("Loading cooking overlay...");
    }

    ImGui::End();
    ImGui::PopStyleColor();
}

bool CookingOverlay::ensureTexture() {
    // If texture already exists, nothing to do
    if (m_texture) {
        return true;
    }

    // Create texture from bitmap resource
    try {
        createTextureFromResource();
    }
    catch (...) {
        // If creation fails, ensure texture is null
        releaseTexture();
        return false;
    }

    return m_texture != nullptr;
}

void CookingOverlay::createTextureFromResource() {
    // Load HBITMAP from module resources (expects the bitmap compiled as a resource)
    HMODULE hmod = g_kanan->getHModule();
    if (hmod == nullptr) {
        return;
    }

    // Use LoadImage with LR_CREATEDIBSECTION to get a DIB section for easy access
    HBITMAP hBmp = (HBITMAP)LoadImage(hmod, MAKEINTRESOURCE(IDB_BITMAP1), IMAGE_BITMAP, 0, 0, LR_CREATEDIBSECTION);
    if (hBmp == nullptr) {
        log("[CookingOverlay] Failed to LoadImage resource IDB_BITMAP1");
        return;
    }

    BITMAP bm{};
    if (GetObject(hBmp, sizeof(BITMAP), &bm) == 0) {
        log("[CookingOverlay] GetObject failed for HBITMAP");
        DeleteObject(hBmp);
        return;
    }

    const int width = bm.bmWidth;
    const int height = bm.bmHeight;

    // Prepare BITMAPINFO to retrieve 32-bit BGRA pixels (top-down)
    BITMAPINFO bi{};
    bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bi.bmiHeader.biWidth = width;
    // negative height -> top-down DIB (so rows are in top-to-bottom order)
    bi.bmiHeader.biHeight = -height;
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 32;
    bi.bmiHeader.biCompression = BI_RGB;

    std::vector<uint8_t> pixels;
    pixels.resize(width * height * 4);

    HDC screenDC = GetDC(NULL);
    HDC memDC = CreateCompatibleDC(screenDC);
    HGDIOBJ oldBmp = SelectObject(memDC, hBmp);

    // GetDIBits will fill the pixels buffer with BGRA (B G R A) — A may be zero for BMPs
    if (GetDIBits(memDC, hBmp, 0, height, pixels.data(), &bi, DIB_RGB_COLORS) == 0) {
        log("[CookingOverlay] GetDIBits failed");
        SelectObject(memDC, oldBmp);
        DeleteDC(memDC);
        ReleaseDC(NULL, screenDC);
        DeleteObject(hBmp);
        return;
    }

    SelectObject(memDC, oldBmp);
    DeleteDC(memDC);
    ReleaseDC(NULL, screenDC);
    // we can delete the HBITMAP now
    DeleteObject(hBmp);

    // Convert BGRA source pixels to RGBA32 for ImGui's texture data
    std::vector<uint8_t> rgba;
    rgba.resize(static_cast<size_t>(width) * height * 4);
    auto dst = rgba.data();
    const uint8_t* src = pixels.data();
    const bool srcHad32 = (bm.bmBitsPixel == 32);
    const bool premultiplyAlpha = false; // set true if your pipeline expects premultiplied alpha

    // Precompute replacement color bytes
    uint8_t repR = static_cast<uint8_t>(std::clamp(m_replaceColor.x, 0.0f, 1.0f) * 255.0f);
    uint8_t repG = static_cast<uint8_t>(std::clamp(m_replaceColor.y, 0.0f, 1.0f) * 255.0f);
    uint8_t repB = static_cast<uint8_t>(std::clamp(m_replaceColor.z, 0.0f, 1.0f) * 255.0f);
    uint8_t repA = static_cast<uint8_t>(std::clamp(m_replaceColor.w, 0.0f, 1.0f) * 255.0f);

    for (int y = 0; y < height; ++y) {
        uint8_t* dstRow = dst + (static_cast<size_t>(y) * width * 4);
        const uint8_t* srcRow = src + (static_cast<size_t>(y) * width * 4);
        for (int x = 0; x < width; ++x) {
            uint8_t b = srcRow[x * 4 + 0];
            uint8_t g = srcRow[x * 4 + 1];
            uint8_t r = srcRow[x * 4 + 2];
            uint8_t a = srcRow[x * 4 + 3];

            // Treat exact white as transparent (color-key)
            bool isWhite = (r == 255 && g == 255 && b == 255);

            if (isWhite) {
                a = 0x00; // fully transparent
            }
            else {
                a = 0xFF; // fully opaque by default (may be overridden for black replacement)
            }

            uint8_t outR = r;
            uint8_t outG = g;
            uint8_t outB = b;

            // If the source pixel is pure black, replace it with user-selected color
            bool isBlack = (r == 0 && g == 0 && b == 0);
            if (isBlack) {
                outR = repR;
                outG = repG;
                outB = repB;
                // use replacement alpha if provided by user; otherwise keep fully opaque
                a = repA;
            }

            if (premultiplyAlpha && a != 0xFF) {
                float alphaF = (a / 255.0f);
                outR = static_cast<uint8_t>(outR * alphaF);
                outG = static_cast<uint8_t>(outG * alphaF);
                outB = static_cast<uint8_t>(outB * alphaF);
            }

            dstRow[x * 4 + 0] = outR;
            dstRow[x * 4 + 1] = outG;
            dstRow[x * 4 + 2] = outB;
            dstRow[x * 4 + 3] = a;
        }
    }

    // Save member texture (release old if any)
    if (m_texture) {
        releaseTexture();
    }

    m_texture = createImGuiTextureRGBA(rgba.data(), width, height);
    if (!m_texture) {
        log("[CookingOverlay] Failed to create ImGui texture");
        return;
    }
    m_w = width;
    m_h = height;

    log("[CookingOverlay] Created texture (%dx%d) from IDB_BITMAP1", m_w, m_h);
}

void CookingOverlay::releaseTexture() {
    destroyImGuiTexture(m_texture);
    m_w = m_h = 0;
}

void CookingOverlay::onConfigLoad(const Config& cfg) {
    m_isEnabled = cfg.get<bool>("CookingOverlay.Enabled").value_or(false);
    m_scale = cfg.get<float>("CookingOverlay.Scale").value_or(1.0f);
    // clamp loaded value to safe range
    m_scale = std::clamp(m_scale, 0.05f, 10.0f);

    // Load replacement color (stored as floats 0..1)
    m_replaceColor.x = cfg.get<float>("CookingOverlay.ReplaceColor.R").value_or(0.0f);
    m_replaceColor.y = cfg.get<float>("CookingOverlay.ReplaceColor.G").value_or(0.0f);
    m_replaceColor.z = cfg.get<float>("CookingOverlay.ReplaceColor.B").value_or(0.0f);
    m_replaceColor.w = cfg.get<float>("CookingOverlay.ReplaceColor.A").value_or(1.0f);
}

void CookingOverlay::onConfigSave(Config& cfg) {
    cfg.set<bool>("CookingOverlay.Enabled", m_isEnabled);
    cfg.set<float>("CookingOverlay.Scale", m_scale);

    cfg.set<float>("CookingOverlay.ReplaceColor.R", m_replaceColor.x);
    cfg.set<float>("CookingOverlay.ReplaceColor.G", m_replaceColor.y);
    cfg.set<float>("CookingOverlay.ReplaceColor.B", m_replaceColor.z);
    cfg.set<float>("CookingOverlay.ReplaceColor.A", m_replaceColor.w);
}
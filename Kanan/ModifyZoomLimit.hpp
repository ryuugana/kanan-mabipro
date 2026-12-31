#pragma once

#include "Mod.hpp"

namespace kanan {
    // Changes how far the camera can zoom out (ported from AstralWorld's ModifyZoomLimit).
    // 700.2 x64: hooks pleione::CCamera::SetZoomLimit (its only caller is the CQuaterViewCamera
    // constructor) instead of patching a float displacement.
    class ModifyZoomLimit : public Mod {
    public:
        ModifyZoomLimit();

        void onUI() override;

        void onConfigLoad(const Config& cfg) override;
        void onConfigSave(Config& cfg) override;

    private:
        bool m_isEnabled;
        int m_limit;
        bool m_isReady;

        void apply();
    };
}

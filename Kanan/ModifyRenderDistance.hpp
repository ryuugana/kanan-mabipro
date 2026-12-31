#pragma once

#include <memory>

#include <FunctionHook.hpp>
#include <Patch.hpp>

#include "Mod.hpp"

namespace kanan {
    // Sets how far away the game draws the world.
    //
    // 700.2 x64: pleione::camera::SetProjectionDesc(near, far, verticalFov) (Renderer2.dll) is
    // hooked with a C++ __fastcall detour that gives it our far distance instead of the game's.
    class ModifyRenderDistance : public Mod {
    public:
        ModifyRenderDistance();
        virtual ~ModifyRenderDistance();

        void onUI() override;

        void onConfigLoad(const Config& cfg) override;
        void onConfigSave(Config& cfg) override;

    private:
        // void __fastcall SetProjectionDesc(camera* this /*rcx*/, float nearZ /*xmm1*/,
        //     float farZ /*xmm2*/, float fov /*xmm3*/)
        static void __fastcall hookSetProjectionDesc(void* self, float nearZ, float farZ, float fov);

        bool m_isEnabled;
        int m_distance;
        bool m_isReady;
        std::unique_ptr<FunctionHook> m_hook;

        void apply();
    };
}

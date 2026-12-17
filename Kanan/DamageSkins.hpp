#pragma once

#include <memory>
#include <string>

#include "Mod.hpp"

namespace kanan {
    class DamageSkins : public Mod {
    public:
        struct Impl;

        DamageSkins();
        ~DamageSkins();

        void onFrame() override;
        void onFrameDrawn() override;
        void onUI() override;

        void onConfigLoad(const Config& cfg) override;
        void onConfigSave(Config& cfg) override;

    private:
        std::unique_ptr<Impl> m_impl;
    };
}

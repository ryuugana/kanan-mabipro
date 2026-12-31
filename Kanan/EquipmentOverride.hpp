#pragma once

#include <array>
#include <cstdint>
#include <memory>
#include <string>

#include "Mod.hpp"

namespace kanan {
    class EquipmentOverride : public Mod {
    public:
        EquipmentOverride();
        virtual ~EquipmentOverride();

        void onUI() override;
        void onConfigLoad(const Config& cfg);
        void onConfigSave(Config& cfg);

    private:
        struct OverrideInfo {
            std::string name;

            bool isOverridingColor;
            std::array<float, 4> color1;
            std::array<float, 4> color2;
            std::array<float, 4> color3;
            std::array<float, 4> color4;
            std::array<float, 4> color5;
            std::array<float, 4> color6;

            bool isOverridingItem;
            uint32_t itemID;
        };

        std::array<OverrideInfo, 19> m_equipmentOverrides;
        bool m_isNoFlashyEquipmentEnabled;

        // TODO(x64): the SetEquipmentInfo hook is commented out (see EquipmentOverride.cpp): the
        // 700.2 x64 client's cappearance setter was not located, so there is no hook or stub here.
    };
}
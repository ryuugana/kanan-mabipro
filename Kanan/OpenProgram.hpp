#pragma once

#include <array>
#include <string>

#include "Mod.hpp"

namespace kanan {
    // Debug utility (Test builds only): launches any program or file the user chooses.
    class OpenProgram : public Mod {
    public:
        OpenProgram();

        std::string getName() override { return "Open Program"; }

        void onUI() override;

        void onConfigLoad(const Config& cfg) override;
        void onConfigSave(Config& cfg) override;

    private:
        std::array<char, 1024> m_program{};
        std::array<char, 1024> m_arguments{};
        std::array<char, 512> m_workingDirectory{};
        std::string m_status{};

        void browse();
        void launch();
    };
}

#pragma once

#include <optional>
#include <string>
#include <vector>

#include <json.hpp>
#include <Patch.hpp>

#include "Mod.hpp"

namespace kanan {
    // Easier to use Mod that works for any mods that are just simple toggleable patches.
    class PatchMod : public Mod {
    public:
        PatchMod() = default;
        PatchMod(std::string patchName, std::string tooltip);

        void onPatchUI() override;

        void onConfigLoad(const Config& cfg) override;
        void onConfigSave(Config& cfg) override;

        const auto& getName() const {
            return m_patchName;
        }

        const auto& getCategory() const {
            return m_category;
        }

        const auto& getTooltip() const {
            return m_tooltip;
        }

        void setCategory(std::string category) {
            m_category = move(category);
        }

    protected:
        bool addPatch(const std::string& location, const std::string& pattern, int offset, std::vector<int16_t> patchBytes, int n = 0);
        std::optional<uintptr_t> findStringPush(const std::string& location, const std::string& text);
        bool addJumpPatch(const std::string& location, uintptr_t site, const std::string& targetPattern, int targetOffset,
            size_t range, std::vector<int16_t> tailBytes);
        void buildConfigName();

    protected:
        bool m_isEnabled;
        std::vector<Patch> m_patches;
        bool m_hasFailingPatch;
        std::string m_patchName;
        std::string m_tooltip;
        std::string m_configName;
        std::string m_category;

    private:

        void apply();

        friend void from_json(const nlohmann::json& j, PatchMod& mod);
    };

    void from_json(const nlohmann::json& j, PatchMod& mod);
}

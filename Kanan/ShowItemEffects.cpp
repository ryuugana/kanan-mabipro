#include <imgui.h>

#include "ItemTooltip.hpp"
#include "ItemXml.hpp"
#include "Log.hpp"
#include "ShowItemEffects.hpp"

using namespace std;

namespace kanan {
    namespace {
        ShowItemEffects* g_mod{ nullptr };

        struct Field {
            const wchar_t* key;
            const wchar_t* label;
        };

        // Attributes of an item's <xml> data that name an animation, an effect or a sound. The game
        // reads them in Pleione.dll: dropanimation (the item's drop), custom_idle_motion and
        // giant_custom_idle_motion (CAction, the idle motion a worn item gives), hide_effect_name
        // (CItem::_CreateEffect, an effect played on the item), dropsound (CItem), and the wing
        // meshes and motions of wings. hitsound is the sound a weapon hits with.
        const Field fields[] = {
            { L"dropanimation", L"Drop animation" },
            { L"custom_idle_motion", L"Idle motion" },
            { L"giant_custom_idle_motion", L"Giant idle motion" },
            { L"hide_effect_name", L"Effect" },
            { L"spread_wing_mesh", L"Wings" },
            { L"spread_wing_mesh_female", L"Wings (female)" },
            { L"spread_wing_mesh_giant", L"Wings (giant)" },
            { L"spread_wing_mesh_female_giant", L"Wings (female giant)" },
            { L"wing_action_category", L"Wing motion category" },
            { L"wing_action_standfriendly", L"Wing motion, standing" },
            { L"wing_action_walk", L"Wing motion, walking" },
            { L"wing_action_run", L"Wing motion, running" },
            { L"hitsound", L"Hit sound" },
            { L"dropsound", L"Drop sound" },
        };
    }

    ShowItemEffects::ShowItemEffects()
        : m_isEnabled{ false }
    {
        g_mod = this;

        ItemTooltip::add([](void* item) -> wstring {
            return g_mod != nullptr ? g_mod->describe(item) : wstring{};
        });

        log("[ShowItemEffects] %s", ItemTooltip::isAvailable() ? "Ready" : "The item description code wasn't found");
    }

    ShowItemEffects::~ShowItemEffects() {
        g_mod = nullptr;
    }

    wstring ShowItemEffects::describe(void* item) const {
        if (!m_isEnabled) {
            return {};
        }

        ItemXml xml{ item };
        wstring lines;

        auto animation = xml.animationType();

        if (!animation.empty()) {
            lines += L"\nAnimation set (App_AnimationType): " + animation;
        }

        if (xml.isValid()) {
            for (const auto& field : fields) {
                auto value = xml.attribute(field.key);

                if (!value || value->empty()) {
                    continue;
                }

                lines += L"\n";
                lines += field.label;
                lines += L" (";
                lines += field.key;
                lines += L"): ";
                lines += *value;
            }
        }

        if (lines.empty()) {
            return {};
        }

        return L"\n\n<color=3>Animations and effects</color>" + lines;
    }

    void ShowItemEffects::onUI() {
        if (ImGui::TreeNode("Show Item Effects")) {
            ImGui::TextWrapped("Adds the animations, effects and sounds an item is tied to, like the animation "
                "set it's held with, to its description.");
            ImGui::Spacing();

            if (!ItemTooltip::isAvailable()) {
                ImGui::TextDisabled("This game version's item description code wasn't found.");
                ImGui::TreePop();
                return;
            }

            ImGui::Checkbox("Enabled##ShowItemEffects", &m_isEnabled);
            ImGui::TextDisabled("Each entry shows the name it has in the item database in brackets.");

            ImGui::TreePop();
        }
    }

    void ShowItemEffects::onConfigLoad(const Config& cfg) {
        m_isEnabled = cfg.get<bool>("ShowItemEffects.Enabled").value_or(false);
    }

    void ShowItemEffects::onConfigSave(Config& cfg) {
        cfg.set<bool>("ShowItemEffects.Enabled", m_isEnabled);
    }
}

#include <cwchar>
#include <cwctype>

#include <imgui.h>

#include "ItemTooltip.hpp"
#include "ItemXml.hpp"
#include "Log.hpp"
#include "ShowHiddenItemStats.hpp"

using namespace std;

namespace kanan {
    namespace {
        ShowHiddenItemStats* g_mod{ nullptr };

        enum class Applies {
            Any,
            Weapon
        };

        struct Stat {
            // The <xml> element's child the attribute is on, or nullptr for the <xml> element itself.
            const wchar_t* child;
            const wchar_t* key;
            // What the stat is, in words. The key is shown next to it, so a name that isn't certain
            // can't mislead: it can be looked up in the item database.
            const wchar_t* label;
            Applies applies;
        };

        // The attributes the game's combat code reads from an item's XML data (Standard.dll:
        // core::IItem::GetImmune*, GetShieldDefence, GetShieldCriticalBonus, GetShieldNoDefenceBonus,
        // the splash of core::IItem and SItemModifyFunction, ICombat's blow_critical, ISkillHandler's
        // mana_reduce_percent). MabiPro's skill boosts are in `boosts` below.
        const Stat stats[] = {
            { L"defence_bonus", L"default", L"Shield defense", Applies::Any },
            { L"defence_bonus", L"melee_bonus", L"Shield defense vs melee", Applies::Any },
            { L"defence_bonus", L"no_defence_melee_bonus", L"Shield melee defense without Defense", Applies::Any },
            { L"defence_bonus", L"no_defence_bonus", L"Shield defense without Defense", Applies::Any },
            { L"defence_bonus", L"attacked_critical_bonus", L"Shield bonus when hit critically", Applies::Any },
            { L"defence_bonus", L"immune_magic", L"Shield magic immunity", Applies::Any },
            { L"defence_bonus", L"immune_ranged", L"Shield ranged immunity", Applies::Any },
            { L"defence_bonus", L"mana_reduce_percent", L"Shield mana reduction", Applies::Any },
            { nullptr, L"immune_melee", L"Melee immunity", Applies::Any },
            { nullptr, L"immune_ranged", L"Ranged immunity", Applies::Any },
            { nullptr, L"immune_magic", L"Magic immunity", Applies::Any },
            { nullptr, L"magic_defense", L"Magic defense", Applies::Any },
            { nullptr, L"magic_protect", L"Magic protection", Applies::Any },
            { nullptr, L"blow_critical", L"Blow critical", Applies::Any },
            { nullptr, L"splash_radius", L"Splash radius", Applies::Weapon },
            { nullptr, L"splash_angle", L"Splash angle", Applies::Weapon },
            { nullptr, L"splash_damage", L"Splash damage", Applies::Weapon },
            { nullptr, L"stamina_usage", L"Stamina usage", Applies::Weapon },
        };

        struct Boost {
            const wchar_t* key;
            // The skill it changes, by the name MabiPro's skill list gives it.
            const wchar_t* label;
            // Whether the skill's result is multiplied by the value (shown as "x2.0").
            bool multiplies;
        };

        // MabiPro's skill boosts. Bexon.dll detours each skill's code and, for the character's current
        // weapon and magazine, checks the item for the tag "/<key>/" (core::IItem::CheckFastStringID)
        // and then reads <key> from the top of the item's XML data (SItemDBDesc::XMLData, GetAttribute).
        // The damage ones multiply core::CSkill<X>::QueryCurrentDamage's result by the value
        // (CStringT::GetFloat). edit_healing_amt (CSkillHealing2::get_healing_effect) and
        // extra_crashshots (CSkillSplinterShot::get_max_splinter_count) are read as whole numbers
        // (CStringT::GetInteger), and how they are used isn't known, so they are shown as they are.
        const Boost boosts[] = {
            { L"edit_crash_dmg", L"Crash Shot damage", true },          // CSkillSplinterShot, 22011
            { L"extra_crashshots", L"Crash Shot extra splinters", false },
            { L"edit_mag_dmg", L"Magnum Shot damage", true },           // CSkillPowerShot, 21002
            { L"edit_smash_dmg", L"Smash damage", true },               // CSkillSmash, 20002
            { L"edit_aslash_dmg", L"Assault Slash damage", true },      // CSkillCruelSlash, 20012
            { L"edit_wm_dmg", L"Windmill damage", true },               // CSkillWindMill, 22001
            { L"edit_lb_dmg", L"Lightning Bolt damage", true },         // CSkillLightning, 30101
            { L"edit_fball_dmg", L"Fireball damage", true },            // CSkillFireball, 30202
            { L"edit_icespear_dmg", L"Ice Spear damage", true },        // CSkillIceSpear, 30302
            { L"edit_water_dmg", L"Water Cannon damage", true },        // CSkillWaterCannon, 35004
            { L"edit_wind_dmg", L"Wind Blast damage", true },           // CSkillWindPressure, 35007
            { L"edit_flame_dmg", L"Flame Burst damage", true },         // CSkillFlameAlchemy, 35008
            { L"edit_sand_dmg", L"Sand Burst damage", true },           // CSkillSandStorm, 35009
            { L"edit_healing_amt", L"Healing boost", false },           // CSkillHealing2, 30006
        };

        // One skill boost's lines. A value without the tag, or the tag without a value, is shown as
        // such. Some shields keep the value in their <defence_bonus> element, where Bexon doesn't read.
        wstring describeBoost(const ItemXml& xml, const Boost& boost) {
            const wstring key{ boost.key };
            const bool tagged = xml.hasCategory((L"/" + key + L"/").c_str());
            const auto value = xml.attribute(boost.key);
            const auto shieldValue = xml.childAttribute(L"defence_bonus", boost.key);
            const bool hasValue = value && !value->empty();
            const bool hasShieldValue = shieldValue && !shieldValue->empty();
            const auto amount = [&](const wstring& text) {
                return boost.multiplies ? L"x" + text : text;
            };
            wstring lines;

            if (hasValue) {
                lines += L"\n" + wstring{ boost.label } + L" (" + key + L"): " + amount(*value);

                if (!tagged) {
                    lines += L" (not applied: the item lacks the /" + key + L"/ tag)";
                }
            }
            else if (tagged && !hasShieldValue) {
                lines += L"\n" + wstring{ boost.label } + L" (" + key + L"): tagged, but no value";
            }

            if (hasShieldValue) {
                lines += L"\n" + wstring{ boost.label } + L" (defence_bonus " + key + L"): " + amount(*shieldValue) +
                    L" (in the shield block, which the skill code doesn't read)";
            }

            return lines;
        }

        // Whether a value is nothing: empty, or a number that is zero ("0", "0.0", "0.00").
        bool isZero(const wstring& value) {
            bool sawDigit = false;

            for (auto c : value) {
                if (c == L' ') {
                    continue;
                }

                if (c >= L'1' && c <= L'9') {
                    return false;
                }

                if (c == L'0') {
                    sawDigit = true;
                }
                else if (c != L'.' && c != L'-' && c != L'+') {
                    return false;
                }
            }

            return sawDigit;
        }
    }

    ShowHiddenItemStats::ShowHiddenItemStats()
        : m_isEnabled{ false }
    {
        g_mod = this;

        ItemTooltip::add([](void* item) -> wstring {
            return g_mod != nullptr ? g_mod->describe(item) : wstring{};
        });

        log("[ShowHiddenItemStats] %s", ItemTooltip::isAvailable() ? "Ready" : "The item description code wasn't found");
    }

    ShowHiddenItemStats::~ShowHiddenItemStats() {
        g_mod = nullptr;
    }

    wstring ShowHiddenItemStats::describe(void* item) const {
        if (!m_isEnabled) {
            return {};
        }

        ItemXml xml{ item };

        if (!xml.isValid()) {
            return {};
        }

        const bool isWeapon = xml.hasCategory(L"/weapon/");
        wstring lines;

        for (const auto& stat : stats) {
            if (stat.applies == Applies::Weapon && !isWeapon) {
                continue;
            }

            auto value = stat.child != nullptr ? xml.childAttribute(stat.child, stat.key) : xml.attribute(stat.key);

            if (!value || value->empty() || isZero(*value)) {
                continue;
            }

            lines += L"\n";
            lines += stat.label;
            lines += L" (";
            lines += stat.key;
            lines += L"): ";
            lines += *value;
        }

        for (const auto& boost : boosts) {
            lines += describeBoost(xml, boost);
        }

        if (lines.empty()) {
            return {};
        }

        return L"\n\n<color=3>Hidden stats</color>" + lines;
    }

    void ShowHiddenItemStats::onUI() {
        if (ImGui::TreeNode("Show Hidden Item Stats")) {
            ImGui::TextWrapped("Adds the stats the game keeps for an item but doesn't show, like the bonuses "
                "of a Kite Shield, the splash of a weapon or a MabiPro weapon's skill damage boost, to its "
                "description.");
            ImGui::Spacing();

            if (!ItemTooltip::isAvailable()) {
                ImGui::TextDisabled("This game version's item description code wasn't found.");
                ImGui::TreePop();
                return;
            }

            ImGui::Checkbox("Enabled##ShowHiddenItemStats", &m_isEnabled);
            ImGui::TextDisabled("Each stat shows the name it has in the item database in brackets.");

            ImGui::TreePop();
        }
    }

    void ShowHiddenItemStats::onConfigLoad(const Config& cfg) {
        m_isEnabled = cfg.get<bool>("ShowHiddenItemStats.Enabled").value_or(false);
    }

    void ShowHiddenItemStats::onConfigSave(Config& cfg) {
        cfg.set<bool>("ShowHiddenItemStats.Enabled", m_isEnabled);
    }
}

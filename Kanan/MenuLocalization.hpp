#pragma once

#include <string>

namespace kanan {
    enum class MenuLanguage : int {
        English = 0,
        Korean = 1,
        Japanese = 2,
        ChineseSimplified = 3,
        ChineseTraditional = 4,
        Count = 5
    };

    void setMenuLanguage(MenuLanguage lang);
    void setMenuLanguageInt(int lang);
    MenuLanguage getMenuLanguage();
    int getMenuLanguageInt();

    const char* getMenuLanguageLabel(int lang);
    const char* const* getMenuLanguageLabels();

    // Translate UI chrome string by English key.
    const char* trUI(const char* key);

    // Translate category/section name.
    const char* trSection(const std::string& englishSection);

    // Translate mod display name and plain-English description.
    const char* trModName(const std::string& englishName);
    const char* trModDesc(const std::string& englishName, const std::string& englishDesc);

    // Returns true if the mod is enabled by Kanan's Recommended Default preset.
    bool isRecommendedMod(const std::string& englishName);

    // Internal flag so Quick Toggle cards know if base PatchMod::onPatchUI already drew the localized title.
    void resetLastPatchUILocalized();
    void markLastPatchUILocalized();
    bool wasLastPatchUILocalized();

    // Quick-toggle checkbox for a plain Mod's card (its onPatchUI), labelled with the mod's
    // localized display name. Returns true when the user changed it.
    bool drawModToggleCheckbox(const std::string& englishName, bool& isEnabled);
}

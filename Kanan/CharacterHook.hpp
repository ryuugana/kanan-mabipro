#pragma once

#include <cstdint>
#include <functional>

namespace kanan {
    // Shared hook on pleione::CCharacter's per-frame render update (Pleione.dll), which also
    // positions the character's in-world name. Callbacks run after the original, once per
    // character per frame, on the game thread. Several mods need this function and it can only
    // be hooked once.
    using CharacterUpdateCallback = std::function<void(uintptr_t character)>;

    // Returns false if the update function could not be found or hooked.
    bool addCharacterUpdateCallback(CharacterUpdateCallback callback);

    // Client-only overhead condition icon (IDs 161..191: Meditation=161, Chain Cylinder=162,
    // Restoration=163). Managed centrally so multiple custom icons can appear simultaneously on
    // the same character without clobbering each other's CConditionBalloon.
    struct CustomConditionSpec {
        uint32_t conditionId;      // Must be in [161, 191] (flag word 2)
        const char* engName;
        const char* localName;
        const wchar_t* xmlPath;    // e.g. L"data/db/CharacterCondition_Restoration.xml"
        const char* iconPath;      // e.g. "data/gfx/image/gui_condition_restoration.dds"
        const wchar_t* skillSheet; // e.g. L"data/gfx/image/gui_icon_skill_002.dds"
        uint32_t skillCellX;       // 32x32 cell X in skillSheet
        uint32_t skillCellY;       // 32x32 cell Y in skillSheet
        bool showOnOthers{ false }; // Also show in other characters' CConditionBalloon (client hides non-local icons by default)
    };

    // Generates the 16x16 A1R5G5B5 condition DDS + XML in data/ and loads it into Standard.dll's
    // CConditionDescMgr (temporarily raising LoadXML's 161 cap and cleanly restoring 161).
    bool registerCustomCondition(const CustomConditionSpec& spec);

    // Controls whether `conditionId` is displayed in `renderEntry`'s overhead CConditionBalloon.
    // Rebuilds the balloon only when the displayed custom-condition set differs from desired.
    void setCustomConditionVisible(uintptr_t character, uintptr_t renderEntry, uint32_t conditionId, bool visible);

    // Removes despawned characters' renderEntry pointers from custom condition tracking maps.
    void pruneStaleCustomConditions();
}

#pragma once

#include <optional>
#include <string>

namespace kanan {
    // Reads an item's data the way the game does, through the game's own functions: the <xml> data of
    // the item's row in the item database (itemdb.xml's XML column: the hidden stats like the shield
    // bonuses, the splash of weapons, the names of sounds, animations and effects) and the row's
    // animation type. `item` is a core::IItem, as the game passes it to its item code.
    class ItemXml {
    public:
        explicit ItemXml(void* item);

        // Whether the game's functions were found and the item has data. Everything else returns
        // nothing when this is false.
        bool isValid() const;

        // An attribute of the item's <xml> element: <xml splash_radius="300" />.
        std::optional<std::wstring> attribute(const wchar_t* name) const;

        // An attribute of a child element: <xml><defence_bonus default="50" /></xml>.
        std::optional<std::wstring> childAttribute(const wchar_t* child, const wchar_t* name) const;

        // The row's App_AnimationType, like "tool_b02" (empty when it has none).
        std::wstring animationType() const;

        // Whether the item's category (its string id) contains the text, like L"/shield/".
        bool hasCategory(const wchar_t* text) const;

    private:
        void* m_item;
        const void* m_root;
    };
}

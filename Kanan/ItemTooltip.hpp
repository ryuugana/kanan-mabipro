#pragma once

#include <functional>
#include <string>

namespace kanan {
    // Lets mods add text to the end of an item's description (the tooltip shown when the cursor is
    // over an item). Several mods share the one hook, so they don't fight over the game's code.
    class ItemTooltip {
    public:
        // Returns the text to add for the item (the game's core::IItem), or an empty string for
        // nothing. The text uses the game's markup: "\n" for a new line, "<color=N>text</color>".
        // Called each time the game builds an item's description, so it should be quick and should
        // do nothing at all while its mod is off.
        using Section = std::function<std::wstring(void* item)>;

        // Adds a section, after the ones added before it. Makes the hook the first time.
        static void add(const Section& section);

        // Whether the game's item description code was found and hooked.
        static bool isAvailable();
    };
}

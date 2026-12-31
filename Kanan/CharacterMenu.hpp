#pragma once

#include <cstdint>
#include <functional>

namespace kanan {
    // Shared hooks on the character right-click popup (pleione::CCharacterPopUp, Pleione): the
    // menu list -> buttons build and the command dispatcher. Only one hook can exist per
    // function, so every mod that adds an entry to the character menu goes through here (the
    // same idea as CharacterHook).
    //
    // One node of the popup's menu list (700.2 x64: 0x28 bytes, allocated by Pleione 0x180744592)
    // holding the shared menu description { flags(1+pad), esl::CStringT label (8-byte pointer), id }.
    struct CharacterMenuItem {
        CharacterMenuItem* next;   // 0x00
        CharacterMenuItem* prev;   // 0x08
        uint32_t flags;            // 0x10
        uint32_t pad;              // 0x14
        uintptr_t label;           // 0x18  esl::CStringT<wchar_t> (single pointer on x64)
        uint32_t id;               // 0x20
        uint32_t pad2;             // 0x24
    };
    static_assert(sizeof(CharacterMenuItem) == 0x28, "CharacterMenuItem must match the 0x28-byte x64 list node");

    // True when both popup hooks are installed.
    bool characterMenuAvailable();

    // Called after the popup filled its menu list and before the buttons are built. `list` is
    // the list sentinel; use characterMenuFindItem / characterMenuInsertItem to change it.
    using CharacterMenuBuildCallback = std::function<void(void* list)>;
    bool addCharacterMenuBuildCallback(CharacterMenuBuildCallback callback);

    // Called for every item id the popup dispatches. Return true when the id was handled (the
    // game's own dispatcher then doesn't run).
    using CharacterMenuDispatchCallback = std::function<bool(void* popup, uint32_t id)>;
    bool addCharacterMenuDispatchCallback(CharacterMenuDispatchCallback callback);

    // The menu node with this item id in the list, or nullptr.
    CharacterMenuItem* characterMenuFindItem(void* list, uint32_t id);

    // Adds a new entry (label + id) right before `anchor` (or at the end when anchor is nullptr).
    // Returns nullptr when the id is already in the list or the allocation fails.
    CharacterMenuItem* characterMenuInsertItem(void* list, uint32_t id, const wchar_t* label,
        CharacterMenuItem* anchor);
}

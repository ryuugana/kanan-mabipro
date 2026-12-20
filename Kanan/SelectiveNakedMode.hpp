#pragma once

#include <atomic>
#include <cstdint>
#include <mutex>
#include <unordered_set>

#include "PatchMod.hpp"

namespace kanan {

// Selective Naked Mode: keeps Face (pocket 7) and Hair (pocket 6) clothed while
// rendering all other pockets naked. Hooks the per-pocket render function
// (Pleione.dll+0xE9416) which receives the pocket index as a stack argument,
// unlike Pleione.dll+0xE57C4 which renders the whole character at once with no
// pocket index available.
//
// The hooks suppress the rebuild of a pocket, so pockets that were built before
// the mod was enabled keep their parts until the character is recreated (map
// change, channel change, ...). To avoid that, the game's own "this pocket is
// empty" routine (Pleione.dll+0xE99DC) is called for every loaded character,
// which detaches the part and then fails to rebuild it because the hooks are
// active. The body (pocket 0) is skipped there: it is not an attachment, and that
// routine hides it rather than detaching it. The client normally brings the body
// back through the hooked Pleione.dll+0xE9B58 when the armor is taken off, so the
// body is shown explicitly afterwards (renderEntry->vtable[5](1), the same call
// the render entry's initialisation makes).
// Disabling does the opposite: it removes the hooks and runs the client's
// rebuild-every-pocket routine (Pleione.dll+0xEA6C1).
//
// Both refreshes run once, for the player characters that are already loaded. Pets,
// monsters and NPCs keep their appearance in their race model, so rebuilding their
// pockets hands them part names and colours that are not theirs and they come back
// white - that state sticks, so they are never touched.
class SelectiveNakedMode : public PatchMod {
public:
    SelectiveNakedMode();

    void onPatchUI() override;

    void onConfigLoad(const Config& cfg) override;
    void onConfigSave(Config& cfg) override;

private:
    // What the characters still waiting to be refreshed should get. The refresh
    // is done from the character update hook because that is the only place
    // where the character pointers are known to be valid.
    enum class Refresh {
        None,
        Strip,
        Rebuild
    };

    Patch m_hookPatch{};           // Body render hook (FUN_638e9416)
    Patch m_clothingHookPatch{};   // Clothing render hook (FUN_638e9b58)
    bool m_hooked{ false };

    std::mutex m_refreshMutex{};
    std::atomic<Refresh> m_refresh{ Refresh::None };
    uint32_t m_refreshStart{};
    std::unordered_set<uintptr_t> m_refreshed{};

    void apply();
    void installHook();
    void removeHook();

    void requestRefresh(Refresh refresh);
    void onCharacterUpdate(uintptr_t character);
};

}

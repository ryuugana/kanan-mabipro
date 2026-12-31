#pragma once

#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <unordered_set>

#include <FunctionHook.hpp>

#include "PatchMod.hpp"

namespace kanan {

// Selective Naked Mode: keeps Face (pocket 6) and Hair (pocket 7) clothed while
// rendering all other pockets naked. Hooks the two per-pocket render functions in Pleione
// (700.2 x64: body FUN_1802181c8, clothing FUN_180211c9e; the old x86 build hooked
// Pleione+0xE9416 / Pleione+0xE9B58) with C++ __fastcall hooks - the pocket index is the
// second argument (RDX), and a pocket is skipped by not calling the original.
//
// The hooks suppress the rebuild of a pocket, so pockets that were built before
// the mod was enabled keep their parts until the character is recreated (map
// change, channel change, ...). To avoid that, the game's own "this pocket is
// empty" routine (700.2: Pleione FUN_180213348, old x86 Pleione+0xE99DC) is called for
// every loaded character, which detaches the part and then fails to rebuild it because
// the hooks are active. The body (pocket 0) is skipped there: it is not an attachment, and
// that routine hides it rather than detaching it. The client normally brings the body
// back through the hooked clothing render when the armor is taken off, so the body is
// shown explicitly afterwards (renderEntry->vtable[5](1), the same call the render
// entry's initialisation makes).
// Disabling does the opposite: it removes the hooks and runs the client's
// rebuild-every-pocket routine (700.2: Pleione FUN_180218c76, old x86 Pleione+0xEA6C1).
//
// Both refreshes run once, for the player characters that are already loaded. Pets,
// monsters and NPCs keep their appearance in their race model, so rebuilding their
// pockets hands them part names and colours that are not theirs and they come back
// white - that state sticks, so they are never touched.
class SelectiveNakedMode : public PatchMod {
public:
    SelectiveNakedMode();
    virtual ~SelectiveNakedMode();

    void onPatchUI() override;
    void onFrame() override;

    void onConfigLoad(const Config& cfg) override;
    void onConfigSave(Config& cfg) override;

private:
    // What the characters still waiting to be refreshed should get. The refresh
    // is done from onFrame (via ground::listCharacters) because the shared character
    // update hook is unavailable in 700.2.
    enum class Refresh {
        None,
        Strip,
        Rebuild
    };

    // The pocket render hooks (Pleione FUN_1802181c8 / FUN_180211c9e), both __fastcall:
    //   body:     (appearance, pocket, partType, partBuilder, hasCustom, nameCString)
    //   clothing: (appearance, pocket, partBuilder, nameCString, extraCString)
    static void __fastcall hookedPocketRender(void* appearance, unsigned pocket, uint8_t partType,
        void* partBuilder, uint8_t hasCustom, void* nameCString);
    static void __fastcall hookedClothingRender(void* appearance, unsigned pocket, void* partBuilder,
        void* nameCString, void* extraCString);

    std::unique_ptr<FunctionHook> m_bodyHook;       // Body render hook (FUN_1802181c8)
    std::unique_ptr<FunctionHook> m_clothingHook;   // Clothing render hook (FUN_180211c9e)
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

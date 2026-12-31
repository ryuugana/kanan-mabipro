#include <array>
#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>

#include <Windows.h>

#include <FunctionHook.hpp>
#include <Scan.hpp>

#include "CharacterMenu.hpp"
#include "Log.hpp"

using namespace std;

namespace kanan {
    namespace {
        // pleione::CCharacterPopUp window build -> the list item -> button builder: takes the
        // menu description list (arg 5 on x64 after v1) and turns it into the popup's buttons.
        // 700.2 x64: Pleione 0x18048c396 (FUN_18048c396, 970 bytes); the old x86 SEH-prologue
        // patterns no longer exist. Verified unique in Pleione.dll (see report G1.md).
        constexpr auto menuBuildPattern =
            "55 41 57 41 56 41 55 41 54 56 57 53 48 81 EC B8 00 00 00 48 8D AC 24 80 00 00 00 "
            "48 C7 45 30 FE FF FF FF 44 89 CB 45 89 C6 48 89 55 08 48 89 CF 4C 8B BD A0 00 00 00 "
            "48 8B 0D ? ? ? ? BA 10 00 00 80";
        // pleione::CCharacterPopUp command dispatcher (this, item id): switch on the id.
        // 700.2 x64: Pleione 0x180747934 (FUN_180747934, 984 bytes). Jump-table switch on edx;
        // ids 0x68/0x83/0x84 are still empty cases.
        constexpr auto dispatchPattern =
            "56 48 83 EC 20 81 FA F3 01 00 00 7F ? 8D 42 9C 83 F8 23 0F 87 ? ? ? ? 48 8D 15 ? ? ? ? "
            "48 63 04 82 48 01 D0 FF E0";
        // Copies a menu description into a fresh 0x28-byte list node.
        // 700.2 x64: Pleione 0x180744592 (FUN_180744592, 76 bytes): operator_new(0x28),
        // flags byte -> +0x10, CStringT copy -> +0x18 (from desc+8), id -> +0x20 (from desc+0x10).
        constexpr auto allocNodePattern =
            "55 56 48 83 EC 38 48 8D 6C 24 30 48 C7 45 00 FE FF FF FF 48 89 D6 48 89 4D F0 B9 28 00 00 00 "
            "E8 ? ? ? ? 8A 0E 88 48 10";

        // 700.2 x64 menu description passed to the node allocator: flags byte @0, esl::CStringT
        // label @8 (single 8-byte pointer on x64), id @0x10.
        struct MenuDesc {
            uint8_t flags;
            uint8_t pad[7];
            uintptr_t label;
            uint32_t id;
            uint32_t pad2;
        };
        static_assert(sizeof(MenuDesc) == 0x18, "MenuDesc must match the x64 menu description layout");

        using StringCtorFn = void* (__fastcall*)(void* self, const wchar_t* text);
        using StringDtorFn = void (__fastcall*)(void* self);
        using AllocNodeFn = void* (__fastcall*)(void* unusedRcx, const MenuDesc* desc);

        using MenuBuildFn = bool (__fastcall*)(void* view, void* window, int x, int w, void* list, int a6, int a7,
                                               int a8);
        using DispatchFn = void (__fastcall*)(void* popup, uint32_t id);

        constexpr size_t maxCharacterMenuCallbacks = 16;

        unique_ptr<FunctionHook> g_menuHook{};
        unique_ptr<FunctionHook> g_dispatchHook{};

        StringCtorFn g_stringCtor{ nullptr };
        StringDtorFn g_stringDtor{ nullptr };
        AllocNodeFn g_allocNode{ nullptr };

        array<CharacterMenuBuildCallback, maxCharacterMenuCallbacks> g_buildCallbacks{};
        atomic<size_t> g_buildCallbackCount{ 0 };
        array<CharacterMenuDispatchCallback, maxCharacterMenuCallbacks> g_dispatchCallbacks{};
        atomic<size_t> g_dispatchCallbackCount{ 0 };
        mutex g_registerMutex{};
        bool g_triedHooks{ false };

        bool __fastcall hookedMenuBuild(void* view, void* window, int x, int w, void* list,
            int a6, int a7, int a8) {
            const size_t count = g_buildCallbackCount.load(memory_order_acquire);

            for (size_t i = 0; i < count; ++i) {
                __try {
                    g_buildCallbacks[i](list);
                }
                __except (EXCEPTION_EXECUTE_HANDLER) {
                }
            }

            auto original = (MenuBuildFn)g_menuHook->getOriginal();
            return original(view, window, x, w, list, a6, a7, a8);
        }

        void __fastcall hookedDispatch(void* popup, uint32_t id) {
            const size_t count = g_dispatchCallbackCount.load(memory_order_acquire);

            for (size_t i = 0; i < count; ++i) {
                bool handled = false;

                __try {
                    handled = g_dispatchCallbacks[i](popup, id);
                }
                __except (EXCEPTION_EXECUTE_HANDLER) {
                }

                if (handled) {
                    return;
                }
            }

            auto original = (DispatchFn)g_dispatchHook->getOriginal();
            original(popup, id);
        }

        void ensureHooks() {
            if (g_triedHooks) {
                return;
            }

            g_triedHooks = true;

            if (auto esl = GetModuleHandleA("ESL.dll")) {
                g_stringCtor = (StringCtorFn)GetProcAddress(esl,
                    "??0?$CStringT@_WVunicode_string_trait@esl@@Vunicode_string_implement@2@@esl@@QEAA@PEB_W@Z");
                g_stringDtor = (StringDtorFn)GetProcAddress(esl,
                    "??1?$CStringT@_WVunicode_string_trait@esl@@Vunicode_string_implement@2@@esl@@QEAA@XZ");
            }

            if (auto addr = scan("Pleione.dll", allocNodePattern)) {
                g_allocNode = (AllocNodeFn)*addr;
            }
            else {
                log("[CharacterMenu] Failed to find the menu node allocator");
            }

            if (auto addr = scan("Pleione.dll", menuBuildPattern)) {
                g_menuHook = make_unique<FunctionHook>(*addr, (uintptr_t)&hookedMenuBuild);

                log("[CharacterMenu] %s the character menu build at %p",
                    g_menuHook->isValid() ? "Hooked" : "Failed to hook", (void*)*addr);
            }
            else {
                log("[CharacterMenu] Failed to find the character menu build");
            }

            if (auto addr = scan("Pleione.dll", dispatchPattern)) {
                g_dispatchHook = make_unique<FunctionHook>(*addr, (uintptr_t)&hookedDispatch);

                log("[CharacterMenu] %s the character menu dispatch at %p",
                    g_dispatchHook->isValid() ? "Hooked" : "Failed to hook", (void*)*addr);
            }
            else {
                log("[CharacterMenu] Failed to find the character menu dispatch");
            }
        }
    }

    bool characterMenuAvailable() {
        return g_menuHook != nullptr && g_menuHook->isValid() &&
            g_dispatchHook != nullptr && g_dispatchHook->isValid();
    }

    bool addCharacterMenuBuildCallback(CharacterMenuBuildCallback callback) {
        scoped_lock<mutex> _{ g_registerMutex };

        ensureHooks();

        if (!characterMenuAvailable()) {
            return false;
        }

        const size_t idx = g_buildCallbackCount.load(memory_order_relaxed);

        if (idx >= maxCharacterMenuCallbacks) {
            log("[CharacterMenu] Too many build callbacks");
            return false;
        }

        g_buildCallbacks[idx] = move(callback);
        g_buildCallbackCount.store(idx + 1, memory_order_release);

        return true;
    }

    bool addCharacterMenuDispatchCallback(CharacterMenuDispatchCallback callback) {
        scoped_lock<mutex> _{ g_registerMutex };

        ensureHooks();

        if (!characterMenuAvailable()) {
            return false;
        }

        const size_t idx = g_dispatchCallbackCount.load(memory_order_relaxed);

        if (idx >= maxCharacterMenuCallbacks) {
            log("[CharacterMenu] Too many dispatch callbacks");
            return false;
        }

        g_dispatchCallbacks[idx] = move(callback);
        g_dispatchCallbackCount.store(idx + 1, memory_order_release);

        return true;
    }

    CharacterMenuItem* characterMenuFindItem(void* list, uint32_t id) {
        if (list == nullptr) {
            return nullptr;
        }

        auto* head = (CharacterMenuItem*)list;

        for (auto* n = head->next; n != head; n = n->next) {
            if (n->id == id) {
                return n;
            }
        }

        return nullptr;
    }

    CharacterMenuItem* characterMenuInsertItem(void* list, uint32_t id, const wchar_t* label,
        CharacterMenuItem* anchor) {
        if (list == nullptr || label == nullptr || g_stringCtor == nullptr || g_allocNode == nullptr) {
            return nullptr;
        }

        if (characterMenuFindItem(list, id) != nullptr) {
            return nullptr;
        }

        uintptr_t labelStorage{ 0 };   // an esl::CStringT is a single 8-byte pointer on x64
        g_stringCtor(&labelStorage, label);

        MenuDesc desc{};
        desc.flags = 0;
        desc.label = labelStorage;
        desc.id = id;

        void* node = g_allocNode(nullptr, &desc);

        if (g_stringDtor != nullptr) {
            g_stringDtor(&labelStorage);
        }

        if (node == nullptr) {
            return nullptr;
        }

        // Link it in right before the anchor (the list sentinel when appending).
        auto* added = (CharacterMenuItem*)node;
        auto* before = anchor != nullptr ? anchor : (CharacterMenuItem*)list;
        CharacterMenuItem* prev = before->prev;

        added->next = before;
        added->prev = prev;
        before->prev = added;
        prev->next = added;

        return added;
    }
}

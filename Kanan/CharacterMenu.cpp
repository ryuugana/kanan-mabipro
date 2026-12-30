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
        // menu description list (arg 4) and turns it into the popup's buttons.
        // 605.0: SEH frame 6A 38 -> 6A 40 and the lea ecx,[ebp-44h] + ordinal call after mov esi,ecx is gone.
        constexpr auto menuBuildPattern =
            "6A ? B8 ? ? ? ? E8 ? ? ? ? 8B F1 8B 0D ? ? ? ? 68 10 00 00 80 "
            "E8 ? ? ? ? 85 C0 74 07 8B 10 8B C8 FF 52 04 8B 55 14 8B 0A 33 C0";
        // pleione::CCharacterPopUp command dispatcher (this, item id): switch on the id.
        constexpr auto dispatchPattern =
            "8B 44 24 04 83 F8 7E 0F 87 ? ? ? ? 0F 84 ? ? ? ? 83 F8 71 0F 87 ? ? ? ? 0F 84 ? ? ? ? "
            "83 F8 6A 0F 87 ? ? ? ? 0F 84 ? ? ? ? 48 74 7A 83 E8 63";
        // Copies a menu description into a fresh 0x14-byte list node. (The E8 displacement picks
        // this copy over an identical-looking one that copies a different description type.)
        constexpr auto allocNodePattern =
            "6A 08 B8 ? ? ? ? E8 ? ? ? ? 6A 14 E8 ? ? ? ? FF 75 08 83 65 FC 00 8B F0 8D 46 08 50 89 75 "
            "EC E8 C0 FF FF FF";

        struct MenuDesc {
            uint32_t flags;
            uint32_t label;
            uint32_t id;
        };

        using StringCtorFn = void* (__thiscall*)(void* self, const wchar_t* text);
        using StringDtorFn = void (__thiscall*)(void* self);
        using AllocNodeFn = void* (__stdcall*)(void* desc);

        using MenuBuildFn = bool (__fastcall*)(void* view, void* edx, void* window, int x, int w,
                                               void* list, int a5, int a6, int a7);
        using DispatchFn = void (__fastcall*)(void* popup, void* edx, uint32_t id);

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

        bool __fastcall hookedMenuBuild(void* view, void* edx, void* window, int x, int w, void* list,
            int a5, int a6, int a7) {
            const size_t count = g_buildCallbackCount.load(memory_order_acquire);

            for (size_t i = 0; i < count; ++i) {
                __try {
                    g_buildCallbacks[i](list);
                }
                __except (EXCEPTION_EXECUTE_HANDLER) {
                }
            }

            auto original = (MenuBuildFn)g_menuHook->getOriginal();
            return original(view, edx, window, x, w, list, a5, a6, a7);
        }

        void __fastcall hookedDispatch(void* popup, void* edx, uint32_t id) {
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
            original(popup, edx, id);
        }

        void ensureHooks() {
            if (g_triedHooks) {
                return;
            }

            g_triedHooks = true;

            if (auto esl = GetModuleHandleA("ESL.dll")) {
                g_stringCtor = (StringCtorFn)GetProcAddress(esl,
                    "??0?$CStringT@_WVunicode_string_trait@esl@@Vunicode_string_implement@2@@esl@@QAE@PB_W@Z");
                g_stringDtor = (StringDtorFn)GetProcAddress(esl,
                    "??1?$CStringT@_WVunicode_string_trait@esl@@Vunicode_string_implement@2@@esl@@QAE@XZ");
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

        uint32_t labelStorage[2] = { 0, 0 };
        g_stringCtor(labelStorage, label);

        MenuDesc desc;
        desc.flags = 0;
        desc.label = labelStorage[0];
        desc.id = id;

        void* node = g_allocNode(&desc);

        if (g_stringDtor != nullptr) {
            g_stringDtor(labelStorage);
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

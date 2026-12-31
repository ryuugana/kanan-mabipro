#include <cstdint>
#include <cstring>

#include <Windows.h>

#include "ItemXml.hpp"
#include "Log.hpp"

using namespace std;

namespace kanan {
    namespace {
        // The game's esl::CStringT<wchar_t> and esl::CMXMLNode are each a single pointer; the buffers
        // here are bigger than that, to be safe, and used only through the game's own functions.
        using StringFromTextFn = void*(__thiscall*)(void* self, const wchar_t* text);
        using StringNewFn = void*(__thiscall*)(void* self);
        using StringFreeFn = void(__thiscall*)(void* self);
        using StringContentFn = const wchar_t*(__thiscall*)(const void* self);

        using XmlDataFn = const void*(__thiscall*)(void* item);
        using NodeIsNullFn = bool(__thiscall*)(const void* node);
        using NodeAttributeFn = bool(__thiscall*)(const void* node, const void* name, void* value);
        // A CMXMLNode returned by value: the caller gives the room for it.
        using NodeChildFn = void*(__thiscall*)(const void* node, void* result, const void* name);
        using NodeFreeFn = void(__thiscall*)(void* node);

        using DbDescFn = const void*(__thiscall*)(void* item);
        using AnimationTypeFn = const void*(__thiscall*)(const void* desc);
        using CheckStringIdFn = bool(__thiscall*)(const void* item, const wchar_t* text);

        // esl::CStringT<wchar_t, unicode_string_trait, unicode_string_implement> as it is written in the
        // mangled names of the game's functions.
        constexpr auto stringTemplate = "?$CStringT@_WVunicode_string_trait@esl@@Vunicode_string_implement@2@";

        struct Functions {
            StringFromTextFn stringFromText{ nullptr };
            StringNewFn stringNew{ nullptr };
            StringFreeFn stringFree{ nullptr };
            StringContentFn stringContent{ nullptr };
            XmlDataFn xmlData{ nullptr };
            NodeIsNullFn nodeIsNull{ nullptr };
            NodeAttributeFn nodeAttribute{ nullptr };
            NodeChildFn nodeChild{ nullptr };
            NodeFreeFn nodeFree{ nullptr };
            DbDescFn dbDesc{ nullptr };
            AnimationTypeFn animationType{ nullptr };
            CheckStringIdFn checkStringId{ nullptr };
            bool loaded{ false };
            bool ok{ false };
        };

        Functions g;

        template <typename T>
        T find(HMODULE module, const string& name) {
            return module != nullptr ? (T)GetProcAddress(module, name.c_str()) : nullptr;
        }

        const Functions& functions() {
            if (g.loaded) {
                return g;
            }

            g.loaded = true;

            auto esl = GetModuleHandleA("ESL.dll");
            auto standard = GetModuleHandleA("Standard.dll");
            const string t = stringTemplate;

            g.stringFromText = find<StringFromTextFn>(esl, "??0" + t + "@esl@@QEAA@PEB_W@Z");
            g.stringNew = find<StringNewFn>(esl, "??0" + t + "@esl@@QEAA@XZ");
            g.stringFree = find<StringFreeFn>(esl, "??1" + t + "@esl@@QEAA@XZ");
            g.stringContent = find<StringContentFn>(esl, "?GetSafeContent@" + t + "@esl@@QEBAPEB_WXZ");
            g.nodeIsNull = find<NodeIsNullFn>(esl, "?IsNull@CMXMLNode@esl@@QEBA_NXZ");
            g.nodeAttribute = find<NodeAttributeFn>(esl, "?GetAttribute@CMXMLNode@esl@@QEBA_NAEBV" + t + "@2@AEAV32@@Z");
            g.nodeChild = find<NodeChildFn>(esl, "?GetChildNode@CMXMLNode@esl@@QEBA?AV12@AEBV" + t + "@2@@Z");
            g.nodeFree = find<NodeFreeFn>(esl, "??1CMXMLNode@esl@@QEAA@XZ");
            g.xmlData = find<XmlDataFn>(standard, "?XMLData@IItem@core@@QEBAAEBVCMXMLNode@esl@@XZ");
            g.dbDesc = find<DbDescFn>(standard, "?GetDBDesc@IItem@core@@QEBAPEBUSItemDBDesc@@XZ");
            g.animationType = find<AnimationTypeFn>(standard, "?GetAnimationType@SItemDBDesc@@QEBAAEBV" + t + "@esl@@XZ");
            g.checkStringId = find<CheckStringIdFn>(standard, "?CheckFastStringID@IItem@core@@QEBA_NPEB_W@Z");

            g.ok = g.stringFromText && g.stringNew && g.stringFree && g.stringContent && g.nodeIsNull &&
                g.nodeAttribute && g.nodeChild && g.nodeFree && g.xmlData && g.dbDesc && g.animationType &&
                g.checkStringId;

            log("[ItemXml] The game's item data functions %s.", g.ok ? "were found" : "were NOT all found");

            return g;
        }

        // A game string, freed when it goes out of scope.
        struct GameString {
            alignas(8) uint8_t raw[16];

            GameString() {
                memset(raw, 0, sizeof(raw));
                functions().stringNew(raw);
            }

            explicit GameString(const wchar_t* text) {
                memset(raw, 0, sizeof(raw));
                functions().stringFromText(raw, text);
            }

            ~GameString() {
                functions().stringFree(raw);
            }

            GameString(const GameString&) = delete;
            GameString& operator=(const GameString&) = delete;

            wstring text() const {
                auto content = functions().stringContent(raw);

                return content != nullptr ? wstring{ content } : wstring{};
            }
        };

        // A node the game made for us (a child of another), freed when it goes out of scope.
        struct ChildNode {
            alignas(8) uint8_t raw[16];
            bool made{ false };

            ChildNode() {
                memset(raw, 0, sizeof(raw));
            }

            ~ChildNode() {
                if (made) {
                    functions().nodeFree(raw);
                }
            }

            ChildNode(const ChildNode&) = delete;
            ChildNode& operator=(const ChildNode&) = delete;
        };

        optional<wstring> readAttribute(const void* node, const wchar_t* name) {
            const auto& f = functions();
            GameString key{ name };
            GameString value;

            if (!f.nodeAttribute(node, key.raw, value.raw)) {
                return nullopt;
            }

            return value.text();
        }
    }

    ItemXml::ItemXml(void* item)
        : m_item{ item },
        m_root{ nullptr }
    {
        const auto& f = functions();

        if (f.ok && item != nullptr) {
            m_root = f.xmlData(item);

            if (m_root != nullptr && f.nodeIsNull(m_root)) {
                m_root = nullptr;
            }
        }
    }

    bool ItemXml::isValid() const {
        return m_root != nullptr;
    }

    optional<wstring> ItemXml::attribute(const wchar_t* name) const {
        if (m_root == nullptr) {
            return nullopt;
        }

        return readAttribute(m_root, name);
    }

    optional<wstring> ItemXml::childAttribute(const wchar_t* child, const wchar_t* name) const {
        if (m_root == nullptr) {
            return nullopt;
        }

        const auto& f = functions();
        GameString childName{ child };
        ChildNode node;

        f.nodeChild(m_root, node.raw, childName.raw);
        node.made = true;

        if (f.nodeIsNull(node.raw)) {
            return nullopt;
        }

        return readAttribute(node.raw, name);
    }

    wstring ItemXml::animationType() const {
        const auto& f = functions();

        if (!f.ok || m_item == nullptr) {
            return {};
        }

        auto desc = f.dbDesc(m_item);

        if (desc == nullptr) {
            return {};
        }

        auto text = f.animationType(desc);
        auto content = text != nullptr ? f.stringContent(text) : nullptr;

        return content != nullptr ? wstring{ content } : wstring{};
    }

    bool ItemXml::hasCategory(const wchar_t* text) const {
        const auto& f = functions();

        return f.ok && m_item != nullptr && f.checkStringId(m_item, text);
    }
}

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <cwchar>

#include <imgui.h>

#include <Scan.hpp>
#include <String.hpp>

#include "Log.hpp"
#include "ShowTrueDurability.hpp"

using namespace std;

namespace kanan {
    using GetColorFn = unsigned long(__fastcall*)(void* item, unsigned long index);
    using GetDurabilityFn = unsigned long(__fastcall*)(void* item);
    using GetDBClassIdFn = uint32_t(__fastcall*)(void* item);
    using IsProductionPropFn = bool(__fastcall*)(void* mgr, uint32_t classId);
    using AssignFn = void* (__fastcall*)(void* cstring, const wchar_t* text);
    using DurabilityTextFn = void* (__fastcall*)(void* outCString, void* item);

    static GetColorFn g_getColor{ nullptr };
    static GetDurabilityFn g_getDurability{ nullptr };
    static GetDurabilityFn g_getDurabilityMax{ nullptr };
    static GetDurabilityFn g_getInterfaceDurability{ nullptr };
    static GetDurabilityFn g_getInterfaceDurabilityMax{ nullptr };
    static GetDBClassIdFn g_getDBClassId{ nullptr };
    static IsProductionPropFn g_isProductionProp{ nullptr };
    // ?g_cHouseDynamicObjMgrBlock@core@@3PAEA - the block holds the CHouseDynamicObjMgr that
    // IsProductionProp is called on.
    static void* g_houseDynamicObjMgrBlock{ nullptr };
    // esl::CStringT<wchar_t>::operator=(const wchar_t*)
    static AssignFn g_cstringAssign{ nullptr };

    // The durability text given to the game in place of "code.client.msg.item_durability".
    static wchar_t g_durabilityText[512]{ L"Durability {1}/{3} ({0}/{2})" };
    static wchar_t g_itemColorText[64]{};
    static const wchar_t g_fullDurabilityColor[] = L"<color=3>";
    static const wchar_t g_lowDurabilityColor[] = L"<color=2>";

    static const char* DEFAULT_FORMAT = "Durability {1}/{3} ({0}/{2})";

    static ShowTrueDurability* g_mod{ nullptr };

    static void formatItemColor(wchar_t* buffer, unsigned long color1, unsigned long color2, unsigned long color3) {
        swprintf_s(buffer, 64, L"%08lX %08lX %08lX", color1, color2, color3);
    }

    // 700.2 x64 durability text builder (Pleione.dll): FUN_1801721b2 (695 bytes), the only xref of
    // the wide string "code.client.msg.item_durability" (0x180896c34):
    //
    //   CStringT* __fastcall FUN_1801721b2(CStringT* out /*rcx*/, core::IItem* item /*rdx*/)
    //
    //   production props (IsProductionProp(GetDBClassId(item))): use "code.client.msg.item_durability_current"
    //   otherwise: GetLocalText("code.client.msg.item_durability") -> CFormatter
    //              << GetDurability/1000 << GetDurabilityMax/1000 -> GetString
    //   then the colour: GetInterfaceDurability <= 0x0A && <= (int)(GetInterfaceDurabilityMax*0.2f + 0.99f)
    //                    -> "<color=2>" + text + "</color>"   (0x1801723b0..0x18017245d)
    //
    // The old x86 mod hooked the CFormatter insertions (hookDurabilityText) and the
    // GetInterfaceDurability comparison (hookDurabilityColor) with naked asm. Here the whole
    // builder is hooked at its entry instead: the original still runs (so `out` is a valid
    // CStringT and the production-prop text is untouched) and the returned text is replaced
    // with the player's format. The old asm's values map as:
    //   {0} = ceil(GetDurability/1000), {1} = GetDurability, {2} = ceil(GetDurabilityMax/1000),
    //   {3} = GetDurabilityMax, {4} = "%08lX %08lX %08lX" of GetColor(item, 0..2).
    constexpr auto durabilityTextPattern =
        "55 56 57 48 83 EC 70 48 8D 6C 24 70 48 C7 45 F8 FE FF FF FF 48 89 D6 48 89 4D E0";

    // The "durability line only" type check at the end of FUN_180170802's type gate, 700.2:
    //   cmp eax, 0x1B / jne other / lea rcx,[rbp-0x18] / mov rdx,rsi / call <durability line>
    // (0x180170F82). Old x86: cmp eax,1Bh / jne, nopped by the mod for Show Item Color.
    constexpr auto otherTypeGatePattern = "83 F8 1B 75 ? 48 8D 4D ? 48 89 F2 E8";

    static bool isProductionProp(void* item) {
        if (g_isProductionProp == nullptr || g_houseDynamicObjMgrBlock == nullptr || g_getDBClassId == nullptr) {
            return false;
        }

        // Its `this` is the address of the block (the export itself); IsProductionProp loads the
        // manager pointer from it (`mov rcx,[rcx]` at 0x1800f79c6).
        return g_isProductionProp(g_houseDynamicObjMgrBlock, g_getDBClassId(item));
    }

    // Replaces {0}..{4} in the player's format with the values. Any other {..} is left as is.
    static void substituteFormat(wchar_t* out, size_t outCount, const wchar_t* format, const wchar_t* const values[5]) {
        size_t n = 0;

        for (const wchar_t* p = format; *p != L'\0' && n + 1 < outCount; ++p) {
            if (p[0] == L'{' && p[1] >= L'0' && p[1] <= L'4' && p[2] == L'}') {
                for (const wchar_t* v = values[p[1] - L'0']; *v != L'\0' && n + 1 < outCount; ++v) {
                    out[n++] = *v;
                }

                p += 2;
            }
            else {
                out[n++] = *p;
            }
        }

        out[n] = L'\0';
    }

    void* __fastcall ShowTrueDurability::hookDurabilityText(void* outCString, void* item) {
        auto self = g_mod;

        if (self == nullptr || self->m_hook == nullptr) {
            return outCString;
        }

        auto original = (DurabilityTextFn)self->m_hook->getOriginal();
        auto result = original(outCString, item);

        if (!self->m_enabled || outCString == nullptr || item == nullptr || g_cstringAssign == nullptr) {
            return result;
        }

        if (g_getDurability == nullptr || g_getDurabilityMax == nullptr) {
            return result;
        }

        // Production props keep the game's "current/max" text, as before.
        if (isProductionProp(item)) {
            return result;
        }

        __try {
            const unsigned long durability = g_getDurability(item);
            const unsigned long durabilityMax = g_getDurabilityMax(item);

            wchar_t value0[24]{};
            wchar_t value1[24]{};
            wchar_t value2[24]{};
            wchar_t value3[24]{};

            swprintf_s(value0, L"%lu", (durability + 999) / 1000);
            swprintf_s(value1, L"%lu", durability);
            swprintf_s(value2, L"%lu", (durabilityMax + 999) / 1000);
            swprintf_s(value3, L"%lu", durabilityMax);

            if (g_getColor != nullptr) {
                formatItemColor(g_itemColorText, g_getColor(item, 0), g_getColor(item, 1), g_getColor(item, 2));
            }
            else {
                g_itemColorText[0] = L'\0';
            }

            const wchar_t* values[5] = { value0, value1, value2, value3, g_itemColorText };
            wchar_t core[768]{};

            substituteFormat(core, 768, g_durabilityText, values);

            // Same colour rules the client uses, with full durability given its own colour.
            const wchar_t* color = nullptr;

            if (durabilityMax == durability) {
                color = g_fullDurabilityColor;
            }
            else if (g_getInterfaceDurability != nullptr && g_getInterfaceDurabilityMax != nullptr) {
                const unsigned long iface = g_getInterfaceDurability(item);

                if (iface <= 0x0A) {
                    const unsigned long ifaceMax = g_getInterfaceDurabilityMax(item);
                    const int threshold = (int)((float)ifaceMax * 0.2f + 0.99f);

                    if ((int)iface <= threshold) {
                        color = g_lowDurabilityColor;
                    }
                }
            }

            wchar_t text[896]{};

            if (color != nullptr) {
                swprintf_s(text, L"%s%s</color>", color, core);
            }
            else {
                wcscpy_s(text, core);
            }

            g_cstringAssign(outCString, text);
        }
        __except (EXCEPTION_EXECUTE_HANDLER) {
            return result;
        }

        return result;
    }

    ShowTrueDurability::ShowTrueDurability()
        : m_enabled{ false },
        m_showItemColor{ false },
        m_format{},
        m_isAvailable{ false },
        m_hook{},
        m_colorPatches{}
    {
        log("[ShowTrueDurability] Entering constructor...");

        strcpy_s(m_format, DEFAULT_FORMAT);

        g_mod = this;

        auto standard = GetModuleHandleA("Standard.dll");
        auto esl = GetModuleHandleA("ESL.dll");

        if (standard == nullptr || esl == nullptr) {
            log("[ShowTrueDurability] Game modules are not loaded.");
            log("[ShowTrueDurability] Leaving constructor.");
            return;
        }

        // 700.2 x64 export mangling (old x86: ...@@QBEK...Z).
        g_getColor = (GetColorFn)GetProcAddress(standard, "?GetColor@IItem@core@@QEBAKK@Z");
        g_getDurability = (GetDurabilityFn)GetProcAddress(standard, "?GetDurability@IItem@core@@QEBAKXZ");
        g_getDurabilityMax = (GetDurabilityFn)GetProcAddress(standard, "?GetDurabilityMax@IItem@core@@QEBAKXZ");
        g_getInterfaceDurability = (GetDurabilityFn)GetProcAddress(standard, "?GetInterfaceDurability@IItem@core@@QEBAKXZ");
        g_getInterfaceDurabilityMax = (GetDurabilityFn)GetProcAddress(standard, "?GetInterfaceDurabilityMax@IItem@core@@QEBAKXZ");
        g_getDBClassId = (GetDBClassIdFn)GetProcAddress(standard, "?GetDBClassId@IItem@core@@QEBAKXZ");
        g_isProductionProp = (IsProductionPropFn)GetProcAddress(standard, "?IsProductionProp@CHouseDynamicObjMgr@core@@QEAA_NK@Z");
        g_houseDynamicObjMgrBlock = (void*)GetProcAddress(standard, "?g_cHouseDynamicObjMgrBlock@core@@3PAEA");
        g_cstringAssign = (AssignFn)GetProcAddress(esl,
            "??4?$CStringT@_WVunicode_string_trait@esl@@Vunicode_string_implement@2@@esl@@QEAAAEAV01@PEB_W@Z");

        if (g_getColor == nullptr || g_getDurability == nullptr || g_getDurabilityMax == nullptr ||
            g_getInterfaceDurability == nullptr || g_getInterfaceDurabilityMax == nullptr || g_cstringAssign == nullptr) {
            log("[ShowTrueDurability] Failed to find the item functions.");
            log("[ShowTrueDurability] Leaving constructor.");
            return;
        }

        // 1. The durability text builder (the only xref of "code.client.msg.item_durability").
        auto hook = scan("Pleione.dll", durabilityTextPattern);

        if (!hook) {
            log("[ShowTrueDurability] Failed to find the durability text.");
            log("[ShowTrueDurability] Leaving constructor.");
            return;
        }

        m_hook = std::make_unique<FunctionHook>(*hook, (uintptr_t)&ShowTrueDurability::hookDurabilityText);

        if (!m_hook->isValid()) {
            log("[ShowTrueDurability] Failed to hook the durability text at %p.", (void*)*hook);
            log("[ShowTrueDurability] Leaving constructor.");
            return;
        }

        m_isAvailable = true;

        // 2. The item type gate in FUN_180170802 (the stat block in front of the description):
        //      cmp eax,0x1B / ja other / mov ecx,0x3878 / bt ecx,eax ...   (armour-like types)
        //      mov ecx,0x780 / bt ecx,eax ...                            (weapon types)
        //      cmp eax,0x1B / jne other / <durability line>              (durability only)
        //    Vanilla gives the durability-only line to type 0x1B alone; the old x86 mod made the
        //    other types take the durability line too (it nopped `cmp eax,1Bh / jne` and made
        //    `type < 3` jump to the line). Same here: nop that jne so the types that are neither a
        //    weapon nor armour take the durability-only path. Do NOT widen the 0x3878 armour mask:
        //    that sends weapons down the armour branch, hiding their attack stats (and the ego
        //    <color=5> block) and showing Defense Rate/Protection instead.
        if (auto gate = scan("Pleione.dll", otherTypeGatePattern)) {
            const auto jne = *gate + 3;      // 75 rel8 (jne other)

            if (*(uint8_t*)jne == 0x75) {
                Patch durabilityOnly{};
                durabilityOnly.address = jne;
                durabilityOnly.bytes = { 0x90, 0x90 };
                m_colorPatches.emplace_back(durabilityOnly);
            }
            else {
                log("[ShowTrueDurability] Durability type check is not laid out as expected at %p; color codes will only show on items with durability.", (void*)*gate);
            }
        }
        else {
            log("[ShowTrueDurability] Failed to find the durability type check; color codes will only show on items with durability.");
        }

        log("[ShowTrueDurability] Found the durability text at %p", (void*)*hook);
        log("[ShowTrueDurability] Leaving constructor...");
    }

    ShowTrueDurability::~ShowTrueDurability() {
        if (m_hook != nullptr) {
            m_hook->remove();
        }

        g_mod = nullptr;
    }

    void ShowTrueDurability::buildText() {
        auto text = widen(m_format);

        if (m_showItemColor) {
            text += L"</color>\nColor {4}";
        }

        wcsncpy_s(g_durabilityText, text.c_str(), _TRUNCATE);
    }

    void ShowTrueDurability::apply() {
        if (!m_isAvailable) {
            return;
        }

        log("[ShowTrueDurability] Toggling %s (item color %s)", m_enabled ? "on" : "off", m_showItemColor ? "on" : "off");

        buildText();

        for (auto& p : m_colorPatches) {
            if (m_enabled && m_showItemColor) {
                patch(p);
            }
            else {
                undoPatch(p);
            }
        }
    }

    void ShowTrueDurability::onUI() {
        if (ImGui::TreeNode("Show True Durability")) {
            if (!m_isAvailable) {
                ImGui::TextWrapped("Not available for this version of the game.");
                ImGui::TreePop();
                return;
            }

            ImGui::TextWrapped(
                "Shows item durability with 1000x precision in item descriptions. "
                "Items at full durability are shown in a different color."
            );
            ImGui::Spacing();

            if (ImGui::Checkbox("Show True Durability", &m_enabled)) {
                apply();
            }

            if (ImGui::Checkbox("Show Item Color Codes", &m_showItemColor)) {
                apply();
            }

            if (ImGui::IsItemHovered()) {
                ImGui::SetTooltip("Adds the item's three color codes under the durability, also on items without durability.");
            }

            ImGui::Spacing();
            ImGui::TextWrapped(
                "Durability text: {0} = durability, {1} = durability x1000, "
                "{2} = maximum durability, {3} = maximum durability x1000."
            );

            if (ImGui::InputText("Text", m_format, sizeof(m_format))) {
                buildText();
            }

            if (ImGui::Button("Reset Text")) {
                strcpy_s(m_format, DEFAULT_FORMAT);
                buildText();
            }

            ImGui::TreePop();
        }
    }

    void ShowTrueDurability::onConfigLoad(const Config& cfg) {
        m_enabled = cfg.get<bool>("ShowTrueDurability.Enabled").value_or(false);
        m_showItemColor = cfg.get<bool>("ShowTrueDurability.ShowItemColor").value_or(false);
        strncpy_s(m_format, cfg.get("ShowTrueDurability.Format").value_or(DEFAULT_FORMAT).c_str(), _TRUNCATE);

        if (m_enabled) {
            apply();
        }
    }

    void ShowTrueDurability::onConfigSave(Config& cfg) {
        cfg.set<bool>("ShowTrueDurability.Enabled", m_enabled);
        cfg.set<bool>("ShowTrueDurability.ShowItemColor", m_showItemColor);
        cfg.set("ShowTrueDurability.Format", m_format);
    }
}

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <cwchar>

#include <imgui.h>

#include <Scan.hpp>

#include "Log.hpp"
#include "ShowTrueFoodQuality.hpp"

namespace kanan {
    // 700.2 x64 food tooltip builder (Pleione.dll): FUN_1803c78a0 (609 bytes):
    //
    //   CStringT* __fastcall FUN_1803c78a0(CStringT* out /*rcx*/, uint quality /*edx*/,
    //                                      uint16 arg3 /*r8w*/, CStringT* arg4 /*r9*/,
    //                                      char arg5 /*[rbp+0x40]*/, char arg6 /*[rbp+0x48]*/)
    //
    // out = "\n\n"; if (arg6) { out += localize("code.interface.msg.foodtooltip_quality");
    //                           out += stars(quality); }               // 0x51 / 0x29 / -0x27 / -0x4F
    //   if (arg5) { ... "\n<bold>" + localize("code.interface.msg.foodtooltip_whose") + "</bold>" }
    //
    // The old x86 build had one shared `mov ecx,ebx; call [CStringT::operator+=(const wchar_t*)]`
    // tail that the mod hooked (popping the star literal off the stack, EAX = quality, EBX = text).
    // 700.2 inlines five separate `lea rdx,literal; mov rcx,[rbp-10h]; call operator+=` sites
    // (calls at 0x1803c794b / 0x1803c7963 / 0x1803c797b / 0x1803c7993 / 0x1803c79a6) and keeps the
    // quality in EDI, which a C++ hook cannot read, so the whole builder is hooked at its entry
    // and the quality number is inserted after the stars in the finished text.
    constexpr auto foodTooltipPattern =
        "55 56 57 48 83 EC 70 48 8D 6C 24 70 48 C7 45 F8 FE FF FF FF 4C 89 4D D8 66 44 89 C6 89 D7";

    // The star literals, by the same thresholds the client uses.
    constexpr int32_t star5Quality = 0x51;
    constexpr int32_t star4Quality = 0x29;
    constexpr int32_t star3Quality = -0x27;
    constexpr int32_t star2Quality = -0x4F;

    // esl::CStringT<wchar_t>::GetContent() and operator=(const wchar_t*) (ESL.dll, x64 exports).
    using GetContentFn = const wchar_t* (__fastcall*)(void* cstring);
    using AssignFn = void* (__fastcall*)(void* cstring, const wchar_t* text);

    static GetContentFn g_getContent{ nullptr };
    static AssignFn g_assign{ nullptr };

    static ShowTrueFoodQuality* g_mod{ nullptr };

    static const wchar_t* starText(int32_t quality) {
        if (quality >= star5Quality) {
            return L"<symbol>$$$$$<alphanumeric>";
        }

        if (quality >= star4Quality) {
            return L"<symbol>$$$$<alphanumeric>";
        }

        if (quality >= star3Quality) {
            return L"<symbol>$$$<alphanumeric>";
        }

        if (quality >= star2Quality) {
            return L"<symbol>$$<alphanumeric>";
        }

        return L"<symbol>$<alphanumeric>";
    }

    void* __fastcall ShowTrueFoodQuality::hookFoodTooltip(void* out, uint32_t quality, uint16_t arg3, void* arg4, uint8_t arg5, uint8_t arg6) {
        auto self = g_mod;

        if (self == nullptr || self->m_hook == nullptr) {
            return out;
        }

        auto original = (decltype(hookFoodTooltip)*)self->m_hook->getOriginal();
        auto result = original(out, quality, arg3, arg4, arg5, arg6);

        if (!self->m_enabled || out == nullptr || g_getContent == nullptr || g_assign == nullptr) {
            return result;
        }

        // Insert " (quality)" right after the star text the game just appended. The star literal
        // for this quality only appears here when the game appended stars at all (arg6 != 0); if it
        // is not in the text there is nothing to annotate.
        const int32_t signedQuality = (int32_t)quality;
        const wchar_t* content = g_getContent(out);

        if (content == nullptr) {
            return result;
        }

        const wchar_t* stars = starText(signedQuality);
        const wchar_t* found = wcsstr(content, stars);

        if (found == nullptr) {
            return result;
        }

        const size_t total = wcslen(content);
        const size_t before = (size_t)(found - content) + wcslen(stars);
        wchar_t suffix[24]{};

        if (swprintf_s(suffix, L" (%d)", signedQuality) < 0) {
            return result;
        }

        const size_t suffixLen = wcslen(suffix);
        constexpr size_t bufferCount = 1024;

        if (total + suffixLen >= bufferCount) {
            log("[ShowTrueFoodQuality] Food tooltip text is too long to annotate");
            return result;
        }

        wchar_t buffer[bufferCount]{};

        wmemcpy(buffer, content, before);
        wmemcpy(buffer + before, suffix, suffixLen);
        wmemcpy(buffer + before + suffixLen, content + before, total - before + 1);

        g_assign(out, buffer);

        return result;
    }

    ShowTrueFoodQuality::ShowTrueFoodQuality()
        : PatchMod{ "Show True Food Quality", "Shows the exact quality number next to the stars on food." },
        m_enabled{ false },
        m_isAvailable{ false },
        m_hook{}
    {
        log("[ShowTrueFoodQuality] Entering constructor...");

        g_mod = this;

        auto esl = GetModuleHandleA("ESL.dll");

        if (esl != nullptr) {
            g_getContent = (GetContentFn)GetProcAddress(esl,
                "?GetContent@?$CStringT@_WVunicode_string_trait@esl@@Vunicode_string_implement@2@@esl@@QEBAPEB_WXZ");
            g_assign = (AssignFn)GetProcAddress(esl,
                "??4?$CStringT@_WVunicode_string_trait@esl@@Vunicode_string_implement@2@@esl@@QEAAAEAV01@PEB_W@Z");
        }

        if (g_getContent == nullptr || g_assign == nullptr) {
            log("[ShowTrueFoodQuality] Failed to find esl::CStringT<wchar_t>::GetContent / operator=");
        }

        // mov [rbp-0x10], rcx / mov [rbp-0x28], r9 / mov si, r8w / mov edi, edx
        if (auto address = scan("Pleione.dll", foodTooltipPattern)) {
            m_hook = std::make_unique<FunctionHook>(*address, (uintptr_t)&ShowTrueFoodQuality::hookFoodTooltip);

            if (m_hook->isValid()) {
                m_isAvailable = true;
                log("[ShowTrueFoodQuality] Found the food quality text at %p", (void*)*address);
            }
            else {
                log("[ShowTrueFoodQuality] Failed to hook the food quality text at %p", (void*)*address);
            }
        }
        else {
            log("[ShowTrueFoodQuality] Failed to find the food quality text.");
        }

        log("[ShowTrueFoodQuality] Leaving constructor...");
    }

    ShowTrueFoodQuality::~ShowTrueFoodQuality() {
        if (m_hook != nullptr) {
            m_hook->remove();
        }

        g_mod = nullptr;
    }

    void ShowTrueFoodQuality::apply() {
        if (!m_isAvailable) {
            return;
        }

        log("[ShowTrueFoodQuality] Toggling %s", m_enabled ? "on" : "off");
    }

    void ShowTrueFoodQuality::onPatchUI() {
        if (!m_isAvailable) {
            return;
        }

        if (ImGui::Checkbox("Show True Food Quality", &m_enabled)) {
            apply();
        }

        if (ImGui::IsItemHovered()) {
            ImGui::SetTooltip("Shows the exact quality number next to the stars on food.");
        }
    }

    void ShowTrueFoodQuality::onConfigLoad(const Config& cfg) {
        m_enabled = cfg.get<bool>("ShowTrueFoodQuality.Enabled").value_or(false);
    }

    void ShowTrueFoodQuality::onConfigSave(Config& cfg) {
        cfg.set<bool>("ShowTrueFoodQuality.Enabled", m_enabled);
    }
}

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <cwctype>
#include <memory>
#include <string>

#include <imgui.h>

#include <FunctionHook.hpp>
#include <Scan.hpp>
#include <String.hpp>

#include "Log.hpp"
#include "TimeAlarm.hpp"

using namespace std;

namespace kanan {
    // core (Standard.dll). 700.2 is x64: the plain x64 convention everywhere; a class returned
    // by value (GetLocalText's CFormatter, CFormatter::operator CStringT) is built in a hidden
    // buffer passed as the FIRST argument (rcx), then `this` (rdx), then the explicit args.
    using GetGlobalTimeFn = uint64_t(*)();
    using GlobalTimeToGameTimeFn = void(*)(uint64_t time, unsigned long* day, unsigned long* hour, unsigned long* minute);
    using ShowCaptionFn = void(*)(uint64_t id, const void* text, int style, unsigned long time1, unsigned long time2, unsigned long color, uint64_t unknown);
    using LocalizerInstanceFn = void* (*)();
    // GetLocalText(CLocalizer* this, CFormatter* out, const CStringT& key) on x64: this in rcx,
    // the CFormatter return buffer in rdx, the key in r8 (verified in Standard.dll 0x180076bc6).
    using GetLocalTextFn = void*(*)(void* localizer, void* outFormatter, const void* key);
    // esl (ESL.dll)
    using StringCtorFn = void*(*)(void* str, const wchar_t* text);
    using StringDtorFn = void*(*)(void* str);
    using FormatterToStringFn = void*(*)(void* outString, void* formatter);
    using FormatterDtorFn = void*(*)(void* formatter);

    static GetGlobalTimeFn g_getGlobalTime{ nullptr };
    static GlobalTimeToGameTimeFn g_globalTimeToGameTime{ nullptr };
    static ShowCaptionFn g_showCaption{ nullptr };
    static LocalizerInstanceFn g_localizerInstance{ nullptr };
    static GetLocalTextFn g_getLocalText{ nullptr };
    static StringCtorFn g_stringCtor{ nullptr };
    static StringDtorFn g_stringDtor{ nullptr };
    static FormatterToStringFn g_formatterToString{ nullptr };
    static FormatterDtorFn g_formatterDtor{ nullptr };

    static TimeAlarm* g_timeAlarm{ nullptr };

    static std::unique_ptr<FunctionHook> g_updateHook{};

    // The game's update (700.2 Pleione.dll 0x1801BFBE4, functions\1801bfbe4_FUN_1801bfbe4.c,
    // 1534 bytes, 3 callers): the periodic check that asks core::IServiceMgr::IsUsableContents
    // for contents 14h ("Nao support") and then falls back to IsUsingChristmasEventNaosRespawn /
    // CFeatureMatrix::IsEnable(2Bh). The x86 build patched a jump over the two instructions of
    // that check (push 14h / call [IsUsableContents]) into a naked stub that ran the alarm first.
    // In 700.2 the check is
    //   48 8B 8E D8 01 00 00   mov  rcx, [rsi+1D8h]       (IServiceMgr*; 606.1: [esi+120h])
    //   BA 14 00 00 00         mov  edx, 14h
    //   FF 15 xx xx xx xx      call qword [rip+...]       (IAT slot 0x180860958, IsUsableContents)
    //   84 C0                  test al, al
    //   75 11                  jne  ...
    // (0x1801BFD41..0x1801BFD55). The hook is taken on the function itself instead: the alarm
    // callback runs once per call of the update, exactly where the old stub ran it, and no
    // inline asm or mid-function trampoline is needed.
    static constexpr auto updatePattern =
        "55 41 57 41 56 41 54 56 57 53 48 83 EC 60 48 8D 6C 24 60 48 C7 45 F8 FE FF FF FF 44 89 C3 89 D7";

    using UpdateFn = void(*)(void* self, uint32_t a2, uint32_t a3);

    static void hookedUpdate(void* self, uint32_t a2, uint32_t a3) {
        if (g_timeAlarm != nullptr) {
            g_timeAlarm->onGameUpdate();
        }

        auto orig = (UpdateFn)g_updateHook->getOriginal();

        orig(self, a2, a3);
    }

    // The arguments the game gives stdapi_ShowCaption for the Nao message it shows here.
    static const uint64_t CAPTION_ID = 0x3000000000000000ull;
    static const unsigned long CAPTION_TIME = 5000;

    static const char* STYLES =
        "1: Scrolling message (white)\0"
        "2: Scrolling message (red)\0"
        "3: Center of the screen\0"
        "4: Bottom center\0"
        "5: Left center (like weapon swap)\0"
        "6: Scrolling message (green)\0"
        "7: Center of the screen + system chat message\0"
        "8: Scrolling message (green, second style)\0"
        "9: Center of the screen, blinking 5 times\0";

    // AstralWorld's alarm window: from four game minutes before the set time up to the set time, with
    // the same comparisons (including their quirks around midnight).
    static bool isAlarmTime(int alarmHour, int alarmMinute, unsigned long hour, unsigned long minute) {
        auto min1 = (unsigned long)((alarmMinute - 4) % 60);
        auto min2 = (unsigned long)(alarmMinute % 60);
        auto hour1 = (unsigned long)((alarmHour - alarmMinute / 60) % 24);
        auto hour2 = (unsigned long)((alarmHour + alarmMinute / 60) % 24);

        if (alarmMinute - 4 < 0) {
            hour1 = (unsigned long)(alarmHour - 1);
            min1 = (unsigned long)(60 + alarmMinute - 4);
        }

        // Every hour.
        if (alarmHour == 24) {
            if (min1 > min2) {
                return minute > min1 || minute < min2;
            }

            return minute >= min1 && minute <= min2;
        }

        if (hour1 > hour2) {
            if (hour == hour2) {
                return minute <= min2;
            }

            if (hour == hour1) {
                return minute >= min1;
            }

            return false;
        }

        if (hour1 == hour2) {
            return hour == hour1 && minute >= min1 && minute <= min2;
        }

        if (hour == hour1) {
            return minute >= min1;
        }

        if (hour == hour2) {
            return minute <= min2;
        }

        return false;
    }

    // Whether the text is safe to use as a printf format with the hour and minute: at most two
    // number fields and nothing else.
    static bool isTimeFormat(const wstring& text) {
        int fields = 0;

        for (size_t i = 0; i < text.size(); ++i) {
            if (text[i] != L'%') {
                continue;
            }

            if (++i < text.size() && text[i] == L'%') {
                continue;
            }

            while (i < text.size() && wcschr(L"-+ #0", text[i]) != nullptr) {
                ++i;
            }

            while (i < text.size() && iswdigit(text[i])) {
                ++i;
            }

            if (i >= text.size() || wcschr(L"diuxX", text[i]) == nullptr || ++fields > 2) {
                return false;
            }
        }

        return true;
    }

    TimeAlarm::TimeAlarm()
        : m_enabled{ false },
        m_isAvailable{ false },
        m_alarms{}
    {
        log("[TimeAlarm] Entering constructor...");

        for (auto& alarm : m_alarms) {
            alarm = Alarm{ false, "", 24, 0, 7, false };
        }

        auto standard = GetModuleHandleA("Standard.dll");
        auto esl = GetModuleHandleA("ESL.dll");

        if (standard == nullptr || esl == nullptr) {
            log("[TimeAlarm] Game modules are not loaded.");
            log("[TimeAlarm] Leaving constructor.");
            return;
        }

        // x64 manglings of the 700.2 exports (the old x86 literals no longer resolve:
        // QAE -> QEAA, PAV/PBV/ABV -> PEAV/PEBV/AEBV, _KAAK11 -> _KAEAK11, ...).
        g_getGlobalTime = (GetGlobalTimeFn)GetProcAddress(standard, "?stdapi_GetGlobalTime@core@@YA_KXZ");                        // 0x18020E49D
        g_globalTimeToGameTime = (GlobalTimeToGameTimeFn)GetProcAddress(standard, "?stdapi_GlobalTimeToGameTime@core@@YAX_KAEAK11@Z"); // 0x18020FE5C
        g_showCaption = (ShowCaptionFn)GetProcAddress(standard, "?stdapi_ShowCaption@core@@YAX_KAEBV?$CStringT@_WVunicode_string_trait@esl@@Vunicode_string_implement@2@@esl@@W4EMessageCaptionType@@KKK0@Z"); // 0x18020CCA4
        g_localizerInstance = (LocalizerInstanceFn)GetProcAddress(standard, "?Instance@CLocalizer@core@@SAAEAV12@XZ");             // 0x180076CE0
        g_getLocalText = (GetLocalTextFn)GetProcAddress(standard, "?GetLocalText@CLocalizer@core@@QEBA?AVCFormatter@esl@@AEBV?$CStringT@_WVunicode_string_trait@esl@@Vunicode_string_implement@2@@4@@Z"); // 0x180076BC6
        g_stringCtor = (StringCtorFn)GetProcAddress(esl, "??0?$CStringT@_WVunicode_string_trait@esl@@Vunicode_string_implement@2@@esl@@QEAA@PEB_W@Z");     // 0x180001C4A
        g_stringDtor = (StringDtorFn)GetProcAddress(esl, "??1?$CStringT@_WVunicode_string_trait@esl@@Vunicode_string_implement@2@@esl@@QEAA@XZ");       // 0x180001C9C
        g_formatterToString = (FormatterToStringFn)GetProcAddress(esl, "??BCFormatter@esl@@QEBA?AV?$CStringT@_WVunicode_string_trait@esl@@Vunicode_string_implement@2@@1@XZ"); // 0x18001E3A4
        g_formatterDtor = (FormatterDtorFn)GetProcAddress(esl, "??1CFormatter@esl@@QEAA@XZ");                                      // 0x18001F3E4

        if (g_getGlobalTime == nullptr || g_globalTimeToGameTime == nullptr || g_showCaption == nullptr ||
            g_localizerInstance == nullptr || g_getLocalText == nullptr || g_stringCtor == nullptr ||
            g_stringDtor == nullptr || g_formatterToString == nullptr || g_formatterDtor == nullptr) {
            log("[TimeAlarm] Failed to find the game functions.");
            log("[TimeAlarm] Leaving constructor.");
            return;
        }

        // Where the alarm is driven from: the game update that runs the Nao support check (see the
        // note by updatePattern). 700.2: 0x1801BFBE4 (functions\1801bfbe4_FUN_1801bfbe4.c).
        auto address = scan("Pleione.dll", updatePattern);

        if (!address) {
            log("[TimeAlarm] Failed to find the game update.");
            log("[TimeAlarm] Leaving constructor.");
            return;
        }

        g_updateHook = std::make_unique<FunctionHook>(*address, (uintptr_t)&hookedUpdate);
        m_isAvailable = g_updateHook->isValid();
        g_timeAlarm = this;

        log("[TimeAlarm] %s the game update at %p", m_isAvailable ? "Hooked" : "Failed to hook", (void*)*address);
        log("[TimeAlarm] Leaving constructor.");
    }

    TimeAlarm::~TimeAlarm() {
        if (g_timeAlarm == this) {
            g_timeAlarm = nullptr;
        }
    }

    void TimeAlarm::onGameUpdate() {
        if (!m_enabled) {
            return;
        }

        unsigned long day{}, hour{}, minute{};

        g_globalTimeToGameTime(g_getGlobalTime(), &day, &hour, &minute);

        for (auto& alarm : m_alarms) {
            if (!alarm.enabled) {
                continue;
            }

            if (isAlarmTime(alarm.hour, alarm.minute, hour, minute)) {
                if (!alarm.hasRung) {
                    alarm.hasRung = true;
                    show(alarm, hour, minute);
                }
            }
            else {
                alarm.hasRung = false;
            }
        }
    }

    void TimeAlarm::show(const Alarm& alarm, unsigned long hour, unsigned long minute) {
        auto text = widen(alarm.text);
        wchar_t message[512]{};

        if (isTimeFormat(text)) {
            swprintf_s(message, text.c_str(), (hour + (minute + 3) / 60) % 24, (minute + 3) % 60);
        }
        else {
            wcsncpy_s(message, text.c_str(), _TRUNCATE);
        }

        log("[TimeAlarm] Alarm at %02lu:%02lu", hour, minute);

        // Same path as the game's own message: the text goes through the localizer and formatter,
        // then to stdapi_ShowCaption. esl::CStringT is a single pointer; the formatter is small.
        uintptr_t key[4]{};
        uintptr_t caption[4]{};
        alignas(16) uint8_t formatter[64]{};

        g_stringCtor(key, message);
        // x64: the returned CFormatter / CStringT is built in the hidden buffer passed first (rcx).
        g_getLocalText(g_localizerInstance(), formatter, key);
        g_formatterToString(caption, formatter);
        g_showCaption(CAPTION_ID, caption, alarm.style, CAPTION_TIME, CAPTION_TIME, 0xFFFFFFFF, 0);
        g_stringDtor(caption);
        g_formatterDtor(formatter);
        g_stringDtor(key);
    }

    void TimeAlarm::apply() {
        if (!m_isAvailable) {
            return;
        }

        log("[TimeAlarm] Toggling %s", m_enabled ? "on" : "off");

        // The hook stays installed; onGameUpdate() does nothing while the mod is off.
        if (!m_enabled) {
            for (auto& alarm : m_alarms) {
                alarm.hasRung = false;
            }
        }
    }

    void TimeAlarm::onUI() {
        if (ImGui::TreeNode("Time Alarm")) {
            if (!m_isAvailable) {
                ImGui::TextWrapped("Not available for this version of the game.");
                ImGui::TreePop();
                return;
            }

            ImGui::TextWrapped(
                "Shows a message on screen at set in-game (Erinn) times. An alarm goes off once, "
                "during the four game minutes before its time. Set the hour to 24 to be alerted every hour. "
                "The message can show the time with %%02d:%%02d (hour, then minute)."
            );
            ImGui::Spacing();

            if (ImGui::Checkbox("Enable Time Alarms", &m_enabled)) {
                apply();
            }

            for (int i = 0; i < (int)m_alarms.size(); ++i) {
                auto& alarm = m_alarms[i];
                char label[32]{};

                sprintf_s(label, "Alarm %d%s", i + 1, alarm.enabled ? " (on)" : "");

                ImGui::PushID(i);

                if (ImGui::TreeNode("alarm", "%s", label)) {
                    ImGui::Checkbox("On", &alarm.enabled);
                    ImGui::InputText("Message", alarm.text, sizeof(alarm.text));

                    if (ImGui::InputInt("Hour (24 = every hour)", &alarm.hour)) {
                        alarm.hour = std::clamp(alarm.hour, 0, 24);
                        alarm.hasRung = false;
                    }

                    if (ImGui::InputInt("Minute", &alarm.minute)) {
                        alarm.minute = std::clamp(alarm.minute, 0, 60);
                        alarm.hasRung = false;
                    }

                    int style = alarm.style - 1;

                    if (ImGui::Combo("Style", &style, STYLES)) {
                        alarm.style = style + 1;
                    }

                    ImGui::TreePop();
                }

                ImGui::PopID();
            }

            ImGui::TreePop();
        }
    }

    void TimeAlarm::onConfigLoad(const Config& cfg) {
        m_enabled = cfg.get<bool>("TimeAlarm.Enabled").value_or(false);

        for (int i = 0; i < (int)m_alarms.size(); ++i) {
            auto& alarm = m_alarms[i];
            auto key = "TimeAlarm.Alarm" + to_string(i + 1) + ".";

            alarm.enabled = cfg.get<bool>(key + "Enabled").value_or(false);
            strncpy_s(alarm.text, cfg.get(key + "Text").value_or("").c_str(), _TRUNCATE);
            alarm.hour = std::clamp(cfg.get<int>(key + "Hour").value_or(24), 0, 24);
            alarm.minute = std::clamp(cfg.get<int>(key + "Minute").value_or(0), 0, 60);
            alarm.style = cfg.get<int>(key + "Style").value_or(7);
            alarm.hasRung = false;

            // AstralWorld meant to use style 3 for anything outside 1-9.
            if (alarm.style < 1 || alarm.style > 9) {
                alarm.style = 3;
            }
        }

        if (m_enabled) {
            apply();
        }
    }

    void TimeAlarm::onConfigSave(Config& cfg) {
        cfg.set<bool>("TimeAlarm.Enabled", m_enabled);

        for (int i = 0; i < (int)m_alarms.size(); ++i) {
            auto& alarm = m_alarms[i];
            auto key = "TimeAlarm.Alarm" + to_string(i + 1) + ".";

            cfg.set<bool>(key + "Enabled", alarm.enabled);
            cfg.set(key + "Text", alarm.text);
            cfg.set<int>(key + "Hour", alarm.hour);
            cfg.set<int>(key + "Minute", alarm.minute);
            cfg.set<int>(key + "Style", alarm.style);
        }
    }
}

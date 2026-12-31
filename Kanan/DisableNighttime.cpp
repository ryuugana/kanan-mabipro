#include <imgui.h>

#include <cstring>
#include <memory>

#include <FunctionHook.hpp>
#include <Scan.hpp>

#include "Log.hpp"
#include "DisableNighttime.hpp"

using namespace std;

namespace kanan {
    static const char* const g_choiceNames[] = { "Game default", "Always day", "Always night" };

    // 700.2 x64: pleione::CAtmosphere::SetSkyTime(float) in Renderer2.dll, export
    // ?SetSkyTime@CAtmosphere@pleione@@QEAAXM@Z (RVA 0xB52F4). The whole function is 9 bytes:
    //   mov rax,[rcx]                 ; rax = *(CAtmosphere*)this
    //   movss dword ptr [rax+18h],xmm1 ; sky time field (was +0C in 606.1)
    //   ret
    // The pattern is unique in Renderer2.dll (SetTerrainBaseFactor right after it stores [rax+20h]).
    static constexpr auto setSkyTimePattern = "48 8B 01 F3 0F 11 48 18 C3";
    static constexpr uintptr_t skyTimeOffset = 0x18; // CAtmosphere sky time (fraction of a day: 0.0 = 0:00, 0.5 = 12:00)

    // Float bit patterns, compared as unsigned integers (which orders positive floats correctly):
    // 1/6 = 4:00, 3/4 = 18:00, and just under 2.0 = the end of a day (midnight), as AstralWorld had it.
    static constexpr uint32_t kDayStartBits{ 0x3E2AAAAD };
    static constexpr uint32_t kDayEndBits{ 0x3F400000 };
    static constexpr uint32_t kNightBits{ 0x3FFFFFFF };

    static DisableNighttime* g_mod{ nullptr };
    static unique_ptr<FunctionHook> g_setSkyTimeHook;

    DisableNighttime::DisableNighttime()
        : PatchMod{ "Sky Time", "Keeps the sky looking like daytime or nighttime, whatever the time in game." },
        m_choice{ GAME_DEFAULT }
    {
        g_mod = this;

        auto address = scan("Renderer2.dll", setSkyTimePattern);

        if (address) {
            log("[SkyTime] Found SetSkyTime at %p", (void*)*address);

            g_setSkyTimeHook = make_unique<FunctionHook>(*address, (uintptr_t)&DisableNighttime::hookedSetSkyTime);

            if (!g_setSkyTimeHook->isValid()) {
                log("[SkyTime] Failed to hook SetSkyTime at %p", (void*)*address);
                g_setSkyTimeHook.reset();
                m_hasFailingPatch = true;
            }
        }
        else {
            log("[SkyTime] Failed to find SetSkyTime.");
            m_hasFailingPatch = true;
        }
    }

    DisableNighttime::~DisableNighttime() {
        if (g_mod == this) {
            g_mod = nullptr;
        }
    }

    // x64 __fastcall: this = rcx, time (float) = xmm1. Calls the game's own SetSkyTime with the
    // adjusted time, so it does the store itself.
    void DisableNighttime::hookedSetSkyTime(void* self, float time) {
        auto orig = (void(*)(void*, float))(g_setSkyTimeHook != nullptr ? g_setSkyTimeHook->getOriginal() : 0);

        if (orig == nullptr) {
            return;
        }

        auto choice = g_mod != nullptr ? g_mod->m_choice : GAME_DEFAULT;

        if (choice == ALWAYS_DAY || choice == ALWAYS_NIGHT) {
            uint32_t bits{};

            memcpy(&bits, &time, sizeof(bits));

            if (choice == ALWAYS_DAY) {
                if (bits < kDayStartBits) {
                    bits = kDayStartBits;
                }
                else if (bits > kDayEndBits) {
                    bits = kDayEndBits;
                }
            }
            else {
                bits = kNightBits;
            }

            memcpy(&time, &bits, sizeof(time));
        }

        orig(self, time);
    }

    void DisableNighttime::onPatchUI() {
        if (m_hasFailingPatch || g_setSkyTimeHook == nullptr) {
            return;
        }

        ImGui::SetNextItemWidth(ImGui::GetFontSize() * 9.0f);

        if (ImGui::Combo("Sky Time", &m_choice, g_choiceNames, CHOICE_COUNT)) {
            apply();
        }

        if (ImGui::IsItemHovered()) {
            ImGui::SetTooltip("Always day keeps the sky looking like daytime between 18:00 and 4:00.\n"
                "Always night keeps it looking like midnight all day.");
        }
    }

    void DisableNighttime::onConfigLoad(const Config& cfg) {
        // Disable Nighttime's setting, from before it had the nighttime choice, is Always day.
        auto wasDisableNighttime = cfg.get<bool>("DisableNighttime.Enabled").value_or(false);
        m_choice = cfg.get<int>("SkyTime.Choice").value_or(wasDisableNighttime ? ALWAYS_DAY : GAME_DEFAULT);

        if (m_choice < GAME_DEFAULT || m_choice >= CHOICE_COUNT) {
            m_choice = GAME_DEFAULT;
        }

        apply();
    }

    void DisableNighttime::onConfigSave(Config& cfg) {
        cfg.set<int>("SkyTime.Choice", m_choice);
    }

    void DisableNighttime::apply() {
        if (g_setSkyTimeHook == nullptr || g_mod == nullptr) {
            return;
        }

        // The hook stays installed: m_choice selects what hookedSetSkyTime does (GAME_DEFAULT stores
        // the game's own time).
        log("[SkyTime] %s", g_choiceNames[m_choice]);
    }
}

#include "CookingMod.hpp"
#include "Kanan.hpp"
#include <Scan.hpp>
#include <Utility.hpp>
#include <imgui.h>
#include <vector>
#include <windows.h>
#include <TlHelp32.h>
#include <Utility.hpp>
#include <iostream>
#include <memory>

#include "Log.hpp"

using namespace std;

namespace kanan {
    //our cooking vaules we will set
    int cookingOne = 0;
    int cookingTwo = 0;
    int cookingThree = 0;

    // just a temp vector for the imgui ui
    int cookingTemp[3] = { 0, 0, 0 };

    // 700.2 x64: the cooking window's AddGauge in Pleione.dll (old 606.1: FUN_63a7d099, gauge at
    // +0x174; the old "client.exe 0F 83 ..." pattern was for the official x86 client and never
    // matched MabiPro). Now FUN_180422c60 (0x180422C60, 200 bytes, unique entry pattern):
    //   void FUN_180422c60(CCookingView* this, ulonglong slot, int delta)
    //   ...
    //   180422CAB: 89 D0                  mov eax,edx
    //   180422CAD: 01 8C 86 00 02 00 00   add dword ptr [rsi+rax*4+200h],ecx   ; delta
    // The gauge ints are [this+0x200], [this+0x204], [this+0x208] (percent * 10000, cap 0xF4240).
    // The whole function is hooked at its entry (the add's first instruction is the 2-byte mov eax,
    // edx, too short to patch, and x64 has no inline asm trampolines); when enabled the hook writes
    // the three gauges and returns without calling the original add.
    static constexpr auto addGaugePattern =
        "55 56 57 48 83 EC 30 48 8D 6C 24 30 48 C7 45 F8 FE FF FF FF 8B 81 04 02 00 00";
    static constexpr uintptr_t cookingGaugeOffset = 0x200; // int[3]: slots 0, 1, 2

    static CookingMod* g_mod{ nullptr };
    static unique_ptr<FunctionHook> g_addGaugeHook;

    //find the addresses we need for patching
    CookingMod::CookingMod() {
        g_mod = this;

        auto cookingAddress = scan("Pleione.dll", addGaugePattern);

        if (!cookingAddress) {
            log("unable to find cooking address");
            return;
        }

        log("found cooking address base @ %p", (void*)*cookingAddress);

        g_addGaugeHook = make_unique<FunctionHook>(*cookingAddress, (uintptr_t)&CookingMod::hookedAddGauge);

        if (!g_addGaugeHook->isValid()) {
            log("unable to hook cooking address @ %p", (void*)*cookingAddress);
            g_addGaugeHook.reset();
        }
    }

    CookingMod::~CookingMod() {
        if (g_mod == this) {
            g_mod = nullptr;
        }
    }

    // x64 __fastcall: this = rcx (CCookingView*), slot = rdx, delta = r8d.
    void CookingMod::hookedAddGauge(void* self, uint64_t slot, int delta) {
        auto orig = (void(*)(void*, uint64_t, int))(g_addGaugeHook != nullptr ? g_addGaugeHook->getOriginal() : 0);

        if (orig == nullptr) {
            return;
        }

        if (g_mod != nullptr && g_mod->m_is_enabled) {
            auto gauge = reinterpret_cast<int*>(reinterpret_cast<char*>(self) + cookingGaugeOffset);

            gauge[0] = cookingOne;
            gauge[1] = cookingTwo;
            gauge[2] = cookingThree;

            // The old x86 hook (replacing `add [edi+eax*4+1ACh], esi`) also continued into the game's
            // gauge-full check (cooking_gaugefull.wav + "AMOUNT" label); that check is not run here,
            // the gauges are simply set.
            return;
        }

        orig(self, slot, delta);
    }

    //imgui ui stuff
    void CookingMod::onUI() {
        if (ImGui::CollapsingHeader("Cooking mod"))
        {
            if (ImGui::Checkbox("Cooking mod", &m_is_enabled)) {
                CookingMod::applycook(m_is_enabled);
            }
            if (m_is_enabled) {

                ImGui::TextWrapped("Cooking %");
                ImGui::InputInt3("", (int*)&cookingTemp);
                CookingMod::cookingMath(cookingTemp);
            }
        }
    }

    //assign the vaules to the correct places
    void CookingMod::cookingMath(int cookingTemp[3]) {
        // Percent * 10000 (the gauge is shown as value / 1000000 = percent / 100).
        auto clamp = [](int percent) {
            if (percent < 0) {
                return 0;
            }
            if (percent > 100) {
                return 100;
            }
            return percent;
        };

        cookingOne = clamp(cookingTemp[0]) * 10000;
        cookingTwo = clamp(cookingTemp[1]) * 10000;
        cookingThree = clamp(cookingTemp[2]) * 10000;
    }
    //apply or remove our patch
    void CookingMod::applycook(bool m_cooking_is_enabled) {
        m_is_enabled = m_cooking_is_enabled;

        if (g_addGaugeHook == nullptr) {
            return;
        }

        // The hook stays installed; m_is_enabled decides whether hookedAddGauge sets the gauges.
        if (m_is_enabled) {
            log("Cooking applying patch");
        }
        else {
            log("Cooking removing patch");
        }
    }

    //config stuff
    void CookingMod::onConfigLoad(const Config& cfg) {
        m_is_enabled = cfg.get<bool>("Cooking.Enabled").value_or(false);
        if (m_is_enabled) {
            CookingMod::applycook(m_is_enabled);
        }
    }

    void CookingMod::onConfigSave(Config& cfg) {
        cfg.set<bool>("Cooking.Enabled", m_is_enabled);
    }
}

#pragma once
#include <cstdint>
#include <vector>
#include <windows.h>
#include <TlHelp32.h>
#include "Mod.hpp"
namespace kanan {
	// Cooking mod: sets the three cooking gauge percentages shown in the cooking window.
	// 700.2 (x64): the cooking window's AddGauge (Pleione.dll FUN_180422c60, gauge ints at
	// [this+0x200], [this+0x204], [this+0x208], percent * 10000) is hooked once at its entry with a
	// FunctionHook; when enabled the hook writes the three values instead of adding the delta.
	class CookingMod :
		public Mod
	{
	public:
		CookingMod();
		~CookingMod();
		void applycook(bool m_cooking_is_enabled);

		void onUI() override;

		void cookingMath(int cookingTemp[3]);


		void onConfigLoad(const Config& cfg) override;
		void onConfigSave(Config& cfg) override;

		//void onKeyUp(DWORD key);

		//void onKeyDown(DWORD key);

	private:
		bool m_is_enabled{};

		// Hooked CCookingView::AddGauge (700.2 x64, Pleione.dll 0x180422C60):
		// this = rcx, slot = rdx, delta = r8d.
		static void hookedAddGauge(void* self, uint64_t slot, int delta);
	};
}

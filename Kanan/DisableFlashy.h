#pragma once

#include <cstdint>

#include "PatchMod.hpp"

namespace kanan {
	// Disable flashy effects on inventory and ground items by showing the non-flashy varient
	class DisableFlashy : public PatchMod {
	public:
		DisableFlashy();
		~DisableFlashy();

		void onPatchUI() override;

		void onConfigLoad(const Config& cfg) override;
		void onConfigSave(Config& cfg) override;

	private:
		bool m_choice;

		// Hooked core::IItem::GetColor(unsigned long) (700.2 x64): this = rcx, index = edx.
		static uint32_t hookedGetColor(void* self, uint32_t index);

		void apply();
	};
}

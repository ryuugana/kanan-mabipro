#include <Scan.hpp>
#include <FunctionHook.hpp>

#include <memory>

#include "Log.hpp"
#include <imgui.h>
#include "AutoMute.hpp"
#include "Kanan.hpp"

namespace kanan {
	namespace {
		// 700.2 x64 (EXL.dll): esl::CMSS::Mute(this, bool mute) — ?Mute@CMSS@esl@@QEAA_N_N@Z @ 0x180008466.
		// bool flag moved: ready byte +0x08 (was +0x04), muted byte +0x0A (was +0x06).
		using MuteFn = bool(__fastcall*)(LPVOID cmss, bool mute);
		// esl::CMSS::Process(this) — ?Process@CMSS@esl@@QEAAXXZ @ 0x180008568.
		using ProcessFn = void(__fastcall*)(LPVOID cmss);

		MuteFn g_mute{ nullptr };
		std::unique_ptr<FunctionHook> g_processHook{};

		void __fastcall hookedCMSSProcess(LPVOID cmss) {
			if (g_mute != nullptr) {
				const bool inBackground = g_kanan->getWindow() != GetForegroundWindow();
				g_mute(cmss, inBackground);
			}

			if (g_processHook != nullptr) {
				auto orig = (ProcessFn)g_processHook->getOriginal();

				if (orig != nullptr) {
					orig(cmss);
				}
			}
		}
	}

	AutoMute::AutoMute()
		: m_choice{ false }
	{
		// esl::CMSS::Process(CMSS *this) — 700.2 x64 prologue:
		//   push rsi / sub rsp,20 / cmp byte ptr [rcx+8],1 / jne / mov rsi,rcx / mov rcx,[rcx+0x48]
		address = scan("EXL.dll", "56 48 83 EC 20 80 79 08 01 75 ? 48 89 CE 48 8B 49 48");

		if (address) {
			log("[AutoMute] Got CMSS::Process %p", (void*)*address);
		}
		else {
			log("[AutoMute] Failed to find CMSS::Process address.");
		}

		// esl::CMSS::Mute(CMSS *this, bool mute) — 700.2 x64 prologue:
		//   push rsi / push rdi / push rbx / sub rsp,20 / mov bl,[rcx+8] / cmp bl,1 / jne / mov esi,edx / mov rdi,rcx
		auto muteAddress = scan("EXL.dll", "56 57 53 48 83 EC 20 8A 59 08 80 FB 01 75 ? 89 D6 48 89 CF");

		if (muteAddress) {
			log("[AutoMute] Got CMSS::Mute %p", (void*)*muteAddress);
			g_mute = (MuteFn)*muteAddress;
		}
		else {
			log("[AutoMute] Failed to find CMSS::Mute address.");
		}
	}

	//-----------------------------------------------------------------------------
	// Hook functions

	void AutoMute::apply() {
		if (!address) {
			return;
		}

		if (m_choice) {
			if (!g_processHook) {
				auto hook = std::make_unique<FunctionHook>(*address, (uintptr_t)&hookedCMSSProcess);

				if (hook->isValid()) {
					g_processHook = std::move(hook);
				}
				else {
					log("[AutoMute] Failed to hook CMSS::Process.");
				}
			}
		}
		else {
			g_processHook.reset();
		}
	}

	//-----------------------------------------------------------------------------
	// UI Functions

	void AutoMute::onPatchUI() {
		if (!address) {
			return;
		}

		if (ImGui::Checkbox("Mute Mabinogi in Background", &m_choice)) {
			apply();
		}
		if (ImGui::IsItemHovered()) {
			ImGui::SetTooltip("Automatically mutes Mabinogi when tabbed out\nConvenient for multitasking");
		}
	}

	void AutoMute::onConfigLoad(const Config& cfg) {
		m_choice = cfg.get<bool>("AutoMute.Enabled").value_or(false);

		if (m_choice) {
			apply();
		}
	}

	void AutoMute::onConfigSave(Config& cfg) {
		cfg.set<bool>("AutoMute.Enabled", m_choice);
	}
}

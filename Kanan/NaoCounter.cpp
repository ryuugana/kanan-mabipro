#include "NaoCounter.hpp"
#include "MenuLocalization.hpp"
#include "MabiPacket.h"
#include "imgui.h"
#include "Log.hpp"

namespace kanan {
	NaoCounter::NaoCounter()
	{
		m_hasSend = false;
		m_hasRecv = true;
		m_count = 0;
		m_isEnabled = false;
		m_op.push_back(0x909A); // Login Nao
		m_op.push_back(0x526d); // Update Nao
	}

	void NaoCounter::drawWindow() {
		ImGui::SetNextWindowSize(ImVec2{ ImGui::GetFontSize() * 8.0f, ImGui::GetFontSize() * 1.7f + 5.0f }, ImGuiCond_Appearing);

		if (!ImGui::Begin("NaoCounter", &m_isEnabled, ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoFocusOnAppearing | ImGuiWindowFlags_NoScrollbar)) {
			ImGui::End();
			return;
		}
		ImGui::Text("Nao's Support: %d", m_count);
		ImGui::End();
	}

	void NaoCounter::onPatchUI() {
		drawModToggleCheckbox("Nao Counter", m_isEnabled);
	}

	bool NaoCounter::onWindow() {
		if (m_isEnabled) {
			drawWindow();
		}

		return m_isEnabled;
	}

	void NaoCounter::onConfigLoad(const Config& cfg) {
		m_isEnabled = cfg.get<bool>("NaoCounter.Enabled").value_or(false);
	}

	void NaoCounter::onConfigSave(Config& cfg) {
		cfg.set<bool>("NaoCounter.Enabled", m_isEnabled);
	}

	void NaoCounter::onRecv(MabiMessage mabiMessage) {
		CMabiPacket recvPacket;
		recvPacket.SetSource(mabiMessage.buffer, mabiMessage.size);
		if (recvPacket.GetOP() == 0x909A)
		{
			if (recvPacket.GetReciverId() < 0x10010000000000)
			{
				// Retrieve Nao Count
				m_count = m_maxNao - recvPacket.GetElement(1)->byte8;
			}
		}
		else
		{
			if (recvPacket.GetReciverId() == 0x3000000000000000)
			{
				string message = recvPacket.GetElement(1)->str;
				if (message.find("Eweca has set.") != std::string::npos)
				{
					if (m_count < m_maxNao)
					{
						m_count++;
					}
				}
			}
		}
	}
}
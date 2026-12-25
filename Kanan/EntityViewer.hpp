#pragma once

#include <chrono>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "IEntity.hpp"
#include "EntityWindow.hpp"
#include "Mod.hpp"

namespace kanan {
	// Shows nearby characters and props. The data is read straight out of the game's own
	// objects instead of the network packets: characters come from pleione::CFactory's
	// id -> CCharacter map and props from the current region's area prop trees.
	class EntityViewer : public Mod {
	public:
		EntityViewer();

		std::string getName() override { return "Entity Viewer"; }

		void onUI() override;

		bool onWindow() override;

		void onFrame() override;

		void onConfigLoad(const Config& cfg) override;
		void onConfigSave(Config& cfg) override;

	private:
		void refresh();

		bool            m_isEnabled;
		bool            m_window;
		bool            m_kananClosed;

		EntityWindow eWindow;
		std::vector<std::shared_ptr<IEntity>> entities;
		std::mutex entitiesMutex;

		uint64_t m_lastRefresh;
		int      m_loggedCharacters;
		int      m_loggedProps;
	};
}

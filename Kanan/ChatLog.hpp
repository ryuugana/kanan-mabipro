#pragma once

#include <cstdarg>
#include <cstdint>
#include <fstream>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

#include <imgui.h>
#include <Windows.h>

#include <FunctionHook.hpp>
#include <Patch.hpp>

#include "MessageMod.hpp"


namespace kanan {
	class ChatLog : public MessageMod {
	public:
		ChatLog();
		~ChatLog();

		std::string getName() override { return "Chat Mods"; }

		void onUI() override;

		bool onWindow() override;

		void onConfigLoad(const Config& cfg) override;
		void onConfigSave(Config& cfg) override;

		void onRecv(MabiMessage mabiMessage) override;

		// For the chat window hook: the time to put in front of a line, or "" when Add Time to Chat is off.
		std::wstring timePrefix();

		// The chat channels the log window splits its tabs by: the game's own chat channel enum
		// (0..6), with the pseudo-name tags the general channel carries split out.
		enum ChatKind : uint8_t {
			kindGeneral = 0,
			kindParty,
			kindWhisper,
			kindGuild,
			kindTrade,
			kindGlobal,
			kindSystem,
			kindCount
		};

		struct ChatLine {
			std::string text;
			ChatKind kind;
		};

		// Called from the chat-window hook for every line the game adds to its chat window.
		void onGameChatLine(const void* name, const void* message, unsigned long type);
	private:
		void hookLogWindow();

		void startLogging();
		void pruneOldLogs(const std::string& folder, tm tstruct);
		void deleteOldLogs(std::string path, std::string fileName, tm tstruct);

		void addChatLog(const std::string& msg, ChatKind kind);
		bool isBlacklisted(const std::string& line) const;
		std::string accountFolderName();
		void drawChatLog();
		void drawChatLogTab(const char* label, int kind);

		std::string ChatLog::getTime();

		bool m_fileLogEnabled;
		bool m_startedLogging;
		bool m_isChatLog;
		bool m_isOpen;
		bool m_isTime;
		bool m_is24hour;
		bool m_isAuctionEnabled;
		bool m_isFieldBossEnabled;
		bool m_isFieldBNotifyEnabled;
		bool m_scrollToBottom;
		bool m_autoScroll;
		int m_daysToKeepLogs;

        ImGuiTextFilter m_filter;

        std::vector<ChatLine> m_logs;

		// The text colour of each chat kind in the Show Chat Log window (ImU32, RGBA).
		uint32_t m_kindColors[kindCount];

		// Whether each chat kind shows up in the All tab of the Show Chat Log window.
		bool m_allKinds[kindCount];

		// Lines that contain any of these (case-insensitive) are left out of the external chat log.
		std::vector<std::string> m_blacklist;
		char m_blacklistInput[128]{};
		std::ofstream m_file;

		// When the last line was clicked (ImGui::GetTime seconds): shows the "Copied!" notice.
		float m_copiedAt;

		// Add Time to Chat: in front of the name, where the chat window builds a line (see
		// hookLineText); or, if that code isn't found, in front of the message, through the game's
		// "add a line to the chat window" (pleione::CInterfaceMgr).
		Patch m_linePatch;
		std::unique_ptr<FunctionHook> m_chatLineHook;

		// The chat log window (the one that can be opened and expanded) and the chat's history
		// (which that window is filled from when it opens) get the line's name as it came, not the
		// line text the patch above puts the time in; these give them the name with the time.
		std::unique_ptr<FunctionHook> m_logLineHook;
		std::unique_ptr<FunctionHook> m_historyLineHook;
	};
}

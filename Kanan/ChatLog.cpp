#include "ChatLog.hpp"

#include <algorithm>
#include <cctype>
#include <sstream>
#include <ctime>
#include <cwchar>
#include <intrin.h>
#include <String.hpp>

#include <Scan.hpp>

#include "dirent.h"
#include "imgui.h"
#include "MabiPacket.h"
#include "Log.hpp"
#include "Kanan.hpp"

namespace kanan {
	// Add Time to Chat puts the time in front of each line as the game adds it to the chat window,
	// instead of changing chat packets, so the game's own handling of the messages (speech bubbles,
	// name colors) sees them unchanged. The function is pleione::CInterfaceMgr's "add a line to the
	// chat window" (the one UserCommands prints with); every kind of chat line goes through it.
	// 700.2 x64: Pleione 0x18049c16a (FUN_18049c16a, 307 bytes). No `edx` filler argument on x64.
	using ChatLineFn = void(__fastcall*)(void* interfaceMgr, const void* name, const void* message,
		unsigned long unknown1, unsigned long type, const void* extra, unsigned long unknown2);
	using StringCtorFn = void* (__fastcall*)(void* str, const wchar_t* text);
	using StringDtorFn = void (__fastcall*)(void* str);
	using StringContentFn = const wchar_t*(__fastcall*)(const void* str);

	static ChatLog* g_chatLog{ nullptr };
	static bool g_lineTextPatched{ false };
	static ChatLineFn g_originalChatLine{ nullptr };
	static StringCtorFn g_stringCtor{ nullptr };
	static StringDtorFn g_stringDtor{ nullptr };
	static StringContentFn g_stringContent{ nullptr };

	// In front of the name: the chat window's add-line helper (Pleione 0x180456c62) first builds
	// the name part of a line in a stack string (the chat type's tag, if any, then the name):
	//   180457023  lea rcx, [rbp+0x50]        ; name-part esl::CStringT local
	//   18045702a  call qword ptr [rip+..]    ; CStringT::operator= (IAT slot)
	//   180457030  mov r14d, [rbp+0xD0]       ; colour argument
	//   180457037  test r14d, r14d
	//   18045703a  jne 0x18045704e            ; colour given
	//   180457046  call <colour lookup from name>
	// On x86 the mod patched the cmp/jne to prefix the stack string. On x64 there is no naked asm
	// available, so instead the CStringT::operator= IAT slot is temporarily swapped for a hook
	// that only rewrites the call made from 0x180457030 (return address), putting the time in
	// front of the built name while the colour lookup still sees the raw name argument.
	using StringAssignFn = void* (__fastcall*)(void* str, const wchar_t* text);
	using LineAssignFn = void* (__fastcall*)(void* str, const void* rhs);

	static StringAssignFn g_stringAssign{ nullptr };
	static LineAssignFn g_originalLineAssign{ nullptr };
	static void** g_lineAssignSlot{ nullptr };
	static uintptr_t g_lineAssignReturn{ 0 };
	// General chat (no channel tag) doesn't append the name to a built prefix - it assigns it,
	// through another operator=(const CString&) slot at another call in the same helper
	// (701.1 Pleione 0x180459868). The hook above only sees the tagged branch's append call, so
	// general chat lines never got the time until this one was hooked too.
	static LineAssignFn g_originalLineAssignGeneral{ nullptr };
	static void** g_lineAssignSlotGeneral{ nullptr };
	static uintptr_t g_lineAssignReturnGeneral{ 0 };

	// The line being added: its name as it came and its text, and that name with the time in
	// front, for the chat log window and the chat's history (see hookedLogLine).
	static const void* g_liveName{ nullptr };
	static std::wstring g_liveNameText{};
	static std::wstring g_liveTimedName{};

	// NB: each slot is shared by every CString call in the game (it is an import slot), so each
	// hook must fall back to its own slot's original. A single hook that fell back to the wrong
	// original turned every CString assignment in the client into an append (garbled, repeated
	// text everywhere - login fields, button labels).
	static void* __fastcall hookedLineAssign(void* str, const void* rhs) {
		if ((uintptr_t)_ReturnAddress() == g_lineAssignReturn && g_chatLog != nullptr &&
			g_stringAssign != nullptr && g_stringContent != nullptr) {
			g_liveName = nullptr;

			auto prefix = g_chatLog->timePrefix();
			auto text = rhs != nullptr ? g_stringContent(rhs) : nullptr;

			if (!prefix.empty() && text != nullptr) {
				// The tagged path has already built the channel prefix (e.g. "[GLOBAL] ") in str and
				// the original call appends the name to it. Keep what was built, add the time.
				std::wstring timed = prefix + std::wstring{ g_stringContent(str) } + text;

				g_stringAssign(str, timed.c_str());

				g_liveName = rhs;
				g_liveNameText = text;
				g_liveTimedName = timed;
				return str;
			}
		}

		return g_originalLineAssign != nullptr ? g_originalLineAssign(str, rhs) : str;
	}

	// General chat (no channel tag): the helper just assigns the name there, through the game's
	// operator=(const CString&) slot. Same job for the time, plain name only.
	static void* __fastcall hookedLineAssignGeneral(void* str, const void* rhs) {
		if ((uintptr_t)_ReturnAddress() == g_lineAssignReturnGeneral && g_chatLog != nullptr &&
			g_stringAssign != nullptr && g_stringContent != nullptr) {
			g_liveName = nullptr;

			auto prefix = g_chatLog->timePrefix();
			auto text = rhs != nullptr ? g_stringContent(rhs) : nullptr;

			if (!prefix.empty() && text != nullptr) {
				std::wstring timed = prefix + text;

				g_stringAssign(str, timed.c_str());

				g_liveName = rhs;
				g_liveNameText = text;
				g_liveTimedName = timed;
				return str;
			}
		}

		return g_originalLineAssignGeneral != nullptr ? g_originalLineAssignGeneral(str, rhs) : str;
	}

	// After it builds the line for the chat at the bottom of the screen, the add-line function gives
	// the name as it came to the chat log window (CChatLogView) and to the chat's history. The
	// colour is already worked out, so these never look it up from the name. When it's the line
	// being added, they get the name with the time; lines filled in from the history already have it.
	// 700.2 x64: logLine = Pleione 0x180498de8 (7 args), historyLine = Pleione 0x180418686 (5 args).
	using LogLineFn = void(__fastcall*)(void* view, const void* name, const void* message, const void* extra,
		unsigned long color, unsigned long tab, unsigned long flag);
	using HistoryLineFn = void(__fastcall*)(void* view, const void* name, const void* message,
		unsigned long color, unsigned long flag);

	static LogLineFn g_originalLogLine{ nullptr };
	static HistoryLineFn g_originalHistoryLine{ nullptr };

	// Makes str the line's name with the time when name is the name of the line being added.
	static bool makeTimedName(const void* name, uintptr_t* str) {
		if (name == nullptr || name != g_liveName) {
			return false;
		}

		auto text = g_stringContent(name);

		if (text == nullptr || g_liveNameText != text) {
			return false;
		}

		g_stringCtor(str, g_liveTimedName.c_str());
		return true;
	}

	static void __fastcall hookedLogLine(void* view, const void* name, const void* message, const void* extra,
		unsigned long color, unsigned long tab, unsigned long flag) {
		uintptr_t str[4]{};     // an esl::CStringT is a single pointer

		if (!makeTimedName(name, str)) {
			g_originalLogLine(view, name, message, extra, color, tab, flag);
			return;
		}

		g_originalLogLine(view, str, message, extra, color, tab, flag);
		g_stringDtor(str);
	}

	// 700.2 x64 historyLine (Pleione 0x180418686) takes the per-tab view directly and no longer
	// takes the `extra` / `tab` arguments the x86 version had: (view, name, message, color, flag).
	static void __fastcall hookedHistoryLine(void* view, const void* name, const void* message,
		unsigned long color, unsigned long flag) {
		uintptr_t str[4]{};

		if (!makeTimedName(name, str)) {
			g_originalHistoryLine(view, name, message, color, flag);
			return;
		}

		g_originalHistoryLine(view, str, message, color, flag);
		g_stringDtor(str);
	}

	static void __fastcall hookedChatLine(void* interfaceMgr, const void* name, const void* message,
		unsigned long unknown1, unsigned long type, const void* extra, unsigned long unknown2) {
		if (g_chatLog != nullptr) {
			g_chatLog->onGameChatLine(name, message, type);
		}

		// With the line text patch in place the time is already in front of the name (hookedLineAssign);
		// only when that patch could not be installed does it go in front of the message instead.
		auto prefix = g_chatLog != nullptr && !g_lineTextPatched ? g_chatLog->timePrefix() : std::wstring{};
		auto text = prefix.empty() || message == nullptr ? nullptr : g_stringContent(message);

		if (text == nullptr || text[0] == L'\0') {
			g_originalChatLine(interfaceMgr, name, message, unknown1, type, extra, unknown2);
			return;
		}

		auto timed = prefix + text;
		uintptr_t str[4]{};     // an esl::CStringT is a single pointer
		g_stringCtor(str, timed.c_str());
		g_originalChatLine(interfaceMgr, name, str, unknown1, type, extra, unknown2);
		g_stringDtor(str);
	}

	// The chat channel the game's chat-line hook reports (pleione's chat_channel enum 0..6), with
	// the pseudo-name tags the general channel carries split out into categories.
	static ChatLog::ChatKind classifyChatLine(const std::wstring& name, unsigned long type) {
		switch (type) {
		case 0:
			if (!name.empty() && name[0] == L'<') {
				if (name == L"<PARTY>") {
					return ChatLog::kindParty;
				}
				if (name == L"<PERSONALSHOP>") {
					return ChatLog::kindTrade;
				}
				if (name == L"<ALL_CHANNELS>" || name == L"<CHANNEL>") {
					return ChatLog::kindGlobal;
				}
				return ChatLog::kindSystem;     // <SYSTEM>, <SKILL>, any other tag
			}
			return ChatLog::kindGeneral;
		case 1: return ChatLog::kindGlobal;
		case 2: return ChatLog::kindParty;
		case 3: return ChatLog::kindWhisper;
		case 4: return ChatLog::kindGuild;
		case 5: return ChatLog::kindTrade;
		case 6: return ChatLog::kindSystem;
		default: return ChatLog::kindGeneral;
		}
	}

	// The tag in front of a log line for channels that don't carry one as their name.
	static const char* chatTagFor(ChatLog::ChatKind kind) {
		switch (kind) {
		case ChatLog::kindParty: return "<PARTY>";
		case ChatLog::kindWhisper: return "<WHISPER>";
		case ChatLog::kindGuild: return "<GUILD>";
		case ChatLog::kindTrade: return "<TRADE>";
		case ChatLog::kindGlobal: return "<GLOBAL>";
		default: return "";
		}
	}

	static const char* chatTabName(ChatLog::ChatKind kind) {
		switch (kind) {
		case ChatLog::kindGeneral: return "General";
		case ChatLog::kindParty: return "Party";
		case ChatLog::kindWhisper: return "Whisper";
		case ChatLog::kindGuild: return "Guild";
		case ChatLog::kindTrade: return "Trade";
		case ChatLog::kindGlobal: return "Global";
		case ChatLog::kindSystem: return "System";
		default: return "?";
		}
	}

	// Light enough to read on the dark Kanan window; general chat is plain white.
	static const uint32_t kDefaultKindColors[ChatLog::kindCount] = {
		IM_COL32(255, 255, 255, 255),  // General
		IM_COL32(140, 200, 255, 255),  // Party
		IM_COL32(255, 235, 140, 255),  // Whisper
		IM_COL32(150, 235, 150, 255),  // Guild
		IM_COL32(255, 200, 130, 255),  // Trade
		IM_COL32(220, 170, 255, 255),  // Global
		IM_COL32(255, 170, 170, 255),  // System
	};

	static const char* const kKindColorKeys[ChatLog::kindCount] = {
		"ChatLog.Color.General",
		"ChatLog.Color.Party",
		"ChatLog.Color.Whisper",
		"ChatLog.Color.Guild",
		"ChatLog.Color.Trade",
		"ChatLog.Color.Global",
		"ChatLog.Color.System",
	};

	// The order the chat log tabs (and the colour list) are shown in: Global sits right after
	// General instead of after Trade.
	static const ChatLog::ChatKind kTabOrder[ChatLog::kindCount] = {
		ChatLog::kindGeneral,
		ChatLog::kindGlobal,
		ChatLog::kindParty,
		ChatLog::kindWhisper,
		ChatLog::kindGuild,
		ChatLog::kindTrade,
		ChatLog::kindSystem,
	};

	// Whether each kind shows up in the All tab.
	static const char* const kAllTabKeys[ChatLog::kindCount] = {
		"ChatLog.All.General",
		"ChatLog.All.Party",
		"ChatLog.All.Whisper",
		"ChatLog.All.Guild",
		"ChatLog.All.Trade",
		"ChatLog.All.Global",
		"ChatLog.All.System",
	};

	static int rgbFromColor(uint32_t col) {
		return (int)((col & 0xFF) << 16 | ((col >> 8) & 0xFF) << 8 | ((col >> 16) & 0xFF));
	}


	ChatLog::ChatLog()
		: m_fileLogEnabled{ false },
		m_startedLogging{ false },
		m_logs{},
		m_filter{},
		m_copiedAt{ -1000.0f },
		m_scrollToBottom{ false },
		m_autoScroll{ true },
		m_isChatLog{ false },
		m_isOpen{ false },
		m_isTime{ false },
		m_is24hour {false},
		m_isAuctionEnabled {false},
	    m_isFieldBossEnabled{ false },
	    m_isFieldBNotifyEnabled{ false },
		m_file{}
	{
		for (int i = 0; i < kindCount; ++i) {
			m_kindColors[i] = kDefaultKindColors[i];
			m_allKinds[i] = true;
		}

		m_hasSend = false;
		m_hasRecv = true;
		// Only the scrolling messages (auction / field boss) still come from packets; the chat
		// log takes its lines from the game's chat window instead (hookedChatLine).
		m_op.push_back(21101);

		g_chatLog = this;

		auto esl = GetModuleHandleA("ESL.dll");

		if (esl != nullptr) {
			g_stringCtor = (StringCtorFn)GetProcAddress(esl, "??0?$CStringT@_WVunicode_string_trait@esl@@Vunicode_string_implement@2@@esl@@QEAA@PEB_W@Z");
			g_stringDtor = (StringDtorFn)GetProcAddress(esl, "??1?$CStringT@_WVunicode_string_trait@esl@@Vunicode_string_implement@2@@esl@@QEAA@XZ");
			g_stringContent = (StringContentFn)GetProcAddress(esl, "?GetSafeContent@?$CStringT@_WVunicode_string_trait@esl@@Vunicode_string_implement@2@@esl@@QEBAPEB_WXZ");
			g_stringAssign = (StringAssignFn)GetProcAddress(esl, "??4?$CStringT@_WVunicode_string_trait@esl@@Vunicode_string_implement@2@@esl@@QEAAAEAV01@PEB_W@Z");
		}

		// The name part of a line is built in a stack string, then the name's colour is looked up
		// from the name itself when the caller gave none (605.0: inside the chat line's helper, in
		// the add-line function itself on older builds). The stack offsets of the string, the
		// colour argument and the name argument are read from the match, so a re-laid-out frame
		// only needs the pattern to hit:
		//   lea ecx, [ebp-18h] / call [CStringT::operator=] / cmp dword ptr [ebp+14h], 0 / jne +11h /
		//   push dword ptr [ebp+8] / mov ecx, [CWindowMgr instance] / call <colour lookup>
		// 700.2 x64 (Pleione 0x180456c62, the add-line helper): the name-part assign at 0x180457023:
		//   lea rcx,[rbp+0x50] / mov rdx,rbx / call qword ptr [rip+disp] (CStringT::operator=)
		//   mov r14d,[rbp+0xD0] / test r14d,r14d / jne <colour given>
		// instead of patching the cmp/jne (no naked asm on x64), the call's IAT slot is swapped for a
		// hook that prefixes only the call whose return address is 0x180457030.
		auto lineText = scan("Pleione.dll",
			"48 8D 4D 50 48 89 DA FF 15 ? ? ? ? 44 8B B5 D0 00 00 00 45 85 F6 75 ? 48 8B 0D ? ? ? ? 48 89 DA E8");

		if (!lineText) {
			log("[ChatLog] Couldn't find the chat window's line text code; the time goes in front of messages instead");
		}

		if (lineText && g_stringContent != nullptr && g_stringAssign != nullptr) {
			// call qword ptr [rip+disp32] at *lineText+7 (FF 15 xx xx xx xx): the slot address is
			// next-instruction (*lineText+13) + disp, and the call returns to *lineText+13.
			const auto callSite = *lineText + 7;
			const auto disp = *(int32_t*)(*lineText + 9);
			auto slot = reinterpret_cast<void**>(*lineText + 13 + disp);
			DWORD oldProtect{};

			if (VirtualProtect(slot, sizeof(void*), PAGE_EXECUTE_READWRITE, &oldProtect)) {
				g_originalLineAssign = reinterpret_cast<LineAssignFn>(*slot);
				g_lineAssignReturn = *lineText + 13;
				g_lineAssignSlot = slot;
				*slot = reinterpret_cast<void*>(&hookedLineAssign);
				VirtualProtect(slot, sizeof(void*), oldProtect, &oldProtect);

				log("[ChatLog] Hooked the chat window's line text at %p (assign slot %p)", (void*)callSite, (void*)slot);
				m_linePatch.address = callSite;
				g_lineTextPatched = true;

				// General chat: `lea rcx,[rbp+0x50]; mov rdx,rbx; call qword ptr [operator=(const CString&)]`
				// then jmp to the same colour lookup - the same shape in the branch above, for the
				// plain (untagged) name, through its own slot.
				auto generalLineText = scan("Pleione.dll", "48 8D 4D 50 48 89 DA FF 15 ? ? ? ? E9 ? ? ? ?");

				if (generalLineText) {
					const auto generalDisp = *(int32_t*)(*generalLineText + 9);
					auto generalSlot = reinterpret_cast<void**>(*generalLineText + 13 + generalDisp);
					DWORD generalProtect{};

					if (VirtualProtect(generalSlot, sizeof(void*), PAGE_EXECUTE_READWRITE, &generalProtect)) {
						g_originalLineAssignGeneral = reinterpret_cast<LineAssignFn>(*generalSlot);
						g_lineAssignReturnGeneral = *generalLineText + 13;
						g_lineAssignSlotGeneral = generalSlot;
						*generalSlot = reinterpret_cast<void*>(&hookedLineAssignGeneral);
						VirtualProtect(generalSlot, sizeof(void*), generalProtect, &generalProtect);

						log("[ChatLog] Hooked the general chat line text at %p (assign slot %p)", (void*)(*generalLineText + 7), (void*)generalSlot);
					}
				}
				else {
					log("[ChatLog] Couldn't find the general chat line text code; general chat won't get the time");
				}

				hookLogWindow();
			}
			else {
				log("[ChatLog] Couldn't patch the chat window's line text; putting the time in front of messages instead");
			}
		}

		// The chat window function is hooked even when the line text patch is in place: the Kanan
		// chat log gets its lines from it.

		// 700.2 x64 (Pleione 0x18049c16a): entry pattern; if another mod's hook covers the entry,
		// fall back to the body pattern (0x19 past the entry: cmp byte ptr [rcx+0x48],0 / jne ...)
		// and step back to the entry.
		auto chatLine = scan("Pleione.dll",
			"55 41 57 41 56 56 57 53 48 83 EC 58 48 8D 6C 24 50 48 C7 45 00 FE FF FF FF 80 79 48 00 0F 85");

		if (!chatLine) {
			if (auto body = scan("Pleione.dll", "80 79 48 00 0F 85 ? ? ? ? 48 8B 05 ? ? ? ? 80 B8 91 04 00 00 01")) {
				chatLine = *body - 0x19;
			}
		}

		if (g_stringCtor == nullptr || g_stringDtor == nullptr || g_stringContent == nullptr || !chatLine) {
			log("[ChatLog] Failed to find the chat window function; Add Time to Chat won't work");
			return;
		}

		m_chatLineHook = std::make_unique<FunctionHook>(*chatLine, (uintptr_t)&hookedChatLine);

		if (m_chatLineHook->isValid()) {
			g_originalChatLine = (ChatLineFn)m_chatLineHook->getOriginal();
			log("[ChatLog] Hooked the chat window at %p", (void*)*chatLine);
		}
		else {
			log("[ChatLog] Failed to hook the chat window; Add Time to Chat won't work");
			m_chatLineHook.reset();
		}
	}

	ChatLog::~ChatLog() {
		if (g_lineAssignSlot != nullptr && g_originalLineAssign != nullptr) {
			DWORD oldProtect{};
			if (VirtualProtect(g_lineAssignSlot, sizeof(void*), PAGE_EXECUTE_READWRITE, &oldProtect)) {
				*g_lineAssignSlot = reinterpret_cast<void*>(g_originalLineAssign);
				VirtualProtect(g_lineAssignSlot, sizeof(void*), oldProtect, &oldProtect);
			}
			g_lineAssignSlot = nullptr;
			g_originalLineAssign = nullptr;
		}
		if (g_lineAssignSlotGeneral != nullptr && g_originalLineAssignGeneral != nullptr) {
			DWORD oldProtect{};
			if (VirtualProtect(g_lineAssignSlotGeneral, sizeof(void*), PAGE_EXECUTE_READWRITE, &oldProtect)) {
				*g_lineAssignSlotGeneral = reinterpret_cast<void*>(g_originalLineAssignGeneral);
				VirtualProtect(g_lineAssignSlotGeneral, sizeof(void*), oldProtect, &oldProtect);
			}
			g_lineAssignSlotGeneral = nullptr;
			g_originalLineAssignGeneral = nullptr;
		}
		m_linePatch.address = 0;
		g_lineTextPatched = false;
		m_chatLineHook.reset();
		m_logLineHook.reset();
		m_historyLineHook.reset();
		g_chatLog = nullptr;
	}

	// The chat log window's add-line (CChatLogView, 700.2 Pleione 0x180498de8) and the chat's
	// history add-line (700.2 Pleione 0x180418686).
	void ChatLog::hookLogWindow() {
		auto logLine = scan("Pleione.dll",
			"41 56 56 57 55 53 48 83 EC 30 4C 89 CE 4C 89 C7 48 89 D3 49 89 CE 8B AC 24 88 00 00 00 89 E9 E8 ? ? ? ? 84 C0 74 ?");
		auto historyLine = scan("Pleione.dll",
			"55 41 57 41 56 41 55 41 54 56 57 53 48 81 EC A8 01 00 00 48 8D AC 24 80 00 00 00 "
			"48 C7 85 20 01 00 00 FE FF FF FF 44 89 8D 1C 01 00 00");

		if (!logLine || !historyLine || g_stringCtor == nullptr || g_stringDtor == nullptr) {
			log("[ChatLog] Couldn't find the chat log window's lines; it won't show the time");
			return;
		}

		m_logLineHook = std::make_unique<FunctionHook>(*logLine, (uintptr_t)&hookedLogLine);
		m_historyLineHook = std::make_unique<FunctionHook>(*historyLine, (uintptr_t)&hookedHistoryLine);

		if (!m_logLineHook->isValid() || !m_historyLineHook->isValid()) {
			log("[ChatLog] Couldn't hook the chat log window's lines; it won't show the time");
			m_logLineHook.reset();
			m_historyLineHook.reset();
			return;
		}

		g_originalLogLine = (LogLineFn)m_logLineHook->getOriginal();
		g_originalHistoryLine = (HistoryLineFn)m_historyLineHook->getOriginal();
		log("[ChatLog] Hooked the chat log window's lines at %p and %p", (void*)*logLine, (void*)*historyLine);
	}

	std::wstring ChatLog::timePrefix() {
		return m_isTime ? L"[" + widen(getTime()) + L"] " : std::wstring{};
	}

	void ChatLog::onUI() {
		if (ImGui::TreeNode(getName().c_str())) {
			ImGui::BeginDisabled(!m_isEnabled && !m_isTime);
			ImGui::TextWrapped("Uses 24-hour clock instead of 12-hour clock for all related chat mods below. \n");
			ImGui::Checkbox("Use 24 hour clock", &m_is24hour);
			ImGui::EndDisabled();

			ImGui::Dummy(ImVec2{ 5.0f, 5.0f });

			if (ImGui::TreeNode("Add Time to Chat"))
			{
				ImGui::TextWrapped("Puts the time in front of each line in Mabinogi's chat window. Only the chat window "
					"changes: names keep their colors, and speech bubbles show the message as it is.\n");
				ImGui::Checkbox("Add Time to Chat", &m_isTime);
				ImGui::TreePop();
			}

			if (ImGui::TreeNode("External Chat Log"))
			{
				ImGui::TextWrapped("Logs the chat window's lines to a text file and to the Show Chat Log window. \n\n"
					"Logged chat is saved as txt files in the \"Kanan Chat Logs\" folder in your MabiPro folder, in a folder named after your account. \n\n"
					"Show Chat Log is an alternative chat window with a tab for each kind of chat; click a line to copy it.");
				ImGui::Dummy(ImVec2{ 5.0f, 5.0f });
				if (ImGui::Checkbox("Enable Chat Log", &m_isChatLog))
					startLogging();

				ImGui::BeginDisabled(!m_isChatLog);
				ImGui::Checkbox("Show Chat Log", &m_isOpen);
				ImGui::EndDisabled();

				ImGui::Dummy(ImVec2{ 5.0f, 5.0f });
				ImGui::TextUnformatted("Chat Colours");
				ImGui::BeginDisabled(!m_isChatLog);

				for (int i = 0; i < kindCount; ++i) {
					const auto kind = kTabOrder[i];
					float col[3] = {
						(float)(m_kindColors[kind] & 0xFF) / 255.0f,
						(float)((m_kindColors[kind] >> 8) & 0xFF) / 255.0f,
						(float)((m_kindColors[kind] >> 16) & 0xFF) / 255.0f,
					};

					ImGui::PushID(kind);

					if (ImGui::ColorEdit3(chatTabName(kind), col)) {
						m_kindColors[kind] = IM_COL32((int)(col[0] * 255.0f + 0.5f), (int)(col[1] * 255.0f + 0.5f), (int)(col[2] * 255.0f + 0.5f), 255);
					}

					ImGui::PopID();
				}

				ImGui::EndDisabled();

				if (ImGui::Button("Reset Chat Colours")) {
					for (int i = 0; i < kindCount; ++i) {
						m_kindColors[i] = kDefaultKindColors[i];
					}
				}

				ImGui::Separator();
				ImGui::TextUnformatted("Show in All Tab");
				ImGui::BeginDisabled(!m_isChatLog);

				for (int i = 0; i < kindCount; ++i) {
					const auto kind = kTabOrder[i];
					ImGui::Checkbox(chatTabName(kind), &m_allKinds[kind]);
				}

				ImGui::EndDisabled();

				ImGui::Separator();
				ImGui::TextUnformatted("Log Blacklist");
				ImGui::TextWrapped("Lines that contain any of these (case-insensitive) are left out of the external chat log: "
					"both the Show Chat Log window and the log file. Applies to every chat type.");
				ImGui::BeginDisabled(!m_isChatLog);

				ImGui::InputTextWithHint("##blacklistInput", "Text to leave out...", m_blacklistInput, sizeof(m_blacklistInput));
				ImGui::SameLine();

				if (ImGui::Button("Add") && m_blacklistInput[0] != '\0') {
					std::string entry = m_blacklistInput;
					const auto start = entry.find_first_not_of(" \t");
					if (start != std::string::npos) {
						entry = entry.substr(start, entry.find_last_not_of(" \t") - start + 1);
						if (std::find(m_blacklist.begin(), m_blacklist.end(), entry) == m_blacklist.end()) {
							m_blacklist.push_back(entry);
						}
					}
					m_blacklistInput[0] = '\0';
				}

				for (size_t i = 0; i < m_blacklist.size();) {
					ImGui::PushID((int)i);
					ImGui::TextUnformatted(m_blacklist[i].c_str());
					ImGui::SameLine();

					if (ImGui::SmallButton("Remove")) {
						m_blacklist.erase(m_blacklist.begin() + (std::ptrdiff_t)i);
						ImGui::PopID();
						continue;
					}

					ImGui::PopID();
					++i;
				}

				ImGui::EndDisabled();

				ImGui::TreePop();
			}

			if (ImGui::TreeNode("Scrolling Messages to Chat"))
			{
				ImGui::TextWrapped("This mod moves scrolling messages from the top of the screen to the middle of the screen and chat as <System> messages.");
				ImGui::Dummy(ImVec2{ 10.0f, 10.0f });
				ImGui::Checkbox("Auction Messages To Chat", &m_isAuctionEnabled);
				ImGui::Checkbox("Field Boss Messages To Chat", &m_isFieldBossEnabled);

				ImGui::BeginDisabled(!m_isFieldBossEnabled);
				ImGui::Checkbox("Field Boss Notification", &m_isFieldBNotifyEnabled);
				ImGui::EndDisabled();
				ImGui::TreePop();
			}
			ImGui::TreePop();

			// Add Time to Chat doesn't need the packets (see hookedChatLine).
			m_isEnabled = m_isChatLog || m_isAuctionEnabled || m_isFieldBossEnabled;
		}
	}

	bool ChatLog::onWindow() {
		// The account name is only there once the login was submitted, so keep trying.
		if (m_isOpen && m_isChatLog && !m_startedLogging) {
			startLogging();
		}

		if (m_isOpen && m_startedLogging && m_isChatLog) {
			drawChatLog();
		}

		return m_isOpen && m_startedLogging && m_isChatLog;
	}

	void ChatLog::onConfigLoad(const Config& cfg) {
		m_isChatLog = cfg.get<bool>("ModChatLog.Enabled").value_or(false);
		m_isOpen = cfg.get<bool>("ChatLog.OpenByDefault").value_or(false);
		m_isTime = cfg.get<bool>("ChatTime.Enabled").value_or(false);

		// Until it's set, the clock the PC uses (Windows' time format has "H" for a 24-hour clock).
		wchar_t format[80]{};
		auto pcUses24Hour = GetLocaleInfoEx(LOCALE_NAME_USER_DEFAULT, LOCALE_STIMEFORMAT, format, 80) > 0 &&
			wcschr(format, L'H') != nullptr;
		m_is24hour = cfg.get<bool>("ChatTime.24Hour").value_or(pcUses24Hour);
		m_isAuctionEnabled = cfg.get<bool>("AuctionMessageToChat.Enabled").value_or(false);
		m_isFieldBossEnabled = cfg.get<bool>("FieldBossMessageToChat.Enabled").value_or(false);
		m_isFieldBNotifyEnabled = cfg.get<bool>("FieldBossNotify.Enabled").value_or(false);

		for (int i = 0; i < kindCount; ++i) {
			auto rgb = cfg.get<int>(kKindColorKeys[i]).value_or(rgbFromColor(kDefaultKindColors[i]));
			m_kindColors[i] = IM_COL32((rgb >> 16) & 0xFF, (rgb >> 8) & 0xFF, rgb & 0xFF, 255);
			m_allKinds[i] = cfg.get<bool>(kAllTabKeys[i]).value_or(true);
		}

		m_blacklist.clear();
		{
			auto count = cfg.get<int>("ChatLog.Blacklist.Count").value_or(0);

			for (int i = 0; i < count; ++i) {
				auto entry = cfg.get("ChatLog.Blacklist." + std::to_string(i));

				if (entry && !entry->empty()) {
					m_blacklist.push_back(*entry);
				}
			}
		}
		
		m_isEnabled = m_isChatLog || m_isAuctionEnabled || m_isFieldBossEnabled;

		if (m_isChatLog)
			startLogging();
	}

	void ChatLog::onConfigSave(Config& cfg) {
		cfg.set<bool>("ModChatLog.Enabled", m_isChatLog);
		cfg.set<bool>("ChatLog.OpenByDefault", m_isOpen);
		cfg.set<bool>("ChatTime.Enabled", m_isTime);
		cfg.set<bool>("ChatTime.24Hour", m_is24hour);
		cfg.set<bool>("AuctionMessageToChat.Enabled", m_isAuctionEnabled);
		cfg.set<bool>("FieldBossMessageToChat.Enabled", m_isFieldBossEnabled);
		cfg.set<bool>("FieldBossNotify.Enabled", m_isFieldBNotifyEnabled);

		for (int i = 0; i < kindCount; ++i) {
			cfg.set<int>(kKindColorKeys[i], rgbFromColor(m_kindColors[i]));
			cfg.set<bool>(kAllTabKeys[i], m_allKinds[i]);
		}

		// Clear the old entries first so a shorter list leaves nothing behind.
		for (auto it = cfg.getKeyValues().begin(); it != cfg.getKeyValues().end();) {
			if (it->first.rfind("ChatLog.Blacklist.", 0) == 0) {
				it = cfg.getKeyValues().erase(it);
			}
			else {
				++it;
			}
		}

		cfg.set<int>("ChatLog.Blacklist.Count", (int)m_blacklist.size());

		for (size_t i = 0; i < m_blacklist.size(); ++i) {
			cfg.set("ChatLog.Blacklist." + std::to_string(i), m_blacklist[i]);
		}
	}

	std::string ChatLog::getTime() {
		std::ostringstream ss;
		time_t now = time(0);
		tm localTimeNow;
		localtime_s(&localTimeNow, &now);
		std::string hour;
		std::string ampm;

		if (m_is24hour)
		{
			hour = std::to_string(localTimeNow.tm_hour);
		}
		else
		{
			ampm = (localTimeNow.tm_hour >= 12) ? "PM" : "AM";
			int hour12 = localTimeNow.tm_hour % 12;
			if (hour12 == 0) hour12 = 12; // Convert 0 (midnight) or 12 (noon) to 12
			hour = std::to_string(hour12);
		}

		ss << hour << (localTimeNow.tm_min < 10 ? ":0" : ":") << localTimeNow.tm_min;

		if (!m_is24hour)
			ss << " " << ampm;

		return ss.str();
	}

	void notify() {
		if (!FlashWindowEx) {
			HINSTANCE hLib = GetModuleHandleA("user32");
			if (hLib != NULL)
				(DWORD&)FlashWindowEx = (DWORD)GetProcAddress(hLib, "FlashWindowEx");
		}
		if (FlashWindowEx) {
			FLASHWINFO fInfo;
			fInfo.cbSize = sizeof(fInfo);
			fInfo.dwFlags = FLASHW_TRAY | FLASHW_TIMERNOFG;
			fInfo.hwnd = g_kanan->getWindow();
			fInfo.uCount = 0;
			fInfo.dwTimeout = 2500;
			FlashWindowEx(&fInfo);
		}
	}

	void ChatLog::onRecv(MabiMessage mabiMessage) {
		// Only the scrolling messages (auction / field boss) still come from packets; the chat
		// log itself takes its lines from the game's chat window (see hookedChatLine).
		if (!m_isAuctionEnabled && !m_isFieldBossEnabled) {
			return;
		}

		CMabiPacket recvPacket;
		recvPacket.SetSource(mabiMessage.buffer, mabiMessage.size);

		if (recvPacket.GetOP() != 21101 || recvPacket.GetElementNum() < 2) {
			return;
		}

		std::string message = recvPacket.GetElement(1)->str;

		if (message.empty() || (message.length() == 1 && message.data()[0] == ' ')) {
			return;
		}

		if (recvPacket.GetElement(0)->byte8 == 1 || recvPacket.GetElement(0)->byte8 == 8)
		{
			if (m_isAuctionEnabled && message.find("Channel 1") != string::npos) {
				PacketData data;
				data.type = 1;
				data.byte8 = 7;
				recvPacket.SetElement(&data, 0);
				data.type = T_INT;
				data.int32 = 0;
				recvPacket.SetElement(&data, 2);

				BYTE* p;
				int tmpSizw = recvPacket.BuildPacket(&p);

				// Only into the game's buffer if it fits.
				if (tmpSizw <= mabiMessage.size) {
					memcpy(mabiMessage.buffer, p, tmpSizw);
				}

				delete[] p;
			}
			else if ((m_isFieldBossEnabled && message.find("has appeared") != string::npos) ||
				(m_isFieldBossEnabled && message.find("has defeated") != string::npos)) {
				PacketData data;
				data.type = T_BYTE;
				data.byte8 = 7;
				recvPacket.SetElement(&data, 0);

				BYTE* p;
				int tmpSizw = recvPacket.BuildPacket(&p);

				if (tmpSizw <= mabiMessage.size) {
					memcpy(mabiMessage.buffer, p, tmpSizw);
				}

				delete[] p;

				if (message.find("has appeared") != string::npos && m_isFieldBNotifyEnabled)
					notify();
			}
		}
	}
void ChatLog::deleteOldLogs(string path, string fileName, tm tstruct) {
		int year = 0;
		int month = 0;
		int day = 0;
		int pos = 0;
		string str;
		path.append(fileName);

		// Get date from text file
		while (year == 0 || month == 0 || day == 0) {
			str = fileName.substr(pos, fileName.length() - 1);

			size_t i = 0;
			for (; i < str.length(); i++) {
				if (!isdigit(str[i]) && isdigit(str[i - 1]))
					break;
			}
			if (i >= str.length())
				return;

			pos += i + 1;
			str = str.substr(0, i);

			if (year == 0) {
				year = atoi(str.c_str());
			}
			else if (month == 0) {
				month = atoi(str.c_str());
			}
			else if (day == 0) {
				day = atoi(str.c_str());
			}
		}

		// Delete file if it's older than a week
		if (month != tstruct.tm_mon + 1) {
			switch (month) {
			case 1:
			case 3:
			case 5:
			case 7:
			case 8:
			case 10:
			case 12:
				if ((tstruct.tm_mday - 7) + 31 > day)
					std::remove(path.c_str());
				break;
			case 2:
				if ((tstruct.tm_mday - 7) + 28 > day)
					std::remove(path.c_str());
				break;
			case 4:
			case 6:
			case 9:
			case 11:
				if ((tstruct.tm_mday - 7) + 30 > day)
					std::remove(path.c_str());
				break;
			default:
				break;
			}
		}
		else if ((tstruct.tm_mday - 7) > day) {
			std::remove(path.c_str());
		}
	}

	// Deletes the dated log files older than a week from a folder.
	void ChatLog::pruneOldLogs(const std::string& folder, tm tstruct) {
		WIN32_FIND_DATAW data{};
		auto handle = FindFirstFileW(widen(folder + "*").c_str(), &data);

		if (handle == INVALID_HANDLE_VALUE) {
			return;
		}

		do {
			if ((data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0) {
				continue;
			}

			deleteOldLogs(folder, narrow(data.cFileName), tstruct);
		} while (FindNextFileW(handle, &data));

		FindClose(handle);
	}

	// The account's login name (CAccount + 0x20 in the x64 layout, wide), cleaned up for use as a
	// folder name. Empty until the login form was submitted - the game fills it in at login.
	// This used to read the packed x86 CAccount struct's accountName (at +0x10), which on x64 is
	// a pointer, so the folder name came out as garbage characters and the log never started.
	std::string ChatLog::accountFolderName() {
		auto game = g_kanan != nullptr ? g_kanan->getGame() : nullptr;

		if (game == nullptr) {
			return {};
		}

		std::wstring name = game->getAccountName();

		for (auto& c : name) {
			if (c < 0x20 || wcschr(L"<>:\"/\\|?*", c) != nullptr) {
				c = L'_';
			}
		}

		while (!name.empty() && (name.back() == L'.' || name.back() == L' ')) {
			name.pop_back();
		}

		return name.empty() ? std::string{} : narrow(name);
	}

	void ChatLog::startLogging() {
		if (m_startedLogging) {
			return;
		}

		// The account name only exists once the login was submitted; onGameChatLine calls this
		// again on the first chat line if it wasn't there yet.
		auto account = accountFolderName();

		if (account.empty()) {
			return;
		}

		const std::string root = g_kanan->getPath() + "\\Kanan Chat Logs\\";

		if (!CreateDirectoryW(widen(root).c_str(), nullptr) && GetLastError() != ERROR_ALREADY_EXISTS) {
			return;
		}

		time_t now = time(0);
		struct tm tstruct;
		char buf[80];
		localtime_s(&tstruct, &now);
		strftime(buf, sizeof(buf), "%Y-%m-%d", &tstruct);

		// A week of logs is kept: prune the old files (also the flat folder of older versions).
		pruneOldLogs(root, tstruct);

		const std::string accountFolder = root + account + "\\";

		if (!CreateDirectoryW(widen(accountFolder).c_str(), nullptr) && GetLastError() != ERROR_ALREADY_EXISTS) {
			return;
		}

		pruneOldLogs(accountFolder, tstruct);

		const std::string chatLogPath = accountFolder + buf + ".txt";

		m_file.open(chatLogPath, std::ios::out | std::ios::app);

		if (m_file.fail()) {
			return;
		}

		m_file.exceptions(m_file.exceptions() | std::ios::failbit | std::ifstream::badbit);

		m_startedLogging = true;

		log("Started logging chat in %s", chatLogPath.c_str());
	}

	void ChatLog::addChatLog(const std::string& msg, ChatKind kind) {
		m_logs.push_back(ChatLine{ msg, kind });

		m_scrollToBottom = true;

		if (m_file.is_open()) {
			m_file << msg << std::endl;
		}
	}

	// True when the line contains any blacklist entry (case-insensitive).
	bool ChatLog::isBlacklisted(const std::string& line) const {
		if (m_blacklist.empty()) {
			return false;
		}

		auto lower = [](std::string text) {
			std::transform(text.begin(), text.end(), text.begin(),
				[](unsigned char c) { return (char)std::tolower(c); });
			return text;
		};

		const auto haystack = lower(line);

		for (const auto& item : m_blacklist) {
			const auto needle = lower(item);

			if (!needle.empty() && haystack.find(needle) != std::string::npos) {
				return true;
			}
		}

		return false;
	}

	// Called from the chat-line hook (hookedChatLine) for every line the game adds to its chat
	// window. The text is the game's own wide text, so Hangul, kana and CJK don't depend on how
	// the server encoded the chat packet.
	void ChatLog::onGameChatLine(const void* nameObj, const void* messageObj, unsigned long type) {
		if (!m_isChatLog || g_stringContent == nullptr) {
			return;
		}

		const wchar_t* nameText = nameObj != nullptr ? g_stringContent(nameObj) : nullptr;
		const wchar_t* messageText = messageObj != nullptr ? g_stringContent(messageObj) : nullptr;

		if (messageText == nullptr || messageText[0] == L'\0') {
			return;
		}

		const std::wstring name = nameText != nullptr ? nameText : L"";

		// Combat spam (Critical Hit and the like) was never in the chat log.
		if (type == 0 && name == L"<COMBAT>") {
			return;
		}

		const auto kind = classifyChatLine(name, type);
		const auto nameStr = narrow(name);
		const auto msgStr = narrow(std::wstring_view(messageText));
		const bool nameIsTag = !nameStr.empty() && nameStr[0] == '<';

		std::string line = getTime() + " | ";

		if (kind == kindGeneral) {
			line += nameStr + ": " + msgStr;
		}
		else if (kind == kindSystem) {
			if (!nameIsTag || nameStr == "<SYSTEM>") {
				line += "<SYSTEM> : ";
			}
			else {
				line += nameStr + " : ";
			}
			line += msgStr;
		}
		else if (nameIsTag) {
			line += nameStr + " : " + msgStr;
		}
		else {
			line += std::string(chatTagFor(kind)) + " " + nameStr + ": " + msgStr;
		}

		if (isBlacklisted(line)) {
			return;
		}

		if (!m_startedLogging) {
			startLogging();
		}

		addChatLog(line, kind);
	}

	void ChatLog::drawChatLogTab(const char* label, int kind) {
		if (!ImGui::BeginTabItem(label)) {
			return;
		}

		std::string childId = std::string("scrolling##") + label;

		ImGui::BeginChild(childId.c_str(), ImVec2(0, 0), false, ImGuiWindowFlags_AlwaysVerticalScrollbar);

		for (size_t i = 0; i < m_logs.size(); ++i) {
			const auto& entry = m_logs[i];

			if (kind >= 0) {
				if ((int)entry.kind != kind) {
					continue;
				}
			}
			else if (!m_allKinds[entry.kind]) {
				continue;       // left out of the All tab by its per-kind setting
			}

			if (m_filter.IsActive() && !m_filter.PassFilter(entry.text.c_str())) {
				continue;
			}

			ImGui::PushID((int)i);
			ImGui::PushStyleColor(ImGuiCol_Text, m_kindColors[entry.kind]);
			ImGui::TextWrapped("%s", entry.text.c_str());
			ImGui::PopStyleColor();

			if (ImGui::IsItemClicked()) {
				ImGui::SetClipboardText(entry.text.c_str());
				m_copiedAt = (float)ImGui::GetTime();
			}

			if (ImGui::IsItemHovered()) {
				ImGui::SetTooltip("Click to copy");
			}

			ImGui::PopID();
		}

		if (m_scrollToBottom && m_autoScroll) {
			ImGui::SetScrollHereY(1.0f);
		}

		ImGui::EndChild();
		ImGui::EndTabItem();
	}

	void ChatLog::drawChatLog() {
		ImGui::SetNextWindowSize(ImVec2{ 500.0f, 400.0f }, ImGuiCond_FirstUseEver);

		if (!ImGui::Begin("Chat Log", &m_isOpen, ImGuiWindowFlags_NoFocusOnAppearing)) {
			ImGui::End();
			return;
		}

		ImGui::Checkbox("Auto Scroll  ", &m_autoScroll);

		ImGui::SameLine();
		m_filter.Draw("Filter", -100.0f);

		if (ImGui::GetTime() - m_copiedAt < 1.0f) {
			ImGui::SameLine();
			ImGui::TextDisabled("Copied!");
		}

		ImGui::Separator();

		if (ImGui::BeginTabBar("ChatLogTabs")) {
			drawChatLogTab("All", -1);

			for (int i = 0; i < kindCount; ++i) {
				drawChatLogTab(chatTabName(kTabOrder[i]), kTabOrder[i]);
			}

			ImGui::EndTabBar();
		}

		m_scrollToBottom = false;

		ImGui::End();
	}
}

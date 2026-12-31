
#include "MabiMessageHook.hpp"
#include <sstream>
#include <ios>
#include <Strsafe.h>
#include <tchar.h>
#include <fcntl.h>
#include <io.h>
#include "Scan.hpp"
#include "Log.hpp"
#include <Patch.hpp>
#include "MabiPacket.h"
#include <thread>
#include <mutex>
#include <atomic>


namespace kanan {
	const int PACKET_BUFFER_SIZE = 64 * 1024;
	BYTE packetBuffer[PACKET_BUFFER_SIZE];
	bool g_mabiMessageHook = false;
	std::vector<std::unique_ptr<MessageMod>>* mabiListeners = nullptr;
	std::vector<MabiMessage> mabiMessagesR;
	std::vector<MabiMessage> mabiMessagesS;
	std::mutex g_messageQueueMutex;
	std::atomic<bool> g_hasQueuedRecv{ false };
	unsigned int mintAddress = NULL;
	unsigned int pleioneAddress = NULL;

	VOID ListenDownstream(LPVOID Buffer, LONG Size);
	VOID ListenUpstream(LPVOID Buffer, LONG Size);
	VOID InjectRecvQueue();
	VOID InjectSendQueue();
	extern "C" int Recv(BYTE* buffer, unsigned int size);
	extern "C" int Send(BYTE* buffer, unsigned int size);



	MabiMessageHook::MabiMessageHook(std::vector<std::unique_ptr<MessageMod>>* mabiMods)
	{
		if (g_mabiMessageHook == false) {
			mintAddress = reinterpret_cast<uintptr_t>(GetModuleHandleA("Mint.dll"));
			pleioneAddress = reinterpret_cast<uintptr_t>(GetModuleHandleA("Pleione.dll"));
			mabiMessagesR = vector<MabiMessage>();
			mabiMessagesS = vector<MabiMessage>();
			if (DoInjection()) {
				FindMessageFunctions();
				g_mabiMessageHook = true;
				mabiListeners = mabiMods;
				log("MabiMessage hooked successfully.");
			}
			else {
				g_mabiMessageHook = false;
				log("MabiMessage failed to hook.");
			}
		}
	}

	BOOL MabiMessageHook::DoInjection() {
		BOOL result = true;

		log("Initializing MabiMessageHook...");

		log("Patching ReadFromNetworkBuffer...");
		result &= PatchReadFromNetworkBuffer();
		log("Patching WriteToNetworkBuffer...");
		result &= PatchWriteToNetworkBuffer();
		log("Patching CVirtualMachine::Process...");
		if (!PatchRun()) {
			log("[MabiMessageHook] PatchRun skipped; queued recv messages will flush on network traffic.");
		}
		log(result ? "...success" : "...failed");

		return result;
	}

	//
	// Hook Types & Vars
	//
	typedef DWORD(__cdecl* mintMessageConstructorSignature)(LPVOID Buffer, LONG Size);
	typedef DWORD(__thiscall* mintMessageDestructorSignature)(LPVOID msgPointer);

	typedef UINT64(__cdecl* mintGetReceiverIdSignature)();
	typedef LPVOID(__cdecl* vmGetInstanceSignature)(UINT64 charId);
	typedef DWORD(__thiscall* mintPostSignature)(LPVOID mintPointer);
	typedef DWORD(__thiscall* pleioneSendSignature)(LPVOID cmessage);
	
	typedef unsigned long(__thiscall* WriteToNetworkBuffer)(LPVOID cmsg, void* param_1, unsigned long param_2);

	mintMessageConstructorSignature mintMessageConstructor = NULL;
	mintMessageDestructorSignature mintMessageDestructor = NULL;

	mintGetReceiverIdSignature mintGetReceiverId = NULL;
	vmGetInstanceSignature vmGetInstance = NULL;
	mintPostSignature mintPost = NULL;
	pleioneSendSignature pleioneSend = NULL;

	LPVOID SavedRecvPointer = NULL;
	LPVOID SavedSendPointer = NULL;
	LONG ReadFromNetworkBufferHookContinueAddress;
	LONG RunHookContinueAddress;
	thread_local BOOL InsideHookHandler = FALSE;

	//
	// Hook Handlers
	//

	void __stdcall ReadFromNetworkBufferHookHandler(LPVOID MsgPointer, LPVOID Buffer, LONG Size) {
		if (!InsideHookHandler) {
			InsideHookHandler = TRUE;
			SavedRecvPointer = MsgPointer;
			ListenDownstream(Buffer, Size);
			InsideHookHandler = FALSE;
		}
	}

	void __stdcall WriteToNetworkBufferHookHandler(LPVOID Buffer, LONG Size) {
		if (!InsideHookHandler) {
			InsideHookHandler = TRUE;
			ListenUpstream(Buffer, Size);
			InsideHookHandler = FALSE;
		}
	}

	void __stdcall RunHookHandler() {
		if (!g_hasQueuedRecv.load(std::memory_order_acquire)) {
			return;
		}
		if (!InsideHookHandler) {
			InsideHookHandler = TRUE;
			InjectRecvQueue();
			InsideHookHandler = FALSE;
		}
	}

	//
	// Hook Traps
	//

	__declspec(naked) void ReadFromNetworkBufferHookTrap() {
		__asm {
			PUSHAD
			mov     ebp, esp

			// Size
			mov     eax, [ebp + 32 + 8]
			push    eax

			// Buffer
			mov     eax, [ebp + 32 + 4]
			push    eax

			// MsgPointer
			push	ecx
			call    ReadFromNetworkBufferHookHandler
			POPAD

			push    ebp
			mov     ebp, esp
			sub     esp, 32
			jmp     ReadFromNetworkBufferHookContinueAddress
		}
	}

	__declspec(naked) void WriteToNetworkBufferHookTrap() {
		__asm {
			PUSHAD
			// Size
			mov     eax, [ebp + 0xC]
			push    eax

			// Buffer
			mov     eax, [ebp + 8]
			push    eax

			call    WriteToNetworkBufferHookHandler
			POPAD

			// The hook sits on the shared epilogue tail: pop esi; leave; ret 8.
			// pop edi; pop ebx run before the hook point.
			pop     esi
			leave
			ret     0x8
		}
	}


	__declspec(naked) void RunHookTrap() {
		__asm {
			PUSHAD
			PUSHFD
			call    RunHookHandler
			POPFD
			POPAD

			push esi
			mov esi,ecx
			mov ecx, [esi+04]

			jmp     RunHookContinueAddress
		}
	}

	VOID ListenDownstream(LPVOID Buffer, LONG Size) {
		MabiMessage mabiMessage;
		mabiMessage.buffer = (unsigned char*)Buffer;
		mabiMessage.size = Size;

		for (uint32_t i = 0; i < mabiListeners->size(); i++) {
			if ((*mabiListeners)[i]->m_isEnabled && (*mabiListeners)[i]->getHasRecv()) {
				for each(int listenOp in(*mabiListeners)[i]->getOp())
					// Call GetOP every time incase OP has changed
					if (GetOP(mabiMessage.buffer) == listenOp || -1 == listenOp) {
						(*mabiListeners)[i]->onRecv(mabiMessage);
						break;
					}
			}
		}

		InjectRecvQueue();
		InjectSendQueue();
	}

	VOID ListenUpstream(LPVOID Buffer, LONG Size) {
		MabiMessage mabiMessage;
		mabiMessage.buffer = (unsigned char*)Buffer;
		mabiMessage.size = Size;

		for (uint32_t i = 0; i < mabiListeners->size(); i++) {
			if ((*mabiListeners)[i]->m_isEnabled && (*mabiListeners)[i]->getHasSend()) {
				for each(int listenOp in(*mabiListeners)[i]->getOp())
					// Call GetOP every time incase OP has changed
					if (GetOP(mabiMessage.buffer) == listenOp || -1 == listenOp) {
						(*mabiListeners)[i]->onSend(mabiMessage);
						break;
					}
			}
		}
		InjectRecvQueue();
		InjectSendQueue();
	}

	VOID InjectRecvQueue()
	{
		std::vector<MabiMessage> local;
		{
			std::lock_guard<std::mutex> lock(g_messageQueueMutex);
			if (mabiMessagesR.empty()) {
				g_hasQueuedRecv.store(false, std::memory_order_release);
				return;
			}
			local.swap(mabiMessagesR);
			g_hasQueuedRecv.store(false, std::memory_order_release);
		}

		const bool canRecv = (mintMessageConstructor != nullptr && mintGetReceiverId != nullptr &&
			vmGetInstance != nullptr && mintPost != nullptr);
		for (auto& msg : local)
		{
			if (canRecv) {
				Recv(msg.buffer, msg.size);
			}
			delete[] msg.buffer;
		}
	}

	VOID InjectSendQueue()
	{
		std::vector<MabiMessage> local;
		{
			std::lock_guard<std::mutex> lock(g_messageQueueMutex);
			if (mabiMessagesS.empty()) {
				return;
			}
			local.swap(mabiMessagesS);
		}

		const bool canSend = (mintMessageConstructor != nullptr && pleioneSend != nullptr);
		for (auto& msg : local)
		{
			if (canSend) {
				Send(msg.buffer, msg.size);
			}
			delete[] msg.buffer;
		}
	}

	//
	// Patching
	//

	BOOL MabiMessageHook::PatchReadFromNetworkBuffer() {
		uintptr_t fnAddr = 0;
		if (HMODULE hMint = GetModuleHandleA("Mint.dll")) {
			fnAddr = reinterpret_cast<uintptr_t>(GetProcAddress(hMint, "?ReadFromNetworkBuffer@CMessage@mint@@QAE_NPBXK@Z"));
		}
		if (fnAddr == 0) {
			if (auto found = kanan::scan("Mint.dll", "55 8B EC 83 EC 20 53 8B D9")) {
				fnAddr = *found;
			}
		}
		if (fnAddr == 0) {
			log("[MabiMessageHook] Failed to find ReadFromNetworkBuffer.");
			return FALSE;
		}
		const auto* p = reinterpret_cast<const uint8_t*>(fnAddr);
		if (p[0] != 0x55 || p[1] != 0x8B || p[2] != 0xEC || p[3] != 0x83 || p[4] != 0xEC || p[5] != 0x20) {
			log("[MabiMessageHook] Unexpected ReadFromNetworkBuffer prologue at %p.", (void*)fnAddr);
			return FALSE;
		}
		ReadFromNetworkBufferHookContinueAddress = static_cast<LONG>(fnAddr + 6);
		return Hookjmp(reinterpret_cast<void*>(fnAddr), ReadFromNetworkBufferHookTrap, 6);
	}

	BOOL MabiMessageHook::PatchWriteToNetworkBuffer() {
		uintptr_t fnAddr = 0;
		if (HMODULE hMint = GetModuleHandleA("Mint.dll")) {
			fnAddr = reinterpret_cast<uintptr_t>(GetProcAddress(hMint, "?WriteToNetworkBuffer@CMessage@mint@@QAEKPAXK@Z"));
		}
		if (fnAddr == 0) {
			log("[MabiMessageHook] Failed to find WriteToNetworkBuffer.");
			return FALSE;
		}
		// Full pop sequence (pop edi; pop ebx; pop esi; leave; ret 8) is unique in Mint.dll.
		// The last few instructions of the function jump straight to the shared tail (pop esi),
		// so hook the tail itself, 2 bytes in, rather than the pop edi entry.
		auto epilogue = kanan::scan(fnAddr, 0x300, "5F 5B 5E C9 C2 08 00");
		if (!epilogue) {
			log("[MabiMessageHook] Failed to find WriteToNetworkBuffer epilogue at %p.", (void*)fnAddr);
			return FALSE;
		}
		// Returning at end of function; no continue address needed.
		return Hookjmp(reinterpret_cast<void*>(*epilogue + 2), WriteToNetworkBufferHookTrap, 5);
	}

	BOOL MabiMessageHook::PatchRun() {
		uintptr_t fnAddr = 0;
		if (HMODULE hMint = GetModuleHandleA("Mint.dll")) {
			fnAddr = reinterpret_cast<uintptr_t>(GetProcAddress(hMint, "?Process@CVirtualMachine@mint@@QAEXXZ"));
		}
		if (fnAddr == 0) {
			log("[MabiMessageHook] Failed to find CVirtualMachine::Process.");
			return FALSE;
		}
		const auto* p = reinterpret_cast<const uint8_t*>(fnAddr);
		if (p[0] != 0x56 || p[1] != 0x8B || p[2] != 0xF1 || p[3] != 0x8B || p[4] != 0x4E || p[5] != 0x04) {
			log("[MabiMessageHook] Unexpected CVirtualMachine::Process prologue at %p.", (void*)fnAddr);
			return FALSE;
		}
		RunHookContinueAddress = static_cast<LONG>(fnAddr + 6);
		return Hookjmp(reinterpret_cast<void*>(fnAddr), RunHookTrap, 6);
	}

	void MabiMessageHook::FindMessageFunctions() {
		HMODULE hMint = GetModuleHandleA("Mint.dll");
		if (hMint != nullptr) {
			mintMessageConstructor = reinterpret_cast<mintMessageConstructorSignature>(
				GetProcAddress(hMint, "??0CMessage@mint@@QAE@PBXK@Z"));
			mintMessageDestructor = reinterpret_cast<mintMessageDestructorSignature>(
				GetProcAddress(hMint, "??1CMessage@mint@@UAE@XZ"));
			mintGetReceiverId = reinterpret_cast<mintGetReceiverIdSignature>(
				GetProcAddress(hMint, "?GetReceiverId@CMessage@mint@@QBE_KXZ"));
			vmGetInstance = reinterpret_cast<vmGetInstanceSignature>(
				GetProcAddress(hMint, "?GetInstance@?$TSingleton@VCVirtualMachine@mint@@@esl@@SAAAVCVirtualMachine@mint@@XZ"));
			mintPost = reinterpret_cast<mintPostSignature>(
				GetProcAddress(hMint, "?Post@CVirtualMachine@mint@@QAE_N_KVCMessage@2@@Z"));
		}

		if (mintMessageConstructor == nullptr || mintMessageDestructor == nullptr || mintGetReceiverId == nullptr ||
			vmGetInstance == nullptr || mintPost == nullptr) {
			log("[MabiMessageHook] Some Mint.dll CMessage exports are missing; queued replies can't be posted.");
		}

		if (auto sendAddr = kanan::scan("Pleione.dll",
			"6A 04 B8 ? ? ? ? E8 ? ? ? ? 83 65 FC 00 83 EC 0C 8D 45 08 8B CC 89 65 F0 50 FF 15 ? ? ? ? B9 ? ? ? ? E8"))
		{
			pleioneSend = reinterpret_cast<pleioneSendSignature>(*sendAddr);
		}
		else {
			log("[MabiMessageHook] Failed to find Pleione send function.");
		}
	}

	void AddToRecvQ(MabiMessage mabiMessage)
	{
		std::lock_guard<std::mutex> lock(g_messageQueueMutex);
		mabiMessagesR.push_back(mabiMessage);
		g_hasQueuedRecv.store(true, std::memory_order_release);
	}

	void AddToSendQ(MabiMessage mabiMessage)
	{
		std::lock_guard<std::mutex> lock(g_messageQueueMutex);
		mabiMessagesS.push_back(mabiMessage);
	}

	// Recv and Send are cdecl (as declared above): the caller removes the two arguments, so both
	// return with a plain RET. Returning with RET 8 as well left the caller's stack 8 bytes off for
	// every queued message, which built without a frame pointer (the v143 compiler) returned to a
	// wrong address and crashed (Auto Accept Mount Requests sends its reply through this queue).
	//
	// Each builds a mint::CMessage in 12 bytes reserved on the stack, which the game function it
	// hands it to takes by value and removes.

	__declspec(naked) int Recv(BYTE* buffer, unsigned int size)
	{
		__asm
		{
			PUSHAD
			SUB        ESP, 0xc
			MOV        ECX, ESP
			MOV        EAX, dword ptr[ESP + 0x34]
			OR         EAX, 0x80000000

			PUSH       EAX
			PUSH       dword ptr[ESP + 0x34]
			CALL       mintMessageConstructor

			MOV        ECX, ESP
			CALL       mintGetReceiverId

			// The receiver id, left on the stack as CVirtualMachine::Post's first argument (GetInstance
			// takes none).
			PUSH       EDX
			PUSH       EAX
			CALL       vmGetInstance

			// CVirtualMachine::Post(receiver id, message): removes the id and the message (20 bytes).
			MOV        ECX, EAX
			CALL       mintPost

			MOV        dword ptr[ESP + 0x1c], EAX
			POPAD
			RET
		}
	}

	__declspec(naked) int Send(BYTE* buffer, unsigned int size)
	{
		__asm
		{
			PUSHAD
			SUB        ESP, 0xc
			MOV        ECX, ESP
			MOV        EAX, dword ptr[ESP + 0x34]
			OR         EAX, 0x80000000

			PUSH       EAX
			PUSH       dword ptr[ESP + 0x34]
			CALL       mintMessageConstructor

			// The game's send (Pleione +0x4F988) takes the message by value and removes it (12 bytes);
			// it doesn't use ECX.
			CALL       pleioneSend

			MOV        dword ptr[ESP + 0x1c], EAX
			POPAD
			RET
		}
	}
}
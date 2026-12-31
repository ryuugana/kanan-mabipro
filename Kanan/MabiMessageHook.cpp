
#include "MabiMessageHook.hpp"
#include <memory>
#include <sstream>
#include <ios>
#include <Strsafe.h>
#include <tchar.h>
#include <fcntl.h>
#include <io.h>
#include "Scan.hpp"
#include "Log.hpp"
#include <Patch.hpp>
#include <FunctionHook.hpp>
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
	void __stdcall RunHookHandler();
	int Recv(BYTE* buffer, unsigned int size);
	int Send(BYTE* buffer, unsigned int size);



	MabiMessageHook::MabiMessageHook(std::vector<std::unique_ptr<MessageMod>>* mabiMods)
	{
		if (g_mabiMessageHook == false) {
			mintAddress = (unsigned int)reinterpret_cast<uintptr_t>(GetModuleHandleA("Mint.dll"));
			pleioneAddress = (unsigned int)reinterpret_cast<uintptr_t>(GetModuleHandleA("Pleione.dll"));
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
	// Hook Types & Vars (x64: __fastcall, rcx/rdx/r8/r9)
	//
	// 700.2 x64 Mint.dll / Pleione.dll. The hook targets are MinHook (FunctionHook) detours: the
	// trampoline re-runs the displaced prologue, so no naked asm is needed any more.
	//
	// CMessage layout in 64-bit: 24 bytes (0x18): vftable at +0, dword at +8, data block
	// pointer at +0x10 (message class at [data+0x18], receiver id at [data+0x1C]).

	typedef void* (__fastcall* mintMessageConstructorSignature)(void* msg, const void* buffer, uint32_t size);
	typedef void* (__fastcall* mintMessageDestructorSignature)(void* msg);

	typedef UINT64(__fastcall* mintGetReceiverIdSignature)(void* msg);
	typedef LPVOID(__fastcall* vmGetInstanceSignature)();
	typedef bool(__fastcall* mintPostSignature)(LPVOID vm, UINT64 receiverId, void* message);
	// Pleione's send wrapper takes the message in RDX (RCX is unused) and destroys it.
	typedef uint32_t(__fastcall* pleioneSendSignature)(void* unused, void* message);

	typedef bool(__fastcall* ReadFromNetworkBufferFn)(void* msg, const void* buffer, uint32_t size);
	typedef uint32_t(__fastcall* WriteToNetworkBufferFn)(void* msg, void* buffer, uint32_t capacity);
	typedef void(__fastcall* ProcessFn)(void* vm);

	mintMessageConstructorSignature mintMessageConstructor = NULL;
	mintMessageDestructorSignature mintMessageDestructor = NULL;

	mintGetReceiverIdSignature mintGetReceiverId = NULL;
	vmGetInstanceSignature vmGetInstance = NULL;
	mintPostSignature mintPost = NULL;
	pleioneSendSignature pleioneSend = NULL;

	LPVOID SavedRecvPointer = NULL;
	thread_local BOOL InsideHookHandler = FALSE;

	std::unique_ptr<FunctionHook> g_readFromNetworkBufferHook;
	std::unique_ptr<FunctionHook> g_writeToNetworkBufferHook;
	std::unique_ptr<FunctionHook> g_processHook;

	//
	// Hook Handlers
	//

	static bool __fastcall hookReadFromNetworkBuffer(void* msg, const void* buffer, uint32_t size) {
		auto original = (ReadFromNetworkBufferFn)g_readFromNetworkBufferHook->getOriginal();

		if (!InsideHookHandler) {
			InsideHookHandler = TRUE;
			SavedRecvPointer = msg;
			ListenDownstream((LPVOID)buffer, (LONG)size);
			InsideHookHandler = FALSE;
		}

		return original(msg, buffer, size);
	}

	// WriteToNetworkBuffer fills the caller's buffer (rdx, r8d = capacity) and returns the
	// number of bytes written, so the packet only exists once the original has run.
	static uint32_t __fastcall hookWriteToNetworkBuffer(void* msg, void* buffer, uint32_t capacity) {
		auto original = (WriteToNetworkBufferFn)g_writeToNetworkBufferHook->getOriginal();

		auto written = original(msg, buffer, capacity);

		if (written != 0 && !InsideHookHandler) {
			InsideHookHandler = TRUE;
			ListenUpstream(buffer, (LONG)written);
			InsideHookHandler = FALSE;
		}

		return written;
	}

	static void __fastcall hookProcess(void* vm) {
		auto original = (ProcessFn)g_processHook->getOriginal();

		RunHookHandler();
		original(vm);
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
			fnAddr = reinterpret_cast<uintptr_t>(GetProcAddress(hMint, "?ReadFromNetworkBuffer@CMessage@mint@@QEAA_NPEBXK@Z"));
		}
		// Fallback pattern (700.2 Mint.dll: 0x180069B5A, 728 bytes: the prologue and the
		// "mov esi,r8d; mov r14,rdx; mov rdi,rcx" argument saves).
		if (fnAddr == 0) {
			if (auto found = kanan::scan("Mint.dll", "41 57 41 56 41 55 41 54 56 57 55 53 48 83 EC 48 44 89 C6 49 89 D6 48 89 CF 48 8B 05 ? ? ? ? 48 31 E0")) {
				fnAddr = *found;
			}
		}
		if (fnAddr == 0) {
			log("[MabiMessageHook] Failed to find ReadFromNetworkBuffer.");
			return FALSE;
		}
		const auto* p = reinterpret_cast<const uint8_t*>(fnAddr);
		if (p[0] != 0x41 || p[1] != 0x57) {
			log("[MabiMessageHook] Unexpected ReadFromNetworkBuffer prologue at %p.", (void*)fnAddr);
			return FALSE;
		}
		g_readFromNetworkBufferHook = std::make_unique<FunctionHook>(fnAddr, (uintptr_t)&hookReadFromNetworkBuffer);
		if (!g_readFromNetworkBufferHook->isValid()) {
			log("[MabiMessageHook] Failed to hook ReadFromNetworkBuffer at %p.", (void*)fnAddr);
			g_readFromNetworkBufferHook.reset();
			return FALSE;
		}
		return TRUE;
	}

	BOOL MabiMessageHook::PatchWriteToNetworkBuffer() {
		uintptr_t fnAddr = 0;
		if (HMODULE hMint = GetModuleHandleA("Mint.dll")) {
			fnAddr = reinterpret_cast<uintptr_t>(GetProcAddress(hMint, "?WriteToNetworkBuffer@CMessage@mint@@QEAAKPEAXK@Z"));
		}
		// Fallback pattern (700.2 Mint.dll: 0x18006A0B8, 564 bytes: prologue + "mov edi,r8d;
		// mov rsi,rdx; mov rbx,rcx; mov r14,[rcx+0x10]").
		if (fnAddr == 0) {
			if (auto found = kanan::scan("Mint.dll", "41 57 41 56 41 55 41 54 56 57 55 53 48 83 EC 28 44 89 C7 48 89 D6 48 89 CB 4C 8B 71 10 4D 85 F6")) {
				fnAddr = *found;
			}
		}
		if (fnAddr == 0) {
			log("[MabiMessageHook] Failed to find WriteToNetworkBuffer.");
			return FALSE;
		}
		const auto* p = reinterpret_cast<const uint8_t*>(fnAddr);
		if (p[0] != 0x41 || p[1] != 0x57) {
			log("[MabiMessageHook] Unexpected WriteToNetworkBuffer prologue at %p.", (void*)fnAddr);
			return FALSE;
		}
		// 700.2: hook the function entry and capture the written buffer on return. The old x86
		// hook sat on the shared epilogue tail ("pop edi; pop ebx; pop esi; leave; ret 8"); the
		// x64 build has a single epilogue (0x18006A2D3) but the args live in registers by then
		// and the 16-byte pop sequence is not unique in the DLL.
		g_writeToNetworkBufferHook = std::make_unique<FunctionHook>(fnAddr, (uintptr_t)&hookWriteToNetworkBuffer);
		if (!g_writeToNetworkBufferHook->isValid()) {
			log("[MabiMessageHook] Failed to hook WriteToNetworkBuffer at %p.", (void*)fnAddr);
			g_writeToNetworkBufferHook.reset();
			return FALSE;
		}
		return TRUE;
	}

	BOOL MabiMessageHook::PatchRun() {
		uintptr_t fnAddr = 0;
		if (HMODULE hMint = GetModuleHandleA("Mint.dll")) {
			fnAddr = reinterpret_cast<uintptr_t>(GetProcAddress(hMint, "?Process@CVirtualMachine@mint@@QEAAXXZ"));
		}
		// Fallback pattern (700.2 Mint.dll: 0x180071F2C, 44 bytes).
		if (fnAddr == 0) {
			if (auto found = kanan::scan("Mint.dll", "56 48 83 EC 20 48 89 CE 48 8B 49 08 80 79 68 01 75 13 E8 ? ? ? ? 48 8B 4E 08")) {
				fnAddr = *found;
			}
		}
		if (fnAddr == 0) {
			log("[MabiMessageHook] Failed to find CVirtualMachine::Process.");
			return FALSE;
		}
		const auto* p = reinterpret_cast<const uint8_t*>(fnAddr);
		if (p[0] != 0x56 || p[1] != 0x48) {
			log("[MabiMessageHook] Unexpected CVirtualMachine::Process prologue at %p.", (void*)fnAddr);
			return FALSE;
		}
		g_processHook = std::make_unique<FunctionHook>(fnAddr, (uintptr_t)&hookProcess);
		if (!g_processHook->isValid()) {
			log("[MabiMessageHook] Failed to hook CVirtualMachine::Process at %p.", (void*)fnAddr);
			g_processHook.reset();
			return FALSE;
		}
		return TRUE;
	}

	void MabiMessageHook::FindMessageFunctions() {
		HMODULE hMint = GetModuleHandleA("Mint.dll");
		if (hMint != nullptr) {
			mintMessageConstructor = reinterpret_cast<mintMessageConstructorSignature>(
				GetProcAddress(hMint, "??0CMessage@mint@@QEAA@PEBXK@Z"));
			mintMessageDestructor = reinterpret_cast<mintMessageDestructorSignature>(
				GetProcAddress(hMint, "??1CMessage@mint@@UEAA@XZ"));
			mintGetReceiverId = reinterpret_cast<mintGetReceiverIdSignature>(
				GetProcAddress(hMint, "?GetReceiverId@CMessage@mint@@QEBA_KXZ"));
			vmGetInstance = reinterpret_cast<vmGetInstanceSignature>(
				GetProcAddress(hMint, "?GetInstance@?$TSingleton@VCVirtualMachine@mint@@@esl@@SAAEAVCVirtualMachine@mint@@XZ"));
			mintPost = reinterpret_cast<mintPostSignature>(
				GetProcAddress(hMint, "?Post@CVirtualMachine@mint@@QEAA_N_KVCMessage@2@@Z"));
		}

		if (mintMessageConstructor == nullptr || mintMessageDestructor == nullptr || mintGetReceiverId == nullptr ||
			vmGetInstance == nullptr || mintPost == nullptr) {
			log("[MabiMessageHook] Some Mint.dll CMessage exports are missing; queued replies can't be posted.");
		}

		// Pleione's send wrapper (700.2: FUN_180589514, 0x180589514, 70 bytes): EH prolog, copy-
		// constructs a CMessage from the one in RDX, sends it via the send manager
		// (0x180D310B8), then destroys the passed message.
		if (auto sendAddr = kanan::scan("Pleione.dll",
			"55 53 48 83 EC 48 48 8D 6C 24 40 48 C7 45 00 FE FF FF FF 48 8D 4D E0 48 89 55 F8 FF 15 ? ? ? ? 48 8D 0D ? ? ? ? 48 8D 55 E0 E8 ? ? ? ?"))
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

	//
	// Queued-message injection helpers (plain x64 calls: rcx, rdx, r8; no stack cleanup).
	//
	// Each builds a mint::CMessage in 24 bytes reserved on the stack (0x18: vftable, dword,
	// data-block pointer). The constructor fills the data block from the buffer; the functions
	// it is then handed to (CVirtualMachine::Post and Pleione's send wrapper) take the message by
	// pointer and destroy it themselves, so the stack message must not be touched afterwards.
	//

	int Recv(BYTE* buffer, unsigned int size) {
		if (mintMessageConstructor == nullptr || mintGetReceiverId == nullptr ||
			vmGetInstance == nullptr || mintPost == nullptr) {
			return 0;
		}

		alignas(16) BYTE message[0x18] = {};
		mintMessageConstructor(message, buffer, (size | 0x80000000u));

		auto receiverId = mintGetReceiverId(message);
		auto vm = vmGetInstance();

		if (vm == nullptr) {
			return 0;
		}

		// CVirtualMachine::Post(this, receiverId, CMessage*)
		return mintPost(vm, receiverId, message) ? 1 : 0;
	}

	int Send(BYTE* buffer, unsigned int size) {
		if (mintMessageConstructor == nullptr || pleioneSend == nullptr) {
			return 0;
		}

		alignas(16) BYTE message[0x18] = {};
		mintMessageConstructor(message, buffer, (size | 0x80000000u));

		// pleioneSend(unused rcx, CMessage* in rdx): the wrapper destroys the message.
		return (int)pleioneSend(nullptr, message);
	}
}

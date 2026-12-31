#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif

#include <winsock2.h>
#include <ws2tcpip.h>
#include <Windows.h>
#include <shellapi.h>

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <sstream>

#include <imgui.h>
#include <json.hpp>
#include "../Dependencies/miniz/miniz.h"
#include <FunctionHook.hpp>
#include <Scan.hpp>
#include <String.hpp>

#include "GroundDrawing.hpp"
#include "Log.hpp"
#include "MabiCharSim.hpp"

#pragma comment(lib, "shell32.lib")
#pragma comment(lib, "ws2_32.lib")

using namespace std;
using nlohmann::json;

namespace kanan {
    static MabiCharSim* g_mabiCharSim{ nullptr };

    namespace {
        constexpr wchar_t PAGE_NAME[] = L"MabiCharSim_Standalone.html";
        constexpr uint16_t SIM_PORT = 47391;

        // Verified MabiPro G13 client offsets (from g13decomp/mabipro Pleione & Standard):
        constexpr uintptr_t kCharGetParamSlot   = 0x38;  // 606.1: was 0x50; ICharacter::GetParameter()
        constexpr uintptr_t kCharGetInvSlot     = 0x3C;  // 606.1: was 0x54; ICharacter::GetInventory()
        constexpr uintptr_t kCharParamOff       = 0x88;  // pleione::CCharacter::parameter (IParameter*)
        constexpr uintptr_t kCharActionOff      = 0x8C;  // pleione::CCharacter::action (CAction*)
        constexpr uintptr_t kCharRenderEntryOff = 0x198; // pleione::CCharacter::renderEntry
        constexpr uintptr_t kCharAppearanceOff  = 0x19C; // pleione::CCharacter::equipment
        constexpr uintptr_t kActionCharOff      = 0x40;  // pleione::CAction::character (CCharacter*)
        constexpr uintptr_t kActionScaleOff     = 0xA0;  // pleione::CAction::m_scale (float, CAction::SetScale @ 638f701f)
        constexpr uintptr_t kRenderEntryCharOff = 0x04;  // pleione::CCharacterRenderEntry::character (FUN_6380bc00)
        constexpr uintptr_t kEquipOwnerCharOff  = 0x04;  // pleione::CEquipment::owner (FUN_638ea705)
        constexpr uintptr_t kInvWeaponSetOff    = 0x20;  // core::IInventory::activeWeaponSet (uint32_t, 0 or 1)

        // Pleione.dll appearance, animation, movement & actor functions resolved dynamically via AOB scans
        // (verified against C:\Nexon\MabiPro\Pleione.dll and npcclient PleioneD.dll).
        struct PleioneFns {
            bool resolved{ false };
            uintptr_t rebuildActor{ 0 };           // CCharacter::RebuildActor (thiscall, ret)
            uintptr_t getMotionPath{ 0 };          // GetMotionPath (cdecl, ret)
            uintptr_t getStandingMotion{ 0 };      // CAction::GetStandingMotionName (thiscall, ret 8)
            uintptr_t prepareDefaultMotion{ 0 };   // CAction::PrepareDefaultMotion (thiscall, ret 8)
            uintptr_t getItemMeshName{ 0 };        // GetItemMeshName (cdecl, ret)
            uintptr_t detachAllPockets{ 0 };       // CEquipment::DetachAllPockets (thiscall, ret)
            uintptr_t updateWeaponSlots{ 0 };      // CEquipment::UpdateWeaponSlots (thiscall, ret 4)
            uintptr_t rebuildPockets{ 0 };         // CEquipment::RebuildPockets (thiscall, ret)
            uintptr_t setWeaponSet{ 0 };           // CEquipment::SetWeaponSet (thiscall, ret 4)
            uintptr_t updateEmblems{ 0 };          // CEquipment::UpdateEmblems (thiscall, ret)
            uintptr_t setEyeMouth{ 0 };            // CCharacterRenderEntry::SetEyeMouth (thiscall, ret 8)
            uintptr_t getDefaultBodyMesh{ 0 };     // CCharacterRenderEntry::GetDefaultBodyMesh (thiscall, ret 4)
            uintptr_t getRightHandItemDBDesc{ 0 }; // CCharacter::GetRightHandItemDBDesc (thiscall, ret)
            uintptr_t getLeftHandItemDBDesc{ 0 };  // CCharacter::GetLeftHandItemDBDesc (thiscall, ret)
            uintptr_t setEyeColor{ 0 };            // CCharacterRenderEntry::SetEyeColor (thiscall, ret 4)
            uintptr_t setSkinColor{ 0 };           // CCharacterRenderEntry::SetSkinColor (thiscall, ret 4)
            uintptr_t setScale{ 0 };               // CCharacterRenderEntry::SetScale (thiscall, ret 10)
            uintptr_t moveRun{ 0 };                // CAction::MoveRun (thiscall, ret 14)
            uintptr_t moveWalk{ 0 };               // CAction::MoveWalk (thiscall, ret 14)
        };

        PleioneFns g_pleioneFns{};

        // SetEyeColor and SetSkinColor share an identical body except for the pushed property
        // name ("e" vs "skin") and the final field store ([esi+0x34] vs [esi+0x35] in 605; the
        // render-entry fields moved 0x40/0x41 -> 0x34/0x35). Scan their unique tails and walk
        // backward to the EH prolog ("6A <frame> B8 .. E8 .. 8B D9|8B F1").
        uintptr_t findColorSetterPrologue(uintptr_t tailAddr) {
            if (tailAddr < 0x140) return 0;
            const auto* base = reinterpret_cast<const uint8_t*>(tailAddr);
            // "6A <frame> B8 <handler> E8 <__EH_prolog3> 8B D9|8B F1" (the frame size and the
            // this-register vary between builds: 6A 08 / 8B D9 in 604, 6A 04 / 8B F1 in 605).
            for (int back = 0x40; back <= 0x140; ++back) {
                const uint8_t* p = base - back;
                if (p[0] == 0x6A && p[2] == 0xB8 &&
                    p[7] == 0xE8 && p[12] == 0x8B && (p[13] == 0xD9 || p[13] == 0xF1)) {
                    return tailAddr - static_cast<uintptr_t>(back);
                }
            }
            return 0;
        }

        void resolvePleioneFns() {
            if (g_pleioneFns.resolved) return;
            if (GetModuleHandleA("Pleione.dll") == nullptr) return;
            g_pleioneFns.resolved = true;

            auto opt = [](std::optional<uintptr_t> v) -> uintptr_t { return v ? *v : 0; };

            g_pleioneFns.rebuildActor           = opt(scan("Pleione.dll", "6A ? B8 ? ? ? ? E8 ? ? ? ? 8B F1 83 BE ? ? ? ? 00 0F 84 ? ? ? ? 8B 8E ? ? ? ?"));
            g_pleioneFns.getMotionPath          = opt(scan("Pleione.dll", "55 8B EC 51 FF 75 18 8B 4D 0C FF 75 14 83 65 ? 00 FF 75 10 E8 ? ? ? ? 8B 4D 0C 48 F7 D8 1A C0 FE C0"));
            if (!g_pleioneFns.getMotionPath)
                g_pleioneFns.getMotionPath      = opt(scan("Pleione.dll", "55 8B EC 51 8B 4D 0C 83 65 FC 00 E8"));
            g_pleioneFns.getStandingMotion      = opt(scan("Pleione.dll", "6A ? B8 ? ? ? ? E8 ? ? ? ? 8B F9 33 DB 8D 4D ? 89 5D ? FF 15 ? ? ? ? 8B 47 ? 8B 88 ? ? ? ?"));
            if (!g_pleioneFns.getStandingMotion)
                g_pleioneFns.getStandingMotion  = opt(scan("Pleione.dll", "6A 10 B8 ? ? ? ? E8 ? ? ? ? 8B F1 33 FF 89 7D EC 8B 4E 40 FF 15"));
            // The vtable slot after FF 90 moved between builds (0x94 in 605.0, 0x80 in 606.1): wildcarded.
            g_pleioneFns.prepareDefaultMotion   = opt(scan("Pleione.dll", "6A ? B8 ? ? ? ? E8 ? ? ? ? 8B F1 E8 ? ? ? ? 84 C0 0F 84 ? ? ? ? 8B 06 8B CE FF 90 ? ? ? ? 83 F8 15"));
            g_pleioneFns.getItemMeshName        = opt(scan("Pleione.dll", "6A ? B8 ? ? ? ? E8 ? ? ? ? 83 65 ? 00 8B 35 ? ? ? ? 8D 4D ? FF D6 FF 75 ? 8B 0D ? ? ? ?"));
            g_pleioneFns.detachAllPockets       = opt(scan("Pleione.dll", "56 57 8B F9 33 F6 56 8B CF E8 ? ? ? ? 46 83 FE 11 72 F2"));
            g_pleioneFns.updateWeaponSlots      = opt(scan("Pleione.dll", "6A ? B8 ? ? ? ? E8 ? ? ? ? 8B F1 89 75 ? 8B 46 04"));
            if (!g_pleioneFns.updateWeaponSlots)
                g_pleioneFns.updateWeaponSlots  = opt(scan("Pleione.dll", "6A 2C B8 ? ? ? ? E8 ? ? ? ? 8B F1 89 75 E8 8B 46 04"));
            g_pleioneFns.rebuildPockets         = opt(scan("Pleione.dll", "6A ? B8 ? ? ? ? E8 ? ? ? ? 8B D9 8B 35 ? ? ? ? 33 FF 51 8B"));
            g_pleioneFns.setWeaponSet           = opt(scan("Pleione.dll", "6A ? B8 ? ? ? ? E8 ? ? ? ? 8B F1 0F B6 45 08 39 86 ? ? ? ?"));
            g_pleioneFns.updateEmblems          = opt(scan("Pleione.dll", "6A ? B8 ? ? ? ? E8 ? ? ? ? 8B F1 68 8C 00 00 00"));
            if (!g_pleioneFns.updateEmblems)
                g_pleioneFns.updateEmblems      = opt(scan("Pleione.dll", "6A 1C B8 ? ? ? ? E8 ? ? ? ? 8B F1 68 8C 00 00 00"));
            g_pleioneFns.setEyeMouth            = opt(scan("Pleione.dll", "8A 44 24 04 88 41 36 8A 44 24 08 6A 00 88 41 37"));
            g_pleioneFns.getDefaultBodyMesh     = opt(scan("Pleione.dll", "6A ? B8 ? ? ? ? E8 ? ? ? ? 8B F9 8B 47 04 8B 88 ? ? ? ? 83"));
            g_pleioneFns.getRightHandItemDBDesc = opt(scan("Pleione.dll", "56 8B F1 8B 8E ? ? ? ? 6A 53 FF 15 ? ? ? ? 84 C0 74 04 33 C0 5E C3 57 68 BA"));
            g_pleioneFns.getLeftHandItemDBDesc  = opt(scan("Pleione.dll", "56 8B F1 8B 8E ? ? ? ? 6A 53 FF 15 ? ? ? ? 84 C0 74 04 33 C0 5E C3 68 BA 00"));
            if (auto tail = scan("Pleione.dll", "8D 4D 08 FF 15 ? ? ? ? 88 5E 34 E8 ? ? ? ? C2 04 00")) {
                g_pleioneFns.setEyeColor = findColorSetterPrologue(*tail);
            }
            if (auto tail = scan("Pleione.dll", "8D 4D 08 FF 15 ? ? ? ? 88 5E 35 E8 ? ? ? ? C2 04 00")) {
                g_pleioneFns.setSkinColor = findColorSetterPrologue(*tail);
            }
            g_pleioneFns.setScale               = opt(scan("Pleione.dll", "6A ? B8 ? ? ? ? E8 ? ? ? ? 8B D9 89 5D ? E8 ? ? ? ? 8B C8 E8 ? ? ? ?"));
            g_pleioneFns.moveRun                = opt(scan("Pleione.dll", "6A ? B8 ? ? ? ? E8 ? ? ? ? 8B F1 E8 ? ? ? ? 84 C0 0F 84 ? ? ? ? 8D 4D ? FF 15 ? ? ? ? 8B 3D ? ? ? ?"));
            g_pleioneFns.moveWalk               = opt(scan("Pleione.dll", "6A ? B8 ? ? ? ? E8 ? ? ? ? 8B F1 33 FF 89 7D ? E8 ? ? ? ? 84 C0"));
        }

        // Verified Pleione.dll CEquipment layout (FUN_638eb050, FUN_638eb35f, FUN_638e59ae, FUN_638ea705):
        constexpr uintptr_t kEquipPrimaryBaseOff = 0x08;  // 17 slots (0..16), stride 0x2C
        constexpr uintptr_t kEquipBackupBaseOff  = 0x2F4; // 17 backup slots (0..16), stride 0x2C
        constexpr uintptr_t kEquipWeaponSetOff   = 0x5E0; // uint32_t active weapon set (0 or 1)
        constexpr size_t    kEquipSlotStride     = 0x2C;
        constexpr size_t    kEquipSlotCount      = 17;    // slots 0..16 (0x11)

        // Verified core::IParameterBase2 offsets (disassembled from Standard.dll exports):
        constexpr uintptr_t kParamNameOff         = 0x14;  // esl::CStringT<wchar_t>
        constexpr uintptr_t kParamTypeOff         = 0x38;  // uint32_t race ID
        constexpr uintptr_t kParamSkinColorOff    = 0x44;  // uint8_t
        constexpr uintptr_t kParamEyeTypeOff      = 0x4C;  // uint8_t
        constexpr uintptr_t kParamEyeColorOff     = 0x54;  // uint8_t
        constexpr uintptr_t kParamMouthTypeOff    = 0x5C;  // uint8_t
        constexpr uintptr_t kParamScaleHeightOff  = 0x7C;  // float
        constexpr uintptr_t kParamScaleFatnessOff = 0x88;  // float
        constexpr uintptr_t kParamScaleUpperOff   = 0x94;  // float
        constexpr uintptr_t kParamScaleLowerOff   = 0xA0;  // float
        constexpr uintptr_t kParamWeaponSetOff    = 0xE4;  // uint8_t
        constexpr uintptr_t kParamAgeOff          = 0x1FC; // uint16_t

        // Verified core::IItem offsets:
        constexpr uintptr_t kItemDbClassIdOff     = 0x0C;  // uint32_t
        constexpr uintptr_t kItemColorOff         = 0x10;  // uint32_t[3]

        using GetPtrFn            = void*(__thiscall*)(void* obj);
        using FindItemInstanceFn  = void*(__thiscall*)(void* inv, uint32_t pocket, uint32_t x, uint32_t y);
        using GetItemDescFn       = void*(__thiscall*)(void* descMgr, uint32_t itemClassId);
        using StringContentFn     = const wchar_t*(__thiscall*)(const void* str);
        using ParamU16Fn          = uint16_t(__thiscall*)(void* param);
        using CharFloatFn         = float(__thiscall*)(void* character);
        using VoidThisFn          = void(__thiscall*)(void* obj);
        using U32ThisFn           = void(__thiscall*)(void* obj, uint32_t arg);
        using PrepareMotionFn     = void(__thiscall*)(void* action, uint32_t blendMs, char flag);

        struct GameExports {
            bool resolved{ false };
            FindItemInstanceFn findItemInstance{ nullptr };
            GetItemDescFn getItemDescription{ nullptr };
            StringContentFn stringContent{ nullptr };
            ParamU16Fn getAppearanceAge{ nullptr };
            CharFloatFn getWalkSpeed{ nullptr };
            CharFloatFn getRunSpeed{ nullptr };
        };

        static GameExports g_exp{};

        void resolveExports() {
            if (g_exp.resolved) return;
            g_exp.resolved = true;

            auto standard = GetModuleHandleA("Standard.dll");
            auto esl = GetModuleHandleA("ESL.dll");

            if (standard != nullptr) {
                g_exp.findItemInstance = (FindItemInstanceFn)GetProcAddress(
                    standard, "?FindItemInstance@IInventory@core@@QBEPAVIItem@2@KKK@Z");
                g_exp.getItemDescription = (GetItemDescFn)GetProcAddress(
                    standard, "?GetItemDescription@CItemDescription@core@@QAEPBUSItemDBDesc@@K@Z");
                g_exp.getAppearanceAge = (ParamU16Fn)GetProcAddress(
                    standard, "?GetAppearanceAge@IParameterBase2@core@@QBEGXZ");
                if (!g_exp.getAppearanceAge)
                    g_exp.getAppearanceAge = (ParamU16Fn)GetProcAddress(
                        standard, "?GetAge@IParameterBase2@core@@QBEGXZ");
                if (!g_exp.getAppearanceAge)
                    g_exp.getAppearanceAge = (ParamU16Fn)GetProcAddress(
                        standard, "?GetAppearanceAge@IParameter@core@@QBEGXZ");
                g_exp.getWalkSpeed = (CharFloatFn)GetProcAddress(
                    standard, "?GetWalkSpeed@ICharacter@core@@QBEMXZ");
                g_exp.getRunSpeed = (CharFloatFn)GetProcAddress(
                    standard, "?GetRunSpeed@ICharacter@core@@QBEMXZ");
            }

            if (esl != nullptr) {
                g_exp.stringContent = (StringContentFn)GetProcAddress(
                    esl, "?GetSafeContent@?$CStringT@_WVunicode_string_trait@esl@@Vunicode_string_implement@2@@esl@@QBEPB_WXZ");
            }
        }

        wstring folderOf(const wstring& path) {
            auto pos = path.find_last_of(L"\\/");
            return pos == wstring::npos ? L"" : path.substr(0, pos + 1);
        }

        wstring gameFolder() {
            wchar_t exe[MAX_PATH]{};
            GetModuleFileNameW(nullptr, exe, MAX_PATH);
            return folderOf(exe);
        }

        wstring kananFolder() {
            HMODULE module{};
            if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                (LPCWSTR)&kananFolder, &module)) {
                return L"";
            }
            wchar_t path[MAX_PATH]{};
            GetModuleFileNameW(module, path, MAX_PATH);
            return folderOf(path);
        }

        bool openInExplorer(const wstring& target) {
            wchar_t windows[MAX_PATH]{};
            auto length = GetWindowsDirectoryW(windows, MAX_PATH);
            auto explorer = (length > 0 && length < MAX_PATH ? wstring{ windows } + L"\\" : wstring{}) + L"explorer.exe";
            auto quoted = L"\"" + target + L"\"";
            auto result = (intptr_t)ShellExecuteW(nullptr, L"open", explorer.c_str(), quoted.c_str(), nullptr, SW_SHOWNORMAL);
            log("[MabiCharSim] Opening %S: %d", target.c_str(), (int)result);
            return result > 32;
        }

        // Convert inventory pocket ID -> verified Pleione CEquipment slot index (0..16, FUN_638e5724).
        // Strict 1:1 mapping for Weapon Set 1 (10/12/14) and Set 2 (11/13/15) so both sets coexist
        // cleanly and swap natively on W press without colliding.
        int pocketToEquipSlot(int pocket) {
            switch (pocket) {
            case 3:  return 6;  // Face
            case 4:  return 7;  // Hair
            case 5:
            case 43: return 1;  // Clothes / Armor
            case 6:
            case 44: return 4;  // Gloves
            case 7:
            case 45: return 5;  // Shoes
            case 8:
            case 46: return 2;  // Head / Hat
            case 9:
            case 47: return 8;  // Robe / Wings
            case 10: return 10; // Weapon Set 1 Right Hand
            case 11: return 11; // Weapon Set 2 Right Hand
            case 12:
            case 14: return 12; // Weapon Set 1 Left Hand / Shield / Magazine
            case 13:
            case 15: return 13; // Weapon Set 2 Left Hand / Shield / Magazine
            case 16:
            case 48: return 15; // Accessory 1 / Face Accessory
            case 17: return 16; // Accessory 2
            default: return -1;
            }
        }

        bool isReadablePtr(uintptr_t addr, size_t len) {
            if (addr < 0x10000 || addr > 0x7FFF0000) return false;
            MEMORY_BASIC_INFORMATION mbi{};
            if (VirtualQuery((LPCVOID)addr, &mbi, sizeof(mbi)) == 0) return false;
            if (mbi.State != MEM_COMMIT) return false;
            DWORD p = mbi.Protect & 0xFF;
            if (p == PAGE_NOACCESS || p == PAGE_EXECUTE) return false;
            uintptr_t regionEnd = (uintptr_t)mbi.BaseAddress + mbi.RegionSize;
            return addr + len <= regionEnd;
        }

        bool isWritablePtr(uintptr_t addr, size_t len) {
            if (addr < 0x10000 || addr > 0x7FFF0000) return false;
            MEMORY_BASIC_INFORMATION mbi{};
            if (VirtualQuery((LPCVOID)addr, &mbi, sizeof(mbi)) == 0) return false;
            if (mbi.State != MEM_COMMIT) return false;
            DWORD p = mbi.Protect & 0xFF;
            bool rw = (p == PAGE_READWRITE || p == PAGE_WRITECOPY || p == PAGE_EXECUTE_READWRITE || p == PAGE_EXECUTE_WRITECOPY);
            if (!rw) return false;
            uintptr_t regionEnd = (uintptr_t)mbi.BaseAddress + mbi.RegionSize;
            return addr + len <= regionEnd;
        }

        // MT19937 XOR decryption for Mabinogi .pack entries (exact same seed formula as MabiWiki).
        void mtXor(uint8_t* data, size_t len, uint32_t seed) {
            uint32_t mt[624];
            mt[0] = ((seed << 7) ^ 0xA9C36DE1u);
            for (int i = 1; i < 624; ++i) {
                uint32_t p = mt[i - 1] ^ (mt[i - 1] >> 30);
                mt[i] = 1812433253u * p + (uint32_t)i;
            }
            int k = 624;
            for (size_t o = 0; o < len; ++o) {
                if (k >= 624) {
                    for (int i = 0; i < 624; ++i) {
                        uint32_t y = (mt[i] & 0x80000000u) | (mt[(i + 1) % 624] & 0x7FFFFFFFu);
                        mt[i] = mt[(i + 397) % 624] ^ (y >> 1) ^ ((y & 1u) ? 0x9908B0DFu : 0u);
                    }
                    k = 0;
                }
                uint32_t y = mt[k++];
                y ^= (y >> 11);
                y ^= (y << 7) & 0x9D2C5680u;
                y ^= (y << 15) & 0xEFC60000u;
                y ^= (y >> 18);
                data[o] ^= (uint8_t)(y & 0xFFu);
            }
        }

        string urlDecode(const string& in) {
            string out;
            out.reserve(in.size());
            for (size_t i = 0; i < in.size(); ++i) {
                if (in[i] == '%' && i + 2 < in.size()) {
                    auto hexVal = [](char c) -> int {
                        if (c >= '0' && c <= '9') return c - '0';
                        if (c >= 'a' && c <= 'f') return c - 'a' + 10;
                        if (c >= 'A' && c <= 'F') return c - 'A' + 10;
                        return -1;
                    };
                    int hi = hexVal(in[i + 1]), lo = hexVal(in[i + 2]);
                    if (hi >= 0 && lo >= 0) {
                        out.push_back((char)((hi << 4) | lo));
                        i += 2;
                        continue;
                    }
                }
                out.push_back(in[i] == '+' ? ' ' : in[i]);
            }
            return out;
        }

        string lowerSlashes(string s) {
            for (char& c : s) {
                if (c == '\\') c = '/';
                else if (c >= 'A' && c <= 'Z') c = (char)(c + 32);
            }
            return s;
        }

        bool sendAll(SOCKET sock, const char* data, size_t len) {
            size_t sent = 0;
            while (sent < len) {
                int n = send(sock, data + sent, (int)min<size_t>(len - sent, 65536), 0);
                if (n <= 0) return false;
                sent += (size_t)n;
            }
            return true;
        }

        void sendResponse(SOCKET sock, int code, const char* statusText, const char* contentType, const void* body, size_t bodyLen) {
            char hdr[640];
            int n = sprintf_s(hdr,
                "HTTP/1.1 %d %s\r\n"
                "Content-Type: %s\r\n"
                "Content-Length: %zu\r\n"
                "Access-Control-Allow-Origin: *\r\n"
                "Access-Control-Allow-Methods: GET, POST, OPTIONS\r\n"
                "Access-Control-Allow-Headers: Content-Type\r\n"
                "Access-Control-Allow-Private-Network: true\r\n"
                "Cache-Control: no-store\r\n"
                "Connection: close\r\n\r\n",
                code, statusText, contentType, bodyLen);
            if (n > 0) sendAll(sock, hdr, (size_t)n);
            if (body && bodyLen > 0) sendAll(sock, (const char*)body, bodyLen);
        }

        void sendJson(SOCKET sock, int code, const char* statusText, const string& body) {
            sendResponse(sock, code, statusText, "application/json; charset=utf-8", body.data(), body.size());
        }

        // SEH helper to safely read live character parameters & equipped items on the main thread.
        struct RawItemRead {
            int pocket;
            uint32_t id;
            uint32_t colors[3];
        };

        struct RawSnapshotRead {
            bool ok{ false };
            uint64_t entityId{ 0 };
            wchar_t name[128]{};
            uint32_t raceId{ 0 };
            uint16_t age{ 17 };
            uint8_t skinColor{ 16 };
            uint8_t eyeType{ 0 };
            uint8_t eyeColor{ 0 };
            uint8_t mouthType{ 0 };
            uint8_t weaponSet{ 0 };
            float scaleHeight{ 1.0f };
            float scaleFatness{ 1.0f };
            float scaleUpper{ 1.0f };
            float scaleLower{ 1.0f };
            RawItemRead items[24]{};
            int itemCount{ 0 };
        };

        bool readCharacterUnsafe(void* character, uint64_t entityId, RawSnapshotRead& out) {
            __try {
                if (character == nullptr) return false;
                auto vtable = *(uintptr_t**)character;
                if (vtable == nullptr) return false;

                auto getParam = (GetPtrFn)vtable[kCharGetParamSlot / 4];
                auto getInv = (GetPtrFn)vtable[kCharGetInvSlot / 4];
                if (getParam == nullptr) return false;

                auto param = (uintptr_t)getParam(character);
                if (param == 0) return false;

                out.entityId = entityId;
                out.raceId = *(uint32_t*)(param + kParamTypeOff);
                out.skinColor = *(uint8_t*)(param + kParamSkinColorOff);
                out.eyeType = *(uint8_t*)(param + kParamEyeTypeOff);
                out.eyeColor = *(uint8_t*)(param + kParamEyeColorOff);
                out.mouthType = *(uint8_t*)(param + kParamMouthTypeOff);
                out.scaleHeight = *(float*)(param + kParamScaleHeightOff);
                out.scaleFatness = *(float*)(param + kParamScaleFatnessOff);
                out.scaleUpper = *(float*)(param + kParamScaleUpperOff);
                out.scaleLower = *(float*)(param + kParamScaleLowerOff);
                uint8_t paramWs = *(uint8_t*)(param + kParamWeaponSetOff);
                out.weaponSet = paramWs <= 1 ? paramWs : 0;

                if (g_exp.getAppearanceAge != nullptr) {
                    out.age = g_exp.getAppearanceAge((void*)param);
                }
                else {
                    out.age = *(uint16_t*)(param + kParamAgeOff);
                }

                if (g_exp.stringContent != nullptr) {
                    auto wname = g_exp.stringContent((const void*)(param + kParamNameOff));
                    if (wname != nullptr) {
                        wcsncpy_s(out.name, 128, wname, _TRUNCATE);
                    }
                }

                if (getInv != nullptr && g_exp.findItemInstance != nullptr) {
                    auto inv = getInv(character);
                    if (inv != nullptr) {
                        uint32_t invWs = *(uint32_t*)((uintptr_t)inv + kInvWeaponSetOff);
                        if (invWs <= 1) {
                            out.weaponSet = (uint8_t)invWs;
                        }

                        auto readPocket = [&](uint32_t pocket, int logicalPocket) -> bool {
                            auto item = (uintptr_t)g_exp.findItemInstance(inv, pocket, 0, 0);
                            if (item == 0) return false;
                            uint32_t dbId = *(uint32_t*)(item + kItemDbClassIdOff);
                            if (dbId == 0) return false;
                            if (out.itemCount >= 24) return true;
                            auto& dst = out.items[out.itemCount++];
                            dst.pocket = logicalPocket;
                            dst.id = dbId;
                            dst.colors[0] = *(uint32_t*)(item + kItemColorOff + 0);
                            dst.colors[1] = *(uint32_t*)(item + kItemColorOff + 4);
                            dst.colors[2] = *(uint32_t*)(item + kItemColorOff + 8);
                            return true;
                        };

                        readPocket(3, 3); // Face
                        readPocket(4, 4); // Hair

                        // Prefer Style Tab item when present (pockets 43..47 -> 5..9), else normal equip pocket
                        if (!readPocket(43, 5)) readPocket(5, 5);
                        if (!readPocket(44, 6)) readPocket(6, 6);
                        if (!readPocket(45, 7)) readPocket(7, 7);
                        if (!readPocket(46, 8)) readPocket(8, 8);
                        if (!readPocket(47, 9)) readPocket(9, 9);

                        // Weapon Set 1 (Right: 10, Left/Shield: 12 else Magazine/Arrows: 14)
                        readPocket(10, 10);
                        if (!readPocket(12, 12)) readPocket(14, 12);

                        // Weapon Set 2 (Right: 11, Left/Shield: 13 else Magazine/Arrows: 15)
                        readPocket(11, 11);
                        if (!readPocket(13, 13)) readPocket(15, 13);

                        readPocket(48, 48); // Face Accessory
                        readPocket(90, 90); // Tail
                    }
                }

                out.ok = true;
                return true;
            }
            __except (EXCEPTION_EXECUTE_HANDLER) {
                return false;
            }
        }

        struct RawEquipSlotPod {
            uint8_t active;
            uint32_t itemClassId;
            uint8_t isTwoHand;
            uint8_t isUsingC4Layer;
            uint32_t extraParam;
            uint8_t extraFlag;
            uint32_t colors[3];
            uint8_t attached;
        };

        void readEquipSlotPod(uintptr_t slotPtr, RawEquipSlotPod& out) {
            out.active         = *(uint8_t*)(slotPtr + 0x00);
            out.itemClassId    = *(uint32_t*)(slotPtr + 0x04);
            out.isTwoHand      = *(uint8_t*)(slotPtr + 0x08);
            out.isUsingC4Layer = *(uint8_t*)(slotPtr + 0x09);
            out.extraParam     = *(uint32_t*)(slotPtr + 0x0C);
            out.extraFlag      = *(uint8_t*)(slotPtr + 0x10);
            out.colors[0]      = *(uint32_t*)(slotPtr + 0x14);
            out.colors[1]      = *(uint32_t*)(slotPtr + 0x18);
            out.colors[2]      = *(uint32_t*)(slotPtr + 0x1C);
            out.attached       = *(uint8_t*)(slotPtr + 0x20);
        }

        void writeEquipSlotPod(uintptr_t slotPtr, const RawEquipSlotPod& in) {
            *(uint8_t*)(slotPtr + 0x00)  = in.active;
            *(uint32_t*)(slotPtr + 0x04) = in.itemClassId;
            *(uint8_t*)(slotPtr + 0x08)  = in.isTwoHand;
            *(uint8_t*)(slotPtr + 0x09)  = in.isUsingC4Layer;
            *(uint32_t*)(slotPtr + 0x0C) = in.extraParam;
            *(uint8_t*)(slotPtr + 0x10)  = in.extraFlag;
            *(uint32_t*)(slotPtr + 0x14) = in.colors[0];
            *(uint32_t*)(slotPtr + 0x18) = in.colors[1];
            *(uint32_t*)(slotPtr + 0x1C) = in.colors[2];
            *(uint8_t*)(slotPtr + 0x20)  = in.attached;
        }

        bool snapshotEquipSlotsUnsafe(uintptr_t appearance, RawEquipSlotPod primaryOut[17], RawEquipSlotPod backupOut[17]) {
            __try {
                uintptr_t pBase = appearance + kEquipPrimaryBaseOff;
                uintptr_t bBase = appearance + kEquipBackupBaseOff;
                if (!isWritablePtr(pBase, kEquipSlotCount * kEquipSlotStride)) return false;
                if (!isWritablePtr(bBase, kEquipSlotCount * kEquipSlotStride)) return false;
                for (size_t s = 0; s < kEquipSlotCount; ++s) {
                    readEquipSlotPod(pBase + s * kEquipSlotStride, primaryOut[s]);
                    readEquipSlotPod(bBase + s * kEquipSlotStride, backupOut[s]);
                }
                return true;
            }
            __except (EXCEPTION_EXECUTE_HANDLER) {
                return false;
            }
        }

        bool writeEquipSlotsUnsafe(uintptr_t appearance, const RawEquipSlotPod primaryIn[17], const RawEquipSlotPod* backupIn) {
            __try {
                uintptr_t pBase = appearance + kEquipPrimaryBaseOff;
                uintptr_t bBase = appearance + kEquipBackupBaseOff;
                if (!isWritablePtr(pBase, kEquipSlotCount * kEquipSlotStride)) return false;
                bool hasBackup = isWritablePtr(bBase, kEquipSlotCount * kEquipSlotStride);
                for (size_t s = 0; s < kEquipSlotCount; ++s) {
                    writeEquipSlotPod(pBase + s * kEquipSlotStride, primaryIn[s]);
                    if (hasBackup) {
                        writeEquipSlotPod(bBase + s * kEquipSlotStride, backupIn ? backupIn[s] : primaryIn[s]);
                    }
                }
                return true;
            }
            __except (EXCEPTION_EXECUTE_HANDLER) {
                return false;
            }
        }

        void callDetachAllPocketsUnsafe(void* appearance) {
            if (g_pleioneFns.detachAllPockets == 0) return;
            __try {
                auto fn = (VoidThisFn)g_pleioneFns.detachAllPockets;
                fn(appearance);
            }
            __except (EXCEPTION_EXECUTE_HANDLER) {}
        }

        void callRebuildActorUnsafe(void* character) {
            if (g_pleioneFns.rebuildActor == 0) return;
            __try {
                auto fn = (VoidThisFn)g_pleioneFns.rebuildActor;
                fn(character);
            }
            __except (EXCEPTION_EXECUTE_HANDLER) {}
        }

        void callRebuildPocketsUnsafe(void* appearance) {
            if (g_pleioneFns.rebuildPockets == 0) return;
            __try {
                auto fn = (VoidThisFn)g_pleioneFns.rebuildPockets;
                fn(appearance);
            }
            __except (EXCEPTION_EXECUTE_HANDLER) {}
        }

        void callUpdateEmblemsUnsafe(void* appearance) {
            if (g_pleioneFns.updateEmblems == 0) return;
            __try {
                auto fn = (VoidThisFn)g_pleioneFns.updateEmblems;
                fn(appearance);
            }
            __except (EXCEPTION_EXECUTE_HANDLER) {}
        }

        void callUpdateWeaponSlotsUnsafe(void* appearance, uint32_t slot) {
            if (g_pleioneFns.updateWeaponSlots == 0) return;
            __try {
                auto fn = (U32ThisFn)g_pleioneFns.updateWeaponSlots;
                fn(appearance, slot);
            }
            __except (EXCEPTION_EXECUTE_HANDLER) {}
        }

        void callRefreshRenderEntryAppearanceUnsafe(uintptr_t character) {
            __try {
                auto renderEntry = *(void**)(character + kCharRenderEntryOff);
                if (renderEntry == nullptr) return;
                auto vtable = *(uintptr_t**)renderEntry;
                if (vtable == nullptr) return;
                // vtable[3] (+0x0C) = FUN_6393849a: skin color, eye color, eye/mouth type, body scales
                auto refreshAll = (VoidThisFn)vtable[3];
                if (refreshAll != nullptr) refreshAll(renderEntry);
            }
            __except (EXCEPTION_EXECUTE_HANDLER) {}
        }

        void callRefreshRenderEntryWeaponsUnsafe(uintptr_t character) {
            __try {
                auto renderEntry = *(void**)(character + kCharRenderEntryOff);
                if (renderEntry == nullptr) return;
                auto vtable = *(uintptr_t**)renderEntry;
                if (vtable == nullptr) return;
                // vtable[18] (+0x48) = FUN_6393612b: weapon/handtool pose refresh
                auto refreshWeapons = (VoidThisFn)vtable[18];
                if (refreshWeapons != nullptr) refreshWeapons(renderEntry);
            }
            __except (EXCEPTION_EXECUTE_HANDLER) {}
        }

        void callPrepareDefaultMotionUnsafe(uintptr_t character) {
            if (g_pleioneFns.prepareDefaultMotion == 0) return;
            __try {
                auto action = *(void**)(character + kCharActionOff);
                if (action == nullptr) return;
                auto fn = (PrepareMotionFn)g_pleioneFns.prepareDefaultMotion;
                fn(action, 200u, 0);
            }
            __except (EXCEPTION_EXECUTE_HANDLER) {}
        }

        bool getParamAndAppearanceUnsafe(uintptr_t character, uintptr_t& outParam, uintptr_t& outAppearance) {
            __try {
                auto vtable = *(uintptr_t**)character;
                auto getParam = (GetPtrFn)vtable[kCharGetParamSlot / 4];
                outParam = getParam ? (uintptr_t)getParam((void*)character) : 0;
                outAppearance = *(uintptr_t*)(character + kCharAppearanceOff);
                return true;
            }
            __except (EXCEPTION_EXECUTE_HANDLER) {
                outParam = 0;
                outAppearance = 0;
                return false;
            }
        }

        // ==================================================================================
        // Visual-Only Disguise Hooks (Pleione.dll)
        // Keeps core::IParameterBase2 untouched as the real character so movement speed,
        // pet mounting, skills, UI, and server food/weight sync never break, while the
        // rendering/animation layer consistently displays the simulator's chosen look.
        // ==================================================================================

        struct AppliedVisuals {
            bool active{ false };
            uintptr_t characterPtr{ 0 };
            uintptr_t paramPtr{ 0 };
            bool hasRace{ false };
            uint32_t raceId{ 0 };
            bool hasSkin{ false };
            uint8_t skinColor{ 16 };
            bool hasEyeType{ false };
            uint8_t eyeType{ 0 };
            bool hasEyeColor{ false };
            uint8_t eyeColor{ 0 };
            bool hasMouthType{ false };
            uint8_t mouthType{ 0 };
            bool hasScales{ false };
            float scaleHeight{ 1.0f };
            float scaleFatness{ 1.0f };
            float scaleUpper{ 1.0f };
            float scaleLower{ 1.0f };
        };

        static AppliedVisuals g_applied{};
        static bool g_inSelfApply{ false };
        static bool g_inVisualMotionLookup{ false };
        static bool g_visualHooksInstalled{ false };

        static unique_ptr<FunctionHook> g_setScaleHook{};
        static unique_ptr<FunctionHook> g_getMotionPathHook{};
        static unique_ptr<FunctionHook> g_getStandingMotionHook{};
        static unique_ptr<FunctionHook> g_getItemMeshNameHook{};
        static unique_ptr<FunctionHook> g_getDefaultBodyMeshHook{};
        static unique_ptr<FunctionHook> g_rebuildActorHook{};
        static unique_ptr<FunctionHook> g_setSkinColorHook{};
        static unique_ptr<FunctionHook> g_setEyeColorHook{};
        static unique_ptr<FunctionHook> g_setEyeMouthHook{};
        static unique_ptr<FunctionHook> g_moveRunHook{};
        static unique_ptr<FunctionHook> g_moveWalkHook{};
        static unique_ptr<FunctionHook> g_setWeaponSetHook{};
        static unique_ptr<FunctionHook> g_getRightHandItemDBDescHook{};
        static unique_ptr<FunctionHook> g_getLeftHandItemDBDescHook{};

        void clearAppliedVisuals() {
            g_applied = AppliedVisuals{};
        }

        inline bool isAppliedChar(uintptr_t ch) {
            if (!g_applied.active || ch == 0 || ch != g_applied.characterPtr || g_applied.paramPtr == 0) {
                return false;
            }
            return *(uintptr_t*)(ch + kCharParamOff) == g_applied.paramPtr;
        }

        inline uintptr_t ownerCharOfRenderEntry(void* renderEntry) {
            return renderEntry ? *(uintptr_t*)((uintptr_t)renderEntry + kRenderEntryCharOff) : 0;
        }

        inline uintptr_t ownerCharOfAction(void* action) {
            return action ? *(uintptr_t*)((uintptr_t)action + kActionCharOff) : 0;
        }

        inline uintptr_t ownerCharOfEquip(void* equip) {
            return equip ? *(uintptr_t*)((uintptr_t)equip + kEquipOwnerCharOff) : 0;
        }

        // Temporarily swaps IParameterBase2::type (param + 0x38) strictly for the duration of a
        // Pleione visual/animation lookup. Naturally re-entrant (inner swap is a no-op when
        // already swapped) and exception-safe via RAII; never sets parameter dirty flags.
        struct ScopedVisualRaceSwap {
            uint32_t* typeField{ nullptr };
            uint32_t prevType{ 0 };
            bool swapped{ false };

            ScopedVisualRaceSwap(uintptr_t param, uint32_t targetRace, bool enabled) {
                if (!enabled || param == 0 || targetRace == 0) return;
                auto* ptr = (uint32_t*)(param + kParamTypeOff);
                uint32_t cur = *ptr;
                if (cur != targetRace) {
                    typeField = ptr;
                    prevType = cur;
                    *ptr = targetRace;
                    swapped = true;
                }
            }

            ~ScopedVisualRaceSwap() {
                if (swapped && typeField != nullptr) {
                    *typeField = prevType;
                }
            }

            ScopedVisualRaceSwap(const ScopedVisualRaceSwap&) = delete;
            ScopedVisualRaceSwap& operator=(const ScopedVisualRaceSwap&) = delete;
        };

        struct ScopedFlag {
            bool& flag;
            bool prev;
            explicit ScopedFlag(bool& f) : flag(f), prev(f) { flag = true; }
            ~ScopedFlag() { flag = prev; }
            ScopedFlag(const ScopedFlag&) = delete;
            ScopedFlag& operator=(const ScopedFlag&) = delete;
        };

        // CAction::MoveRun and MoveWalk drive client world movement via .ani root motion,
        // passing playSpeed = (1000.0 / *(float*)(action + 0xA0)) / buffDivisor to CAnimator.
        // Multiplying action+0xA0 by (disguisedSpeed / realSpeed) for the duration of MoveRun /
        // MoveWalk cancels the disguised .ani's baked stride velocity so world speed stays
        // exactly the real character's speed (and pet riding overwrites local_2c with the pet's
        // scale so mounted movement is unaffected).
        struct ScopedActionScaleRatio {
            float* scaleField{ nullptr };
            float prevScale{ 1.0f };
            bool adjusted{ false };

            ScopedActionScaleRatio(void* action, float ratio) {
                if (action == nullptr || ratio <= 0.1f || ratio >= 10.0f || fabsf(ratio - 1.0f) < 0.001f) {
                    return;
                }
                auto* ptr = (float*)((uintptr_t)action + kActionScaleOff);
                float cur = *ptr;
                if (cur > 0.01f) {
                    scaleField = ptr;
                    prevScale = cur;
                    *ptr = cur * ratio;
                    adjusted = true;
                }
            }

            ~ScopedActionScaleRatio() {
                if (adjusted && scaleField != nullptr) {
                    *scaleField = prevScale;
                }
            }

            ScopedActionScaleRatio(const ScopedActionScaleRatio&) = delete;
            ScopedActionScaleRatio& operator=(const ScopedActionScaleRatio&) = delete;
        };

        using SetScaleFn           = void(__thiscall*)(void* renderEntry, float h, float fat, float up, float lo);
        using GetMotionPathFn      = void*(__cdecl*)(void* outStr, void* character, uint32_t element, int index, void* extra);
        using GetStandingMotionFn  = void*(__thiscall*)(void* action, void* outStr, char isBattle);
        using GetItemMeshNameFn    = void*(__cdecl*)(void* outStr, void* character, uint32_t itemId);
        using GetDefaultBodyMeshFn = void*(__thiscall*)(void* renderEntry, void* outStr);
        using RebuildActorFn       = void*(__thiscall*)(void* character);
        using SetByteFn            = void(__thiscall*)(void* renderEntry, uint8_t value);
        using SetEyeMouthFn        = void(__thiscall*)(void* renderEntry, uint8_t eyeType, uint8_t mouthType);
        using MoveActionFn         = uint32_t(__thiscall*)(void* action, float x, float z, char report, char force, char checkCollision);
        using SetWeaponSetFn       = void(__thiscall*)(void* equip, uint8_t newSet);
        using GetItemDBDescFn      = void*(__thiscall*)(void* character);

        static void __fastcall hookSetScale(void* renderEntry, void* /*edx*/, float h, float fat, float up, float lo) {
            auto orig = (SetScaleFn)g_setScaleHook->getOriginal();
            if (isAppliedChar(ownerCharOfRenderEntry(renderEntry))) {
                if (g_applied.hasScales) {
                    h   = g_applied.scaleHeight;
                    fat = g_applied.scaleFatness;
                    up  = g_applied.scaleUpper;
                    lo  = g_applied.scaleLower;
                }
                ScopedVisualRaceSwap swap(g_applied.paramPtr, g_applied.raceId, g_applied.hasRace);
                orig(renderEntry, h, fat, up, lo);
                return;
            }
            orig(renderEntry, h, fat, up, lo);
        }

        static void* __cdecl hookGetMotionPath(void* outStr, void* character, uint32_t element, int index, void* extra) {
            auto orig = (GetMotionPathFn)g_getMotionPathHook->getOriginal();
            if (isAppliedChar((uintptr_t)character)) {
                ScopedFlag inMotion(g_inVisualMotionLookup);
                ScopedVisualRaceSwap swap(g_applied.paramPtr, g_applied.raceId, g_applied.hasRace);
                return orig(outStr, character, element, index, extra);
            }
            return orig(outStr, character, element, index, extra);
        }

        static void* __fastcall hookGetStandingMotion(void* action, void* /*edx*/, void* outStr, char isBattle) {
            auto orig = (GetStandingMotionFn)g_getStandingMotionHook->getOriginal();
            if (isAppliedChar(ownerCharOfAction(action))) {
                ScopedFlag inMotion(g_inVisualMotionLookup);
                ScopedVisualRaceSwap swap(g_applied.paramPtr, g_applied.raceId, g_applied.hasRace);
                return orig(action, outStr, isBattle);
            }
            return orig(action, outStr, isBattle);
        }

        static void* __cdecl hookGetItemMeshName(void* outStr, void* character, uint32_t itemId) {
            auto orig = (GetItemMeshNameFn)g_getItemMeshNameHook->getOriginal();
            if (isAppliedChar((uintptr_t)character)) {
                ScopedVisualRaceSwap swap(g_applied.paramPtr, g_applied.raceId, g_applied.hasRace);
                return orig(outStr, character, itemId);
            }
            return orig(outStr, character, itemId);
        }

        static void* __fastcall hookGetDefaultBodyMesh(void* renderEntry, void* /*edx*/, void* outStr) {
            auto orig = (GetDefaultBodyMeshFn)g_getDefaultBodyMeshHook->getOriginal();
            if (isAppliedChar(ownerCharOfRenderEntry(renderEntry))) {
                ScopedVisualRaceSwap swap(g_applied.paramPtr, g_applied.raceId, g_applied.hasRace);
                return orig(renderEntry, outStr);
            }
            return orig(renderEntry, outStr);
        }

        static void* __fastcall hookRebuildActor(void* character, void* /*edx*/) {
            auto orig = (RebuildActorFn)g_rebuildActorHook->getOriginal();
            if (isAppliedChar((uintptr_t)character)) {
                ScopedVisualRaceSwap swap(g_applied.paramPtr, g_applied.raceId, g_applied.hasRace);
                void* res = orig(character);
                if (!g_inSelfApply) {
                    // Re-apply disguised skin/eye/mouth/scales onto the newly rebuilt actor.
                    callRefreshRenderEntryAppearanceUnsafe((uintptr_t)character);
                }
                return res;
            }
            return orig(character);
        }

        static void __fastcall hookSetSkinColor(void* renderEntry, void* /*edx*/, uint8_t skin) {
            auto orig = (SetByteFn)g_setSkinColorHook->getOriginal();
            if (g_applied.hasSkin && isAppliedChar(ownerCharOfRenderEntry(renderEntry))) {
                skin = g_applied.skinColor;
            }
            orig(renderEntry, skin);
        }

        static void __fastcall hookSetEyeColor(void* renderEntry, void* /*edx*/, uint8_t eyeColor) {
            auto orig = (SetByteFn)g_setEyeColorHook->getOriginal();
            if (g_applied.hasEyeColor && isAppliedChar(ownerCharOfRenderEntry(renderEntry))) {
                eyeColor = g_applied.eyeColor;
            }
            orig(renderEntry, eyeColor);
        }

        static void __fastcall hookSetEyeMouth(void* renderEntry, void* /*edx*/, uint8_t eyeType, uint8_t mouthType) {
            auto orig = (SetEyeMouthFn)g_setEyeMouthHook->getOriginal();
            if (isAppliedChar(ownerCharOfRenderEntry(renderEntry))) {
                if (g_applied.hasEyeType)   eyeType   = g_applied.eyeType;
                if (g_applied.hasMouthType) mouthType = g_applied.mouthType;
            }
            orig(renderEntry, eyeType, mouthType);
        }

        static float computeDisguiseSpeedRatio(uintptr_t ch, CharFloatFn speedFn) {
            if (speedFn == nullptr || !g_applied.hasRace || g_applied.raceId == 0) return 1.0f;
            float realSpeed = speedFn((void*)ch);
            float visSpeed = realSpeed;
            {
                ScopedVisualRaceSwap swap(g_applied.paramPtr, g_applied.raceId, true);
                visSpeed = speedFn((void*)ch);
            }
            if (realSpeed > 1.0f && visSpeed > 1.0f) {
                return visSpeed / realSpeed;
            }
            return 1.0f;
        }

        static uint32_t __fastcall hookMoveRun(void* action, void* /*edx*/, float x, float z, char report, char force, char checkCollision) {
            auto orig = (MoveActionFn)g_moveRunHook->getOriginal();
            uintptr_t ch = ownerCharOfAction(action);
            if (g_applied.hasRace && isAppliedChar(ch)) {
                float ratio = computeDisguiseSpeedRatio(ch, g_exp.getRunSpeed);
                ScopedActionScaleRatio adj(action, ratio);
                return orig(action, x, z, report, force, checkCollision);
            }
            return orig(action, x, z, report, force, checkCollision);
        }

        static uint32_t __fastcall hookMoveWalk(void* action, void* /*edx*/, float x, float z, char report, char force, char checkCollision) {
            auto orig = (MoveActionFn)g_moveWalkHook->getOriginal();
            uintptr_t ch = ownerCharOfAction(action);
            if (g_applied.hasRace && isAppliedChar(ch)) {
                float ratio = computeDisguiseSpeedRatio(ch, g_exp.getWalkSpeed);
                ScopedActionScaleRatio adj(action, ratio);
                return orig(action, x, z, report, force, checkCollision);
            }
            return orig(action, x, z, report, force, checkCollision);
        }

        // Keep disguised race active during W weapon-set switches so FUN_638ea705 / FUN_638e78f4
        // apply Giant 1.3x weapon scaling and Giant 2H+shield behavior accurately across swaps.
        static void __fastcall hookSetWeaponSet(void* equip, void* /*edx*/, uint8_t newSet) {
            auto orig = (SetWeaponSetFn)g_setWeaponSetHook->getOriginal();
            if (isAppliedChar(ownerCharOfEquip(equip))) {
                ScopedVisualRaceSwap swap(g_applied.paramPtr, g_applied.raceId, g_applied.hasRace);
                orig(equip, newSet);
                return;
            }
            orig(equip, newSet);
        }

        static void* lookupSimulatedEquipWeaponDBDesc(uintptr_t ch, bool leftHand) {
            if (g_exp.getItemDescription == nullptr) return nullptr;
            uintptr_t equip = *(uintptr_t*)(ch + kCharAppearanceOff);
            if (equip == 0) return nullptr;
            uint32_t ws = *(uint32_t*)(equip + kEquipWeaponSetOff);
            size_t slot = leftHand ? (ws == 1 ? 13u : 12u) : (ws == 1 ? 11u : 10u);
            uintptr_t slotPtr = equip + kEquipPrimaryBaseOff + slot * kEquipSlotStride;
            uint8_t active = *(uint8_t*)(slotPtr + 0x00);
            uint32_t itemId = *(uint32_t*)(slotPtr + 0x04);
            if (active == 0 || itemId == 0) return nullptr;
            return g_exp.getItemDescription(nullptr, itemId);
        }

        // For the local player, Pleione's GetRightHandItemDBDesc / GetLeftHandItemDBDesc read IInventory
        // instead of CEquipment. Only during visual motion/stance lookups (g_inVisualMotionLookup), resolve
        // from CEquipment's active weapon set so Set 1 & Set 2 stances/draw/walk/run match simulated gear
        // with zero gameplay or combat side effects.
        static void* __fastcall hookGetRightHandItemDBDesc(void* character, void* /*edx*/) {
            auto orig = (GetItemDBDescFn)g_getRightHandItemDBDescHook->getOriginal();
            if (g_inVisualMotionLookup && isAppliedChar((uintptr_t)character) && g_exp.getItemDescription != nullptr) {
                return lookupSimulatedEquipWeaponDBDesc((uintptr_t)character, false);
            }
            return orig(character);
        }

        static void* __fastcall hookGetLeftHandItemDBDesc(void* character, void* /*edx*/) {
            auto orig = (GetItemDBDescFn)g_getLeftHandItemDBDescHook->getOriginal();
            if (g_inVisualMotionLookup && isAppliedChar((uintptr_t)character) && g_exp.getItemDescription != nullptr) {
                return lookupSimulatedEquipWeaponDBDesc((uintptr_t)character, true);
            }
            return orig(character);
        }

        bool ensureVisualHooks() {
            if (g_visualHooksInstalled) return true;
            resolvePleioneFns();
            if (!g_pleioneFns.resolved) return false;

            auto valid = [](const unique_ptr<FunctionHook>& h) { return h && h->isValid(); };

            // Defer enabling until every unique_ptr is assigned so no hook can fire before its
            // original pointer is reachable. Never hook an unresolved (0) address.
            FunctionHook::setDeferEnabling(true);
            if (!g_setScaleHook               && g_pleioneFns.setScale)               g_setScaleHook               = make_unique<FunctionHook>(g_pleioneFns.setScale,               (uintptr_t)&hookSetScale);
            if (!g_getMotionPathHook          && g_pleioneFns.getMotionPath)          g_getMotionPathHook          = make_unique<FunctionHook>(g_pleioneFns.getMotionPath,          (uintptr_t)&hookGetMotionPath);
            if (!g_getStandingMotionHook      && g_pleioneFns.getStandingMotion)      g_getStandingMotionHook      = make_unique<FunctionHook>(g_pleioneFns.getStandingMotion,      (uintptr_t)&hookGetStandingMotion);
            if (!g_getItemMeshNameHook        && g_pleioneFns.getItemMeshName)        g_getItemMeshNameHook        = make_unique<FunctionHook>(g_pleioneFns.getItemMeshName,        (uintptr_t)&hookGetItemMeshName);
            if (!g_getDefaultBodyMeshHook     && g_pleioneFns.getDefaultBodyMesh)     g_getDefaultBodyMeshHook     = make_unique<FunctionHook>(g_pleioneFns.getDefaultBodyMesh,     (uintptr_t)&hookGetDefaultBodyMesh);
            if (!g_rebuildActorHook           && g_pleioneFns.rebuildActor)           g_rebuildActorHook           = make_unique<FunctionHook>(g_pleioneFns.rebuildActor,           (uintptr_t)&hookRebuildActor);
            if (!g_setSkinColorHook           && g_pleioneFns.setSkinColor)           g_setSkinColorHook           = make_unique<FunctionHook>(g_pleioneFns.setSkinColor,           (uintptr_t)&hookSetSkinColor);
            if (!g_setEyeColorHook            && g_pleioneFns.setEyeColor)            g_setEyeColorHook            = make_unique<FunctionHook>(g_pleioneFns.setEyeColor,            (uintptr_t)&hookSetEyeColor);
            if (!g_setEyeMouthHook            && g_pleioneFns.setEyeMouth)            g_setEyeMouthHook            = make_unique<FunctionHook>(g_pleioneFns.setEyeMouth,            (uintptr_t)&hookSetEyeMouth);
            if (!g_moveRunHook                && g_pleioneFns.moveRun)                g_moveRunHook                = make_unique<FunctionHook>(g_pleioneFns.moveRun,                (uintptr_t)&hookMoveRun);
            if (!g_moveWalkHook               && g_pleioneFns.moveWalk)               g_moveWalkHook               = make_unique<FunctionHook>(g_pleioneFns.moveWalk,               (uintptr_t)&hookMoveWalk);
            if (!g_setWeaponSetHook           && g_pleioneFns.setWeaponSet)           g_setWeaponSetHook           = make_unique<FunctionHook>(g_pleioneFns.setWeaponSet,           (uintptr_t)&hookSetWeaponSet);
            if (!g_getRightHandItemDBDescHook && g_pleioneFns.getRightHandItemDBDesc) g_getRightHandItemDBDescHook = make_unique<FunctionHook>(g_pleioneFns.getRightHandItemDBDesc, (uintptr_t)&hookGetRightHandItemDBDesc);
            if (!g_getLeftHandItemDBDescHook  && g_pleioneFns.getLeftHandItemDBDesc)  g_getLeftHandItemDBDescHook  = make_unique<FunctionHook>(g_pleioneFns.getLeftHandItemDBDesc,  (uintptr_t)&hookGetLeftHandItemDBDesc);
            FunctionHook::setDeferEnabling(false);
            FunctionHook::enableDeferred();

            g_visualHooksInstalled =
                valid(g_setScaleHook) &&
                valid(g_getMotionPathHook) &&
                valid(g_getStandingMotionHook) &&
                valid(g_getItemMeshNameHook) &&
                valid(g_getDefaultBodyMeshHook) &&
                valid(g_rebuildActorHook) &&
                valid(g_setSkinColorHook) &&
                valid(g_setEyeColorHook) &&
                valid(g_setEyeMouthHook) &&
                valid(g_moveRunHook) &&
                valid(g_moveWalkHook) &&
                valid(g_setWeaponSetHook) &&
                valid(g_getRightHandItemDBDescHook) &&
                valid(g_getLeftHandItemDBDescHook);

            log("[MabiCharSim] Visual disguise hooks %s (scale=%d motion=%d stand=%d mesh=%d body=%d rebuild=%d skin=%d eyeC=%d eyeM=%d run=%d walk=%d wset=%d rdesc=%d ldesc=%d)",
                g_visualHooksInstalled ? "installed" : "partially failed",
                (int)valid(g_setScaleHook),
                (int)valid(g_getMotionPathHook),
                (int)valid(g_getStandingMotionHook),
                (int)valid(g_getItemMeshNameHook),
                (int)valid(g_getDefaultBodyMeshHook),
                (int)valid(g_rebuildActorHook),
                (int)valid(g_setSkinColorHook),
                (int)valid(g_setEyeColorHook),
                (int)valid(g_setEyeMouthHook),
                (int)valid(g_moveRunHook),
                (int)valid(g_moveWalkHook),
                (int)valid(g_setWeaponSetHook),
                (int)valid(g_getRightHandItemDBDescHook),
                (int)valid(g_getLeftHandItemDBDescHook));
            return g_visualHooksInstalled;
        }

        void removeVisualHooks() {
            clearAppliedVisuals();
            g_setScaleHook.reset();
            g_getMotionPathHook.reset();
            g_getStandingMotionHook.reset();
            g_getItemMeshNameHook.reset();
            g_getDefaultBodyMeshHook.reset();
            g_rebuildActorHook.reset();
            g_setSkinColorHook.reset();
            g_setEyeColorHook.reset();
            g_setEyeMouthHook.reset();
            g_moveRunHook.reset();
            g_moveWalkHook.reset();
            g_setWeaponSetHook.reset();
            g_getRightHandItemDBDescHook.reset();
            g_getLeftHandItemDBDescHook.reset();
            g_visualHooksInstalled = false;
        }
    } // anonymous namespace

    MabiCharSim::MabiCharSim()
        : m_openStatus{}
    {
        g_mabiCharSim = this;
        startServer();
    }

    MabiCharSim::~MabiCharSim() {
        stopServer();
        removeVisualHooks();
        if (g_mabiCharSim == this) {
            g_mabiCharSim = nullptr;
        }
    }

    MabiCharSim* MabiCharSim::instance() {
        return g_mabiCharSim;
    }

    wstring MabiCharSim::pagePath() {
        for (auto& folder : { gameFolder(), kananFolder() }) {
            auto path = folder + PAGE_NAME;
            if (!folder.empty() && GetFileAttributesW(path.c_str()) != INVALID_FILE_ATTRIBUTES) {
                return path;
            }
        }
        return L"";
    }

    bool MabiCharSim::open(wstring& error) {
        if (!m_serverRunning.load()) {
            startServer();
        }
        m_lastHttpActivityTick.store(GetTickCount() | 1u, memory_order_release);
        auto path = pagePath();
        if (path.empty()) {
            error = L"MabiCharSim_Standalone.html wasn't found. Put it in your Mabinogi folder.";
            return false;
        }

        // Open the standalone HTML file directly (matching MabiWiki / Erinn Tracker) so it stays
        // usable offline after closing the game while still connecting to the loopback API when live.
        if (!openInExplorer(path)) {
            error = L"Couldn't open " + path;
            return false;
        }
        return true;
    }

    // ======================================================================================
    // Loopback HTTP Server (127.0.0.1:47391)
    // ======================================================================================

    void MabiCharSim::startServer() {
        if (m_serverRunning.load()) return;
        if (m_serverThread.joinable()) {
            m_serverThread.join();
        }
        if (m_ownerEvent == nullptr) {
            HANDLE ev = CreateEventW(nullptr, TRUE, FALSE, L"Local\\KananMabiPro_Bridge_CharSim_47391");
            if (ev != nullptr) {
                if (GetLastError() == ERROR_ALREADY_EXISTS) {
                    CloseHandle(ev);
                    log("[MabiCharSim] Loopback port %u already owned by another client; skipping duplicate listener.", SIM_PORT);
                    return;
                }
                m_ownerEvent = ev;
            }
        }
        m_stop.store(false);
        m_serverThread = thread([this]() { serverLoop(); });
    }

    void MabiCharSim::stopServer() {
        m_stop.store(true);
        if (m_listenSock != ~uintptr_t(0)) {
            closesocket((SOCKET)m_listenSock);
            m_listenSock = ~uintptr_t(0);
        }
        if (m_serverThread.joinable()) {
            m_serverThread.join();
        }
        m_serverRunning.store(false);
        if (m_ownerEvent != nullptr) {
            CloseHandle(static_cast<HANDLE>(m_ownerEvent));
            m_ownerEvent = nullptr;
        }
    }

    void MabiCharSim::serverLoop() {
        auto releaseOwner = [this]() {
            if (m_ownerEvent != nullptr) {
                CloseHandle(static_cast<HANDLE>(m_ownerEvent));
                m_ownerEvent = nullptr;
            }
        };

        WSADATA wsa{};
        if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) {
            log("[MabiCharSim] WSAStartup failed");
            releaseOwner();
            return;
        }

        SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        if (s == INVALID_SOCKET) {
            WSACleanup();
            releaseOwner();
            return;
        }

        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK); // 127.0.0.1 ONLY
        addr.sin_port = htons(SIM_PORT);

        if (::bind(s, (sockaddr*)&addr, sizeof(addr)) == SOCKET_ERROR || listen(s, SOMAXCONN) == SOCKET_ERROR) {
            log("[MabiCharSim] Could not bind loopback port %u (err %d)", SIM_PORT, WSAGetLastError());
            closesocket(s);
            WSACleanup();
            releaseOwner();
            return;
        }

        m_port = SIM_PORT;
        m_listenSock = (uintptr_t)s;
        m_serverRunning.store(true);
        log("[MabiCharSim] Loopback bridge listening on http://127.0.0.1:%u/", m_port);

        while (!m_stop.load()) {
            fd_set readSet;
            FD_ZERO(&readSet);
            FD_SET(s, &readSet);
            timeval tv{ 0, 200000 }; // 200ms
            int ready = select(0, &readSet, nullptr, nullptr, &tv);
            if (ready <= 0) continue;

            SOCKET client = accept(s, nullptr, nullptr);
            if (client == INVALID_SOCKET) continue;

            DWORD timeoutMs = 4000;
            setsockopt(client, SOL_SOCKET, SO_RCVTIMEO, (const char*)&timeoutMs, sizeof(timeoutMs));
            setsockopt(client, SOL_SOCKET, SO_SNDTIMEO, (const char*)&timeoutMs, sizeof(timeoutMs));

            try {
                handleClient((uintptr_t)client);
            }
            catch (const exception& e) {
                log("[MabiCharSim] HTTP handler exception: %s", e.what());
            }
            catch (...) {
                log("[MabiCharSim] HTTP handler unknown exception");
            }
            closesocket(client);
        }

        if (m_listenSock != ~uintptr_t(0)) {
            closesocket((SOCKET)m_listenSock);
            m_listenSock = ~uintptr_t(0);
        }
        m_serverRunning.store(false);
        WSACleanup();
    }

    void MabiCharSim::ensurePackIndex() {
        lock_guard<mutex> lk(m_packMutex);
        if (m_packsIndexed) return;
        m_packsIndexed = true;

        wstring packDir = gameFolder() + L"package\\";
        error_code ec;
        vector<wstring> packFiles;
        if (filesystem::exists(packDir, ec)) {
            for (const auto& entry : filesystem::directory_iterator(packDir, ec)) {
                if (!entry.is_regular_file()) continue;
                auto ext = entry.path().extension().wstring();
                transform(ext.begin(), ext.end(), ext.begin(), [](wchar_t c) { return (wchar_t)towlower(c); });
                if (ext == L".pack") {
                    packFiles.push_back(entry.path().wstring());
                }
            }
        }
        sort(packFiles.begin(), packFiles.end(), [](const wstring& a, const wstring& b) {
            return _wcsicmp(a.c_str(), b.c_str()) < 0;
        });

        for (const auto& pf : packFiles) {
            ifstream f(pf, ios::binary);
            if (!f) continue;

            uint8_t head[544]{};
            if (!f.read((char*)head, sizeof(head)) || memcmp(head, "PACK", 4) != 0) continue;

            uint32_t count{}, indexSize{}, blankSize{};
            memcpy(&count, head + 512, 4);
            memcpy(&indexSize, head + 516, 4);
            memcpy(&blankSize, head + 520, 4);
            uint64_t dataStart = 544ull + indexSize + blankSize;

            if (indexSize == 0 || indexSize > 64u * 1024u * 1024u) continue;
            vector<uint8_t> idx(indexSize);
            if (!f.read((char*)idx.data(), indexSize)) continue;

            size_t pos = 0;
            for (uint32_t i = 0; i < count && pos < idx.size(); ++i) {
                uint8_t tag = idx[pos++];
                uint32_t nameLen = 0;
                if (tag < 4) nameLen = 0x10u * (tag + 1u) - 1u;
                else if (tag == 4) nameLen = 0x5Fu;
                else {
                    if (pos + 4 > idx.size()) break;
                    memcpy(&nameLen, &idx[pos], 4);
                    pos += 4;
                }
                if (pos + nameLen + 64 > idx.size()) break;

                size_t end = pos;
                while (end < pos + nameLen && idx[end] != 0) ++end;
                string name = lowerSlashes(string((const char*)&idx[pos], end - pos));
                pos += nameLen;

                uint32_t seed{}, off{}, packed{}, size{}, compressed{};
                memcpy(&seed, &idx[pos + 0], 4);
                memcpy(&off, &idx[pos + 8], 4);
                memcpy(&packed, &idx[pos + 12], 4);
                memcpy(&size, &idx[pos + 16], 4);
                memcpy(&compressed, &idx[pos + 20], 4);
                pos += 64;

                auto it = m_packIndex.find(name);
                if (it == m_packIndex.end() || seed > it->second.seed) {
                    PackEntry pe{};
                    pe.packPath = pf;
                    pe.seed = seed;
                    pe.dataOffset = dataStart + off;
                    pe.packedSize = packed;
                    pe.size = size;
                    pe.compressed = compressed;
                    m_packIndex[move(name)] = move(pe);
                }
            }
        }

        // Build cached JSON array of entry names (skip legacy non-UTF-8 CP949 pack filenames
        // so nlohmann::json::dump never throws type_error on invalid UTF-8 bytes).
        auto isValidUtf8 = [](const string& s) -> bool {
            const uint8_t* p = (const uint8_t*)s.data();
            size_t i = 0, n = s.size();
            while (i < n) {
                uint8_t c = p[i];
                if (c < 0x80) { ++i; continue; }
                size_t extra = 0;
                if ((c & 0xE0) == 0xC0 && c >= 0xC2) extra = 1;
                else if ((c & 0xF0) == 0xE0) extra = 2;
                else if ((c & 0xF8) == 0xF0 && c <= 0xF4) extra = 3;
                else return false;
                if (i + extra >= n) return false;
                for (size_t k = 1; k <= extra; ++k) {
                    if ((p[i + k] & 0xC0) != 0x80) return false;
                }
                i += extra + 1;
            }
            return true;
        };

        json arr = json::array();
        for (const auto& kv : m_packIndex) {
            if (isValidUtf8(kv.first)) {
                arr.push_back(kv.first);
            }
        }
        m_packListJson = arr.dump(-1, ' ', false, json::error_handler_t::replace);
        log("[MabiCharSim] Indexed %zu pack files (%zu entries)", packFiles.size(), m_packIndex.size());
    }

    bool MabiCharSim::readPackEntry(const string& name, vector<uint8_t>& out) {
        PackEntry pe{};
        {
            lock_guard<mutex> lk(m_packMutex);
            auto it = m_packIndex.find(name);
            if (it == m_packIndex.end()) return false;
            pe = it->second;
        }

        ifstream f(pe.packPath, ios::binary);
        if (!f) return false;
        f.seekg((streamoff)pe.dataOffset, ios::beg);

        vector<uint8_t> raw(pe.packedSize);
        if (pe.packedSize > 0 && !f.read((char*)raw.data(), pe.packedSize)) return false;

        mtXor(raw.data(), raw.size(), pe.seed);

        if (pe.compressed) {
            mz_ulong destLen = pe.size;
            out.resize(destLen);
            int rc = mz_uncompress(out.data(), &destLen, raw.data(), (mz_ulong)raw.size());
            if (rc != MZ_OK) return false;
            out.resize(destLen);
        }
        else {
            out = move(raw);
        }
        return true;
    }

    void MabiCharSim::handleClient(uintptr_t clientSock) {
        SOCKET sock = (SOCKET)clientSock;
        string req;
        req.reserve(4096);
        char buf[4096];
        size_t headerEnd = string::npos;
        size_t contentLength = 0;

        while (req.size() < 2 * 1024 * 1024) {
            int n = recv(sock, buf, sizeof(buf), 0);
            if (n <= 0) break;
            req.append(buf, n);
            if (headerEnd == string::npos) {
                headerEnd = req.find("\r\n\r\n");
                if (headerEnd != string::npos) {
                    // Parse Content-Length if present
                    string hdrs = req.substr(0, headerEnd);
                    string lowerHdrs = hdrs;
                    transform(lowerHdrs.begin(), lowerHdrs.end(), lowerHdrs.begin(),
                        [](unsigned char c) { return (char)tolower(c); });
                    auto clPos = lowerHdrs.find("content-length:");
                    if (clPos != string::npos) {
                        contentLength = (size_t)strtoul(lowerHdrs.c_str() + clPos + 15, nullptr, 10);
                    }
                    if (req.size() >= headerEnd + 4 + contentLength) break;
                }
            }
            else if (req.size() >= headerEnd + 4 + contentLength) {
                break;
            }
        }

        if (headerEnd == string::npos) return;
        auto lineEnd = req.find("\r\n");
        string reqLine = req.substr(0, lineEnd);
        istringstream iss(reqLine);
        string method, rawTarget;
        iss >> method >> rawTarget;

        // Strip query string
        string target = rawTarget;
        auto qPos = target.find('?');
        if (qPos != string::npos) target = target.substr(0, qPos);

        if (method == "OPTIONS") {
            sendResponse(sock, 204, "No Content", "text/plain", "", 0);
            return;
        }

        // Wake main-thread snapshot polling while a browser client is talking to the bridge.
        m_lastHttpActivityTick.store(GetTickCount() | 1u, memory_order_release);

        if (method == "GET" && (target == "/" || target == "/index.html")) {
            auto path = pagePath();
            if (path.empty()) {
                string msg = "MabiCharSim_Standalone.html was not found in your Mabinogi folder.";
                sendResponse(sock, 404, "Not Found", "text/plain; charset=utf-8", msg.data(), msg.size());
                return;
            }
            ifstream f(path, ios::binary);
            if (!f) {
                sendResponse(sock, 500, "Error", "text/plain", "Failed to read HTML", 19);
                return;
            }
            string html((istreambuf_iterator<char>(f)), istreambuf_iterator<char>());
            sendResponse(sock, 200, "OK", "text/html; charset=utf-8", html.data(), html.size());
            return;
        }

        if (method == "GET" && target == "/api/ping") {
            LiveSnapshot snap;
            {
                lock_guard<mutex> lk(m_snapshotMutex);
                snap = m_snapshot;
            }
            json j = {
                { "ok", true },
                { "inGame", snap.inGame },
                { "name", snap.name },
                { "applied", m_isApplied.load() },
                { "hasPacks", true },
            };
            sendJson(sock, 200, "OK", j.dump(-1, ' ', false, json::error_handler_t::replace));
            return;
        }

        if (method == "GET" && target == "/api/pack-list") {
            ensurePackIndex();
            string listJson;
            {
                lock_guard<mutex> lk(m_packMutex);
                listJson = m_packListJson;
            }
            sendJson(sock, 200, "OK", listJson);
            return;
        }

        if (method == "GET" && target.rfind("/api/pack/", 0) == 0) {
            ensurePackIndex();
            string entryName = lowerSlashes(urlDecode(target.substr(10)));
            vector<uint8_t> bytes;
            if (!readPackEntry(entryName, bytes)) {
                sendJson(sock, 404, "Not Found", "{\"ok\":false}");
                return;
            }
            sendResponse(sock, 200, "OK", "application/octet-stream", bytes.data(), bytes.size());
            return;
        }

        if (method == "GET" && target == "/api/character") {
            LiveSnapshot snap;
            {
                lock_guard<mutex> lk(m_snapshotMutex);
                snap = m_snapshot;
            }
            if (!snap.inGame) {
                sendJson(sock, 404, "Not Found", "{\"ok\":false,\"error\":\"Not logged into a character in-game\"}");
                return;
            }

            json slotsObj = json::object();
            for (const auto& kv : snap.slots) {
                slotsObj[to_string(kv.first)] = {
                    { "id", kv.second.id },
                    { "colors", { kv.second.colors[0], kv.second.colors[1], kv.second.colors[2] } },
                };
            }

            json j = {
                { "ok", true },
                { "name", snap.name },
                { "raceId", snap.raceId },
                { "age", snap.age },
                { "skinColor", snap.skinColor },
                { "eyeType", snap.eyeType },
                { "eyeColor", snap.eyeColor },
                { "mouthType", snap.mouthType },
                { "weaponSet", snap.weaponSet },
                { "scaleHeight", snap.scaleHeight },
                { "scaleFatness", snap.scaleFatness },
                { "scaleUpper", snap.scaleUpper },
                { "scaleLower", snap.scaleLower },
                { "slots", slotsObj },
            };
            sendJson(sock, 200, "OK", j.dump(-1, ' ', false, json::error_handler_t::replace));
            return;
        }

        if (method == "POST" && target == "/api/apply") {
            string body = req.substr(headerEnd + 4, contentLength);
            ApplyPayload payload{};
            try {
                auto j = json::parse(body);
                if (j.count("raceId") != 0)    { payload.hasRace = true; payload.raceId = j["raceId"].get<uint32_t>(); }
                if (j.count("age") != 0)       { payload.hasAge = true; payload.age = (uint16_t)j["age"].get<int>(); }
                if (j.count("hoodUp") != 0)    { payload.hasHoodUp = true; payload.hoodUp = j["hoodUp"].get<bool>(); }
                if (j.count("skinColor") != 0) { payload.hasSkin = true; payload.skinColor = (uint8_t)j["skinColor"].get<int>(); }
                if (j.count("eyeType") != 0)   { payload.hasEyeType = true; payload.eyeType = (uint8_t)j["eyeType"].get<int>(); }
                if (j.count("eyeColor") != 0)  { payload.hasEyeColor = true; payload.eyeColor = (uint8_t)j["eyeColor"].get<int>(); }
                if (j.count("mouthType") != 0) { payload.hasMouthType = true; payload.mouthType = (uint8_t)j["mouthType"].get<int>(); }
                if (j.count("scaleHeight") != 0) {
                    payload.hasScales = true;
                    payload.scaleHeight = j["scaleHeight"].get<float>();
                    payload.scaleFatness = j.count("scaleFatness") != 0 ? j["scaleFatness"].get<float>() : 1.0f;
                    payload.scaleUpper = j.count("scaleUpper") != 0 ? j["scaleUpper"].get<float>() : 1.0f;
                    payload.scaleLower = j.count("scaleLower") != 0 ? j["scaleLower"].get<float>() : 1.0f;
                }
                if (j.count("slots") != 0 && j["slots"].is_object()) {
                    for (auto it = j["slots"].begin(); it != j["slots"].end(); ++it) {
                        int pocket = atoi(it.key().c_str());
                        SlotData sd{};
                        auto& v = it.value();
                        if (v.count("id") != 0) sd.id = v["id"].get<uint32_t>();
                        if (v.count("isTwoHand") != 0) sd.isTwoHand = v["isTwoHand"].get<bool>();
                        if (v.count("isUsingC4Layer") != 0) sd.isUsingC4Layer = v["isUsingC4Layer"].get<bool>();
                        if (v.count("colors") != 0 && v["colors"].is_array()) {
                            for (size_t c = 0; c < 3 && c < v["colors"].size(); ++c) {
                                sd.colors[c] = v["colors"][c].get<uint32_t>();
                            }
                        }
                        payload.slots[pocket] = sd;
                    }
                }
            }
            catch (...) {
                sendJson(sock, 400, "Bad Request", "{\"ok\":false,\"error\":\"Invalid JSON payload\"}");
                return;
            }

            bool ok = false;
            string msg;
            {
                unique_lock<mutex> lk(m_actionMutex);
                m_pendingPayload = move(payload);
                m_pendingAction = PendingAction::Apply;
                m_actionDone = false;
                m_hasPendingAction.store(true, memory_order_release);
                if (m_actionCv.wait_for(lk, chrono::milliseconds(2500), [this]() { return m_actionDone; })) {
                    ok = m_actionOk;
                    msg = m_actionMessage;
                }
                else {
                    m_pendingAction = PendingAction::None;
                    m_hasPendingAction.store(false, memory_order_release);
                    ok = false;
                    msg = "Timed out waiting for game frame (are you logged into a character?)";
                }
            }

            json resp = { { "ok", ok }, { ok ? "message" : "error", msg } };
            sendJson(sock, ok ? 200 : 400, ok ? "OK" : "Bad Request", resp.dump(-1, ' ', false, json::error_handler_t::replace));
            return;
        }

        if (method == "POST" && target == "/api/revert") {
            bool ok = false;
            string msg;
            {
                unique_lock<mutex> lk(m_actionMutex);
                m_pendingAction = PendingAction::Revert;
                m_actionDone = false;
                m_hasPendingAction.store(true, memory_order_release);
                if (m_actionCv.wait_for(lk, chrono::milliseconds(2500), [this]() { return m_actionDone; })) {
                    ok = m_actionOk;
                    msg = m_actionMessage;
                }
                else {
                    m_pendingAction = PendingAction::None;
                    m_hasPendingAction.store(false, memory_order_release);
                    ok = false;
                    msg = "Timed out waiting for game frame";
                }
            }

            json resp = { { "ok", ok }, { ok ? "message" : "error", msg } };
            sendJson(sock, ok ? 200 : 400, ok ? "OK" : "Bad Request", resp.dump(-1, ' ', false, json::error_handler_t::replace));
            return;
        }

        sendJson(sock, 404, "Not Found", "{\"ok\":false,\"error\":\"Not found\"}");
    }

    // ======================================================================================
    // Main-Thread Character Reading & Live Apply / Revert
    // ======================================================================================

    void MabiCharSim::refreshSnapshotOnMainThread() {
        resolveExports();
        ground::init();

        auto ch = ground::localCharacter();
        auto id = ground::localId();

        LiveSnapshot next{};
        if (ch != nullptr && id != 0) {
            RawSnapshotRead raw{};
            if (readCharacterUnsafe(ch, id, raw) && raw.ok) {
                next.inGame = true;
                next.entityId = raw.entityId;
                next.name = narrow(raw.name);
                next.raceId = raw.raceId;
                next.age = raw.age;
                next.skinColor = raw.skinColor;
                next.eyeType = raw.eyeType;
                next.eyeColor = raw.eyeColor;
                next.mouthType = raw.mouthType;
                next.weaponSet = raw.weaponSet;
                next.scaleHeight = raw.scaleHeight;
                next.scaleFatness = raw.scaleFatness;
                next.scaleUpper = raw.scaleUpper;
                next.scaleLower = raw.scaleLower;
                for (int i = 0; i < raw.itemCount; ++i) {
                    SlotData sd{};
                    sd.id = raw.items[i].id;
                    sd.colors[0] = raw.items[i].colors[0];
                    sd.colors[1] = raw.items[i].colors[1];
                    sd.colors[2] = raw.items[i].colors[2];
                    next.slots[raw.items[i].pocket] = sd;
                }
            }
        }

        // If player switched characters or logged out, invalidate any stale saved state and visual overrides
        if ((m_original.valid || g_applied.active) &&
            (!next.inGame ||
             (m_original.valid && (m_original.entityId != next.entityId || (uintptr_t)ch != m_original.characterPtr)) ||
             (g_applied.active && (uintptr_t)ch != g_applied.characterPtr))) {
            clearAppliedVisuals();
            m_currentVisualRace = 0;
            m_original = OriginalAppearance{};
            m_isApplied.store(false);
        }

        lock_guard<mutex> lk(m_snapshotMutex);
        m_snapshot = move(next);
    }

    void MabiCharSim::onFrame() {
        const uint32_t lastHttp = m_lastHttpActivityTick.load(memory_order_acquire);
        const bool hasAction = m_hasPendingAction.load(memory_order_acquire);
        const bool hasApplied = g_applied.active || m_original.valid;
        const uint32_t now = GetTickCount();
        const bool httpActive = lastHttp != 0 && (now - lastHttp) < 15000u;

        // Zero-cost fast path when the Character Simulator browser isn't active and nothing is applied.
        if (!httpActive && !hasAction && !hasApplied) {
            return;
        }

        if (httpActive && (m_lastSnapshotTick == 0 || now - m_lastSnapshotTick >= 300)) {
            m_lastSnapshotTick = now;
            refreshSnapshotOnMainThread();
        }

        // Execute pending Apply/Revert here in Present (strictly AFTER CRendererContext::_Render
        // finishes and BEFORE the next frame's CScene::Prepare builds visible actor lists!).
        // Running FUN_638c51f0 inside CharacterHook (mid-render between CScene::Prepare and EndRender)
        // freed the old CActor while CScene still held cached pointers to it in field_474.
        auto ch = (uintptr_t)ground::localCharacter();
        if (ch != 0) {
            if (g_applied.active && ch != g_applied.characterPtr) {
                clearAppliedVisuals();
                m_currentVisualRace = 0;
                m_original = OriginalAppearance{};
                m_isApplied.store(false);
            }
            if (hasAction) {
                processPendingActionOnMainThread(ch);
            }
        }
        else {
            if (g_applied.active || m_original.valid) {
                clearAppliedVisuals();
                m_currentVisualRace = 0;
                m_original = OriginalAppearance{};
                m_isApplied.store(false);
            }
            if (hasAction) {
                lock_guard<mutex> lk(m_actionMutex);
                if (m_pendingAction != PendingAction::None) {
                    m_pendingAction = PendingAction::None;
                    m_hasPendingAction.store(false, memory_order_release);
                    m_actionOk = false;
                    m_actionMessage = "Log into a character in-game first.";
                    m_actionDone = true;
                    m_actionCv.notify_all();
                }
            }
        }
    }

    void MabiCharSim::processPendingActionOnMainThread(uintptr_t character) {
        PendingAction act = PendingAction::None;
        ApplyPayload payload{};
        {
            lock_guard<mutex> lk(m_actionMutex);
            m_hasPendingAction.store(false, memory_order_release);
            if (m_pendingAction == PendingAction::None) return;
            act = m_pendingAction;
            if (act == PendingAction::Apply) payload = m_pendingPayload;
        }

        bool ok = false;
        string msg;
        if (act == PendingAction::Apply) {
            ok = executeApplyOnMainThread(character, payload, msg);
        }
        else if (act == PendingAction::Revert) {
            ok = executeRevertOnMainThread(character, msg);
        }

        {
            lock_guard<mutex> lk(m_actionMutex);
            m_pendingAction = PendingAction::None;
            m_actionOk = ok;
            m_actionMessage = msg;
            m_actionDone = true;
        }
        m_actionCv.notify_all();
        refreshSnapshotOnMainThread();
    }

    bool MabiCharSim::executeApplyOnMainThread(uintptr_t character, const ApplyPayload& payload, string& outMsg) {
        resolveExports();
        auto pleioneBase = (uintptr_t)GetModuleHandleA("Pleione.dll");
        if (pleioneBase == 0) {
            outMsg = "Pleione.dll is not loaded.";
            return false;
        }

        auto id = ground::localId();
        RawSnapshotRead cur{};
        if (!readCharacterUnsafe((void*)character, id, cur) || !cur.ok) {
            outMsg = "Could not read local character data.";
            return false;
        }

        uintptr_t param = 0;
        uintptr_t appearance = 0;
        if (!getParamAndAppearanceUnsafe(character, param, appearance)) {
            outMsg = "Failed to access character appearance object.";
            return false;
        }

        if (param == 0 || appearance == 0) {
            outMsg = "Character appearance object is not ready yet.";
            return false;
        }

        // Lazily install Pleione.dll visual-only hooks on first Apply.
        // We never overwrite IParameterBase2 persistently so real gameplay systems
        // (movement speed, pet mounting, combat, skills, server weight sync) stay intact.
        ensureVisualHooks();

        // Snapshot original verified 17-slot CEquipment PODs on first apply for this character
        if (!m_original.valid || m_original.characterPtr != character || m_original.appearancePtr != appearance) {
            OriginalAppearance orig{};
            orig.valid = true;
            orig.entityId = id;
            orig.characterPtr = character;
            orig.appearancePtr = appearance;
            orig.raceId = cur.raceId;

            RawEquipSlotPod pSnap[kEquipSlotCount]{};
            RawEquipSlotPod bSnap[kEquipSlotCount]{};
            if (snapshotEquipSlotsUnsafe(appearance, pSnap, bSnap)) {
                orig.hasEquipSnapshot = true;
                for (size_t s = 0; s < kEquipSlotCount; ++s) {
                    orig.primarySlots[s].active         = pSnap[s].active;
                    orig.primarySlots[s].itemClassId    = pSnap[s].itemClassId;
                    orig.primarySlots[s].isTwoHand      = pSnap[s].isTwoHand;
                    orig.primarySlots[s].isUsingC4Layer = pSnap[s].isUsingC4Layer;
                    orig.primarySlots[s].extraParam     = pSnap[s].extraParam;
                    orig.primarySlots[s].extraFlag      = pSnap[s].extraFlag;
                    orig.primarySlots[s].colors[0]      = pSnap[s].colors[0];
                    orig.primarySlots[s].colors[1]      = pSnap[s].colors[1];
                    orig.primarySlots[s].colors[2]      = pSnap[s].colors[2];
                    orig.primarySlots[s].attached       = pSnap[s].attached;

                    orig.backupSlots[s].active          = bSnap[s].active;
                    orig.backupSlots[s].itemClassId     = bSnap[s].itemClassId;
                    orig.backupSlots[s].isTwoHand       = bSnap[s].isTwoHand;
                    orig.backupSlots[s].isUsingC4Layer  = bSnap[s].isUsingC4Layer;
                    orig.backupSlots[s].extraParam      = bSnap[s].extraParam;
                    orig.backupSlots[s].extraFlag       = bSnap[s].extraFlag;
                    orig.backupSlots[s].colors[0]       = bSnap[s].colors[0];
                    orig.backupSlots[s].colors[1]       = bSnap[s].colors[1];
                    orig.backupSlots[s].colors[2]       = bSnap[s].colors[2];
                    orig.backupSlots[s].attached        = bSnap[s].attached;
                }
                log("[MabiCharSim] Snapshotted original appearance (race=%u, face=%u, hair=%u)",
                    orig.raceId, orig.primarySlots[6].itemClassId, orig.primarySlots[7].itemClassId);
            }
            else {
                log("[MabiCharSim] Warning: CEquipment slot array not writable at %p+0x08", (void*)appearance);
            }
            m_original = move(orig);
        }

        const uint32_t realRace = cur.raceId;
        const uint32_t prevVisualRace =
            (g_applied.active && g_applied.characterPtr == character && m_currentVisualRace != 0)
            ? m_currentVisualRace
            : realRace;
        const uint32_t nextVisualRace = (payload.hasRace && payload.raceId != 0) ? payload.raceId : realRace;
        const bool raceChanged = (nextVisualRace != prevVisualRace);

        // Configure visual-only override state before rebuilding actor / appearance.
        AppliedVisuals nextVis{};
        nextVis.active       = true;
        nextVis.characterPtr = character;
        nextVis.paramPtr     = param;
        nextVis.hasRace      = (nextVisualRace != 0 && nextVisualRace != realRace);
        nextVis.raceId       = nextVisualRace;
        nextVis.hasSkin      = payload.hasSkin;
        nextVis.skinColor    = payload.skinColor;
        nextVis.hasEyeType   = payload.hasEyeType;
        nextVis.eyeType      = payload.eyeType;
        nextVis.hasEyeColor  = payload.hasEyeColor;
        nextVis.eyeColor     = payload.eyeColor;
        nextVis.hasMouthType = payload.hasMouthType;
        nextVis.mouthType    = payload.mouthType;
        nextVis.hasScales    = payload.hasScales;
        nextVis.scaleHeight  = clamp(payload.scaleHeight,  0.4f, 2.0f);
        nextVis.scaleFatness = clamp(payload.scaleFatness, 0.4f, 2.0f);
        nextVis.scaleUpper   = clamp(payload.scaleUpper,   0.4f, 2.0f);
        nextVis.scaleLower   = clamp(payload.scaleLower,   0.4f, 2.0f);
        g_applied = nextVis;

        // Build complete clean 17-slot CEquipment state (clears ALL old slots, inactive weapon set, beard, robe, fullsuit!)
        bool appliedEquipment = false;
        {
            ScopedFlag selfGuard(g_inSelfApply);
            ScopedVisualRaceSwap raceSwap(param, nextVis.raceId, nextVis.hasRace);

            // 1. Detach all currently attached meshes cleanly before mutating slots/skeleton
            callDetachAllPocketsUnsafe((void*)appearance);

            // 2. Write clean visual equipment slots (IParameterBase2 stays untouched!)
            if (m_original.hasEquipSnapshot) {
                RawEquipSlotPod nextSlots[kEquipSlotCount]{};

                // Preserve slot 0 (default body / underwear) active flag so naked body renders when no clothes/robe worn
                nextSlots[0].active         = m_original.primarySlots[0].active ? m_original.primarySlots[0].active : 1;
                nextSlots[0].itemClassId    = m_original.primarySlots[0].itemClassId;
                nextSlots[0].isTwoHand      = m_original.primarySlots[0].isTwoHand;
                nextSlots[0].isUsingC4Layer = m_original.primarySlots[0].isUsingC4Layer;
                nextSlots[0].extraParam     = m_original.primarySlots[0].extraParam;
                nextSlots[0].extraFlag      = m_original.primarySlots[0].extraFlag;
                nextSlots[0].colors[0]      = m_original.primarySlots[0].colors[0];
                nextSlots[0].colors[1]      = m_original.primarySlots[0].colors[1];
                nextSlots[0].colors[2]      = m_original.primarySlots[0].colors[2];
                nextSlots[0].attached       = 0;

                // Default all visual slots 1..16 to clean unequipped state (matching FUN_638eb35f)
                for (size_t s = 1; s < kEquipSlotCount; ++s) {
                    nextSlots[s].active         = 0;
                    nextSlots[s].itemClassId    = 0;
                    nextSlots[s].isTwoHand      = 0;
                    nextSlots[s].isUsingC4Layer = 0;
                    nextSlots[s].extraParam     = 0;
                    nextSlots[s].extraFlag      = 0;
                    nextSlots[s].colors[0]      = 0x00FFFFFFu;
                    nextSlots[s].colors[1]      = 0x00FFFFFFu;
                    nextSlots[s].colors[2]      = 0x00FFFFFFu;
                    nextSlots[s].attached       = 0;
                }

                // Populate every equipped slot from simulator payload (including both Weapon Set 1 [10/12] and Set 2 [11/13]).
                for (const auto& kv : payload.slots) {
                    if (kv.second.id == 0) continue;
                    int slot = pocketToEquipSlot(kv.first);
                    if (slot < 1 || slot >= (int)kEquipSlotCount) continue;

                    nextSlots[slot].active         = 1;
                    nextSlots[slot].itemClassId    = kv.second.id;
                    nextSlots[slot].isTwoHand      = kv.second.isTwoHand ? 1 : 0;
                    nextSlots[slot].isUsingC4Layer = kv.second.isUsingC4Layer ? 1 : 0;
                    nextSlots[slot].extraParam     = 0;
                    nextSlots[slot].extraFlag      = 0;
                    nextSlots[slot].colors[0]      = kv.second.colors[0];
                    nextSlots[slot].colors[1]      = kv.second.colors[1];
                    nextSlots[slot].colors[2]      = kv.second.colors[2];
                    nextSlots[slot].attached       = 0;

                    // Slot 8 (Robe): byte +0x0C (appearance + 0x174) is uncover (1 = hood down, 0 = hood up)
                    if (slot == 8) {
                        nextSlots[slot].extraParam = (payload.hasHoodUp && payload.hoodUp) ? 0u : 1u;
                    }
                }

                appliedEquipment = writeEquipSlotsUnsafe(appearance, nextSlots, nullptr);
            }

            // 3. Rebuild skeleton/actor if visual race changed, then refresh skin/eyes/mouth/scales,
            // equipment, weapons, and idle motion (all reading disguised visuals via our hooks).
            if (raceChanged) {
                callRebuildActorUnsafe((void*)character);
            }
            callRefreshRenderEntryAppearanceUnsafe(character);
            callRebuildPocketsUnsafe((void*)appearance);
            callUpdateEmblemsUnsafe((void*)appearance);
            callUpdateWeaponSlotsUnsafe((void*)appearance, 0xFFFFFFFFu);
            callRefreshRenderEntryWeaponsUnsafe(character);
            callPrepareDefaultMotionUnsafe(character);
        }

        m_currentVisualRace = nextVisualRace;
        m_isApplied.store(true);
        outMsg = appliedEquipment
            ? (raceChanged ? "Applied visual race, appearance, equipment, and dyes in-game!" : "Applied appearance, equipment, and dyes to in-game client!")
            : "Applied visual appearance overrides to in-game client (equipment slots unchanged).";
        log("[MabiCharSim] %s (realRace=%u, visualRace=%u)", outMsg.c_str(), realRace, nextVisualRace);
        return true;
    }

    bool MabiCharSim::executeRevertOnMainThread(uintptr_t character, string& outMsg) {
        if (!m_original.valid || m_original.characterPtr != character) {
            clearAppliedVisuals();
            m_currentVisualRace = 0;
            m_isApplied.store(false);
            outMsg = "No active simulator overrides to revert.";
            return false;
        }

        auto pleioneBase = (uintptr_t)GetModuleHandleA("Pleione.dll");
        if (pleioneBase == 0) {
            outMsg = "Pleione.dll is not loaded.";
            return false;
        }

        auto id = ground::localId();
        RawSnapshotRead cur{};
        readCharacterUnsafe((void*)character, id, cur);
        const uint32_t realRace = (cur.ok && cur.raceId != 0) ? cur.raceId : m_original.raceId;
        const bool raceChanged = (m_currentVisualRace != 0 && realRace != 0 && m_currentVisualRace != realRace);

        uintptr_t param = 0;
        uintptr_t appearance = 0;
        if (!getParamAndAppearanceUnsafe(character, param, appearance)) {
            outMsg = "Failed to access character appearance object.";
            return false;
        }

        // Disable visual overrides FIRST so every hooked function immediately passes through
        // the real untouched IParameterBase2 values (including live server weight/scales).
        clearAppliedVisuals();
        m_currentVisualRace = 0;

        resolvePleioneFns();
        if (appearance != 0) {
            callDetachAllPocketsUnsafe((void*)appearance);
        }

        if (appearance != 0 && appearance == m_original.appearancePtr && m_original.hasEquipSnapshot) {
            RawEquipSlotPod pRestore[kEquipSlotCount]{};
            RawEquipSlotPod bRestore[kEquipSlotCount]{};
            for (size_t s = 0; s < kEquipSlotCount; ++s) {
                pRestore[s].active         = m_original.primarySlots[s].active;
                pRestore[s].itemClassId    = m_original.primarySlots[s].itemClassId;
                pRestore[s].isTwoHand      = m_original.primarySlots[s].isTwoHand;
                pRestore[s].isUsingC4Layer = m_original.primarySlots[s].isUsingC4Layer;
                pRestore[s].extraParam     = m_original.primarySlots[s].extraParam;
                pRestore[s].extraFlag      = m_original.primarySlots[s].extraFlag;
                pRestore[s].colors[0]      = m_original.primarySlots[s].colors[0];
                pRestore[s].colors[1]      = m_original.primarySlots[s].colors[1];
                pRestore[s].colors[2]      = m_original.primarySlots[s].colors[2];
                pRestore[s].attached       = 0;

                bRestore[s].active         = m_original.backupSlots[s].active;
                bRestore[s].itemClassId    = m_original.backupSlots[s].itemClassId;
                bRestore[s].isTwoHand      = m_original.backupSlots[s].isTwoHand;
                bRestore[s].isUsingC4Layer = m_original.backupSlots[s].isUsingC4Layer;
                bRestore[s].extraParam     = m_original.backupSlots[s].extraParam;
                bRestore[s].extraFlag      = m_original.backupSlots[s].extraFlag;
                bRestore[s].colors[0]      = m_original.backupSlots[s].colors[0];
                bRestore[s].colors[1]      = m_original.backupSlots[s].colors[1];
                bRestore[s].colors[2]      = m_original.backupSlots[s].colors[2];
                bRestore[s].attached       = 0;
            }
            writeEquipSlotsUnsafe(appearance, pRestore, bRestore);
        }

        if (raceChanged) {
            callRebuildActorUnsafe((void*)character);
        }
        callRefreshRenderEntryAppearanceUnsafe(character);
        if (appearance != 0) {
            callRebuildPocketsUnsafe((void*)appearance);
            callUpdateEmblemsUnsafe((void*)appearance);
            callUpdateWeaponSlotsUnsafe((void*)appearance, 0xFFFFFFFFu);
        }
        callRefreshRenderEntryWeaponsUnsafe(character);
        callPrepareDefaultMotionUnsafe(character);

        m_original = OriginalAppearance{};
        m_isApplied.store(false);
        outMsg = "Reverted in-game character to original race, appearance & equipment.";
        log("[MabiCharSim] %s", outMsg.c_str());
        return true;
    }

    // ======================================================================================
    // ImGui UI
    // ======================================================================================

    void MabiCharSim::onUI() {
        if (ImGui::TreeNode("Character Simulator")) {
            ImGui::TextWrapped(
                "A 3D character simulator made from your game's own files. Customize race, face, hair, eyes, "
                "mouth, body proportions, equipment, dyes, and gestures, then apply your look live to your "
                "in-game character. You can also type .sim in chat (with Chat Commands on)."
            );
            ImGui::Spacing();

            if (m_serverRunning.load()) {
                ImGui::TextColored(ImVec4(0.35f, 0.88f, 0.55f, 1.0f),
                    "Live bridge active on http://127.0.0.1:%u/", m_port);
            }
            else {
                ImGui::TextColored(ImVec4(0.95f, 0.65f, 0.30f, 1.0f),
                    "Live bridge offline (standalone file mode only).");
            }
            ImGui::Spacing();

            if (ImGui::Button("Open Character Simulator")) {
                wstring error;
                m_openStatus = open(error) ? "Opened in your browser."
                    : pagePath().empty() ? "MabiCharSim_Standalone.html wasn't found in your Mabinogi folder." : narrow(error);
            }

            if (m_isApplied.load()) {
                ImGui::SameLine();
                if (ImGui::Button("Revert In-Game Appearance")) {
                    unique_lock<mutex> lk(m_actionMutex);
                    m_pendingAction = PendingAction::Revert;
                    m_actionDone = false;
                    m_hasPendingAction.store(true, memory_order_release);
                    m_openStatus = "Reverting in-game appearance...";
                }
            }

            if (!m_openStatus.empty()) {
                ImGui::TextWrapped("%s", m_openStatus.c_str());
            }

            ImGui::TreePop();
        }
    }
}

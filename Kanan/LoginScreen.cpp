#include <algorithm>
#include <cstring>
#include <string>
#include <vector>

#include <imgui.h>

#include <Scan.hpp>
#include <Patch.hpp>

#include "Log.hpp"
#include "LoginScreen.hpp"

using namespace std;

namespace kanan {
    namespace {
        // 700.2 x64 client: the login scenes (pleione::CLoginScene*) and their RTTI moved from
        // client.exe to Pleione.dll (the x64 Client.exe has no CLogin* strings at all). The
        // patched logic is pleione::CLoginHandler::CLoginHandler (Pleione FUN_1800cf280): it
        // either builds an event scene or picks a weighted-random factory from a 9-entry table
        // and stores the scene pointer at handler+0x10.
        //
        // The old x86 code walked 4-byte absolute pointers (TypeDescriptor address -> COL ->
        // vtable -> code ref). In x64 the RTTI structures are image-relative:
        //   TypeDescriptor:  { void* pVFTable; void* spare; char name[]; }  -> name at TD+0x10
        //   COL (0x18 bytes):{ u32 signature(==1); u32 offset; u32 cdOffset;
        //                       u32 pTypeDescriptor (RVA); u32 pClassDescriptor (RVA);
        //                       u32 pSelf (RVA of the COL itself); }
        //   vtable: the 8-byte absolute COL VA sits at vtable-8; the vtable is the 8 bytes after
        //           that pointer.
        //   constructor: the only "lea reg,[rip+disp32]" to the vtable; its containing function
        //           is found through the image's .pdata (RUNTIME_FUNCTION) table (x64 functions
        //           carry no fixed prologue to scan back for).
        constexpr const char* kLoginSceneRttiName = ".?AVCLoginScene";
        constexpr size_t kLoginSceneRttiNameLength = 15; // ".?AVCLoginScene" without the terminator

        // All login-handler code lives in Pleione.dll.
        constexpr const char* kTargetModule = "Pleione.dll";

        // pleione::CLoginHandler::CLoginHandler (0x1800cf280 in 700.2), event gate:
        //   cmp eax,3 / jne 0x1800cf396 / <Nekojima time window> / mov ecx,0x90 / call operator_new
        //   / mov rcx,rax / call CLoginScene_Nekojima::ctor
        // Patching the jne at +3 to "jmp +0x16" (EB 16) always enters the Nekojima create block
        // (0x1800cf36f), which is a plain one-argument (rcx = this) class creation block; its
        // size immediate and its constructor call are then patched for the chosen class.
        constexpr auto loginHandlerGatePattern =
            "83 F8 03 75 3D 48 B8 ? ? ? ? ? ? ? ? 48 01 C6 48 81 FE ? ? ? ? 73 27";
        constexpr uintptr_t loginHandlerGateJumpOffset = 3;

        // The Nekojima create block inside the handler:
        //   mov ecx,0x90 / call operator_new / mov [rbp-0x18],rax / mov rcx,rax / call ctor
        constexpr auto loginHandlerCreateBlockPattern =
            "B9 90 00 00 00 E8 ? ? ? ? 48 89 45 E8 48 89 C1 E8 ? ? ? ?";
        constexpr uintptr_t loginHandlerCreateSizeOffset = 1;    // imm32 of "mov ecx,0x90"
        constexpr uintptr_t loginHandlerCreateCallOffset = 17;   // the "call ctor" E8
        constexpr uint32_t loginHandlerCreateMinSize = 0x90;     // the engine's own allocation

        // GreatHall (rdx = const Vector4*) and G13S1 (rdx = const wchar_t* path) have two-argument
        // constructors, so they are reached through their own handler blocks (which set rdx), not
        // through the rcx-only create block above.
        //
        //   feature gate (0x1800cf3bd): mov edx,0x1c9 / call IsEnable / test al,al / je skip
        constexpr auto featureGatePattern =
            "BA C9 01 00 00 FF 15 ? ? ? ? 84 C0 0F 84 ? ? ? ? 48 8D 0D ? ? ? ? E8 ? ? ? ? 84 C0 74 ?";
        constexpr uintptr_t featureGateJumpOffset = 13;          // the "je" after "test al,al"
        //   GreatHall pre-checks (0x1800cf3dc): test al,al / je A / lea rcx,... / call / test al,al / je B / mov ecx,0xb0
        constexpr auto greatHallCheckPattern =
            "84 C0 74 ? 48 8D 0D ? ? ? ? E8 ? ? ? ? 84 C0 74 ? B9 B0 00 00 00 E8";
        constexpr uintptr_t greatHallCheckOneOffset = 2;
        constexpr uintptr_t greatHallCheckTwoOffset = 18;
        //   G13S1 pre-check (0x1800cf41b): test al,al / je skip / mov ecx,0x48
        constexpr auto g13s1CheckPattern = "84 C0 74 ? B9 48 00 00 00 E8";
        constexpr uintptr_t g13s1CheckJumpOffset = 2;

        struct ModuleInfo {
            uintptr_t base{ 0 };
            size_t size{ 0 };
            uintptr_t text{ 0 };
            size_t textSize{ 0 };
            uintptr_t rdata{ 0 };
            size_t rdataSize{ 0 };
            const RUNTIME_FUNCTION* runtimeFunctions{ nullptr };
            size_t runtimeFunctionCount{ 0 };
            // Every section's mapped range (the RTTI type-descriptor names live in .data, the
            // COLs and vtables in .rdata, so the name scan walks the sections).
            uintptr_t sectionStarts[16]{};
            size_t sectionSizes[16]{};
            int sectionCount{ 0 };
        };

        // Reads the x64 PE headers of a loaded module: the .text and .rdata ranges and the
        // exception directory (.pdata: one RUNTIME_FUNCTION per function, MSVC x64 only).
        bool getModuleInfo(HMODULE module, ModuleInfo& info) {
            if (module == nullptr) {
                return false;
            }

            auto base = (uintptr_t)module;
            auto dos = (const IMAGE_DOS_HEADER*)base;

            if (dos->e_magic != IMAGE_DOS_SIGNATURE) {
                return false;
            }

            auto nt = (const IMAGE_NT_HEADERS64*)(base + dos->e_lfanew);

            if (nt->Signature != IMAGE_NT_SIGNATURE || nt->OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR64_MAGIC) {
                return false;
            }

            info.base = base;
            info.size = nt->OptionalHeader.SizeOfImage;

            auto& exceptionDir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXCEPTION];
            info.runtimeFunctions = (const RUNTIME_FUNCTION*)(base + exceptionDir.VirtualAddress);
            info.runtimeFunctionCount = exceptionDir.Size / sizeof(RUNTIME_FUNCTION);

            auto section = IMAGE_FIRST_SECTION(nt);

            for (WORD i = 0; i < nt->FileHeader.NumberOfSections; ++i, ++section) {
                auto start = base + section->VirtualAddress;
                auto size = (size_t)section->Misc.VirtualSize;

                if (size == 0) {
                    size = section->SizeOfRawData;
                }

                if ((section->Characteristics & IMAGE_SCN_MEM_EXECUTE) != 0 && size > info.textSize) {
                    info.text = start;
                    info.textSize = size;
                }
                else if ((section->Characteristics & IMAGE_SCN_CNT_INITIALIZED_DATA) != 0 &&
                    (section->Characteristics & IMAGE_SCN_MEM_WRITE) == 0 && size > info.rdataSize) {
                    info.rdata = start;
                    info.rdataSize = size;
                }

                if (info.sectionCount < (int)(sizeof(info.sectionStarts) / sizeof(info.sectionStarts[0]))) {
                    info.sectionStarts[info.sectionCount] = start;
                    info.sectionSizes[info.sectionCount] = size;
                    ++info.sectionCount;
                }
            }

            return info.runtimeFunctions != nullptr && info.runtimeFunctionCount != 0 &&
                info.text != 0 && info.rdata != 0;
        }

        // The start of the function that contains address, from the .pdata table.
        uintptr_t findFunctionStart(const ModuleInfo& m, uintptr_t address) {
            auto rva = (uint32_t)(address - m.base);

            for (size_t i = 0; i < m.runtimeFunctionCount; ++i) {
                auto& f = m.runtimeFunctions[i];

                if (f.BeginAddress <= rva && rva < f.EndAddress) {
                    return m.base + f.BeginAddress;
                }
            }

            return 0;
        }

        // Finds the x64 RTTICompleteObjectLocator whose pTypeDescriptor points at this
        // TypeDescriptor (RVA) and whose pSelf field matches its own RVA.
        uintptr_t findRttiCompleteObjectLocator(const ModuleInfo& m, uint32_t typeDescriptorRva) {
            auto end = m.rdata + m.rdataSize;

            for (auto p = m.rdata; p + 0x18 <= end; p += 4) {
                if (*(const uint32_t*)p != typeDescriptorRva) {
                    continue;
                }

                auto col = p - 0xC; // pTypeDescriptor is at COL+0xC

                if (col < m.rdata) {
                    continue;
                }

                if (*(const uint32_t*)col != 1) {                                // signature
                    continue;
                }

                if (*(const uint32_t*)(col + 0x14) != (uint32_t)(col - m.base)) { // pSelf
                    continue;
                }

                return col;
            }

            return 0;
        }

        // Returns the address of the first "48/4C 8D /r [rip+disp32]" in .text whose target is
        // the given address, or 0.
        uintptr_t findRipRelativeLea(const ModuleInfo& m, uintptr_t target) {
            auto textEnd = m.text + m.textSize;

            for (auto p = m.text; p + 7 <= textEnd; ++p) {
                auto b = (const uint8_t*)p;

                if ((b[0] != 0x48 && b[0] != 0x4C) || b[1] != 0x8D || (b[2] & 0xC7) != 0x05) {
                    continue;
                }

                auto disp = *(const int32_t*)(p + 3);

                if ((uintptr_t)(p + 7 + (intptr_t)disp) == target) {
                    return p;
                }
            }

            return 0;
        }

        // Follows COL -> vtable (the qword pointing at the COL, vtable = right after it) -> the
        // single "lea" to the vtable in .text -> the constructor that contains that lea.
        bool findVtableAndConstructor(const ModuleInfo& m, uintptr_t col, uintptr_t& vtable, uintptr_t& constructor) {
            auto end = m.rdata + m.rdataSize - sizeof(uint64_t);

            for (auto p = (m.rdata + 7) & ~(uintptr_t)7; p <= end; p += 8) {
                if (*(const uint64_t*)p != (uint64_t)col) {
                    continue;
                }

                auto candidate = p + 8;
                auto ref = findRipRelativeLea(m, candidate);

                if (ref == 0) {
                    continue;
                }

                auto fn = findFunctionStart(m, ref);

                if (fn == 0) {
                    continue;
                }

                vtable = candidate;
                constructor = fn;
                return true;
            }

            return false;
        }

        // Object size the 700.2 client allocates for each login scene class (from the
        // constructors' field stores and the engine's factory functions; the old x86 client
        // allocated one fixed 0x80 for every class).
        struct LoginSceneSize {
            const char* name;
            uint32_t size;
        };

        constexpr LoginSceneSize kLoginSceneSizes[] = {
            { "CLoginScene", 0x38 },
            { "CLoginScene_Morian", 0x50 },
            { "CLoginScene_IriaManaTunnel", 0x90 },
            { "CLoginScene_IriaStatue", 0x90 },
            { "CLoginScene_IriaCamp", 0x90 },
            { "CLoginScene_Neamhain", 0x98 },
            { "CLoginScene_Nekojima", 0x90 },
            { "CLoginScene_GreatHall", 0xB0 },
            { "CLoginScene_G13S1", 0x48 },
            { "CLoginScene_Alchemist", 0x90 },
            { "CLoginScene_Falias", 0x90 },
        };

        uint32_t loginSceneSize(const string& name) {
            for (auto& entry : kLoginSceneSizes) {
                if (name == entry.name) {
                    return entry.size;
                }
            }

            // Unknown class: the handler's own default allocation is the safest guess.
            return loginHandlerCreateMinSize;
        }
    }

    LoginScreen::LoginScreen()
        : m_isEnabled{ false },
        m_isApplied{ false },
        m_loginScenes{},
        m_choice{ 0 },
        m_comboStr{ "" },
        m_isDebug{ false }
    {
        log("[LoginScreen] Entering constructor...");

        HMODULE mod = GetModuleHandleA(kTargetModule);
        ModuleInfo info{};

        if (!getModuleInfo(mod, info)) {
            log("[LoginScreen] Failed to read the PE headers of %s", kTargetModule);
            log("[LoginScreen] Leaving constructor.");
            return;
        }

        // Every pleione::CLoginScene* class has one RTTI type descriptor whose name starts with
        // ".?AVCLoginScene" (11 of them in 700.2). The descriptor names live in .data while the
        // COLs and vtables are in .rdata, so the name scan walks every section.
        auto tryAddClass = [&](uintptr_t p) {
            std::string name((const char*)p + 5);
            name = name.substr(0, name.find('@'));

            if (name.find("XmlLoad") != string::npos) {
                // Old x86 client had CLoginScene_XmlLoad* helper types; the filter stays in case
                // a build brings them back.
                return;
            }

            auto typeDescriptor = p - 0x10; // the TypeDescriptor's name field is at TD+0x10
            auto typeDescriptorRva = (uint32_t)(typeDescriptor - info.base);

            auto col = findRttiCompleteObjectLocator(info, typeDescriptorRva);

            uintptr_t vtable = 0;
            uintptr_t constructor = 0;

            if (col != 0 && findVtableAndConstructor(info, col, vtable, constructor)) {
                if (m_isDebug) {
                    log("[LoginScreen] %s: TD %p, COL %p, vtable %p, ctor %p",
                        name.c_str(), (void*)typeDescriptor, (void*)col, (void*)vtable, (void*)constructor);
                }

                m_loginScenes.push_back(LoginSceneElement(name, constructor));
            }
            else {
                // The abstract base CLoginScene has no constructor referring to its vtable, so it
                // ends up here and is left out of the list.
                log("[LoginScreen] Failed to resolve the class of %s (COL %p)", name.c_str(), (void*)col);
            }
        };

        for (int s = 0; s < info.sectionCount; ++s) {
            auto begin = info.sectionStarts[s];
            auto end = begin + info.sectionSizes[s];

            if (info.sectionSizes[s] < kLoginSceneRttiNameLength) {
                continue;
            }

            for (auto p = begin; p + kLoginSceneRttiNameLength < end; p += 4) {
                if (memcmp((const void*)p, kLoginSceneRttiName, kLoginSceneRttiNameLength) != 0) {
                    continue;
                }

                tryAddClass(p);
            }
        }

        for (auto& scene : m_loginScenes) {
            m_comboStr += scene.m_name;
            m_comboStr.push_back('\0');
        }

        m_comboStr.push_back('\0');

        log("[LoginScreen] Found %zu login scenes", m_loginScenes.size());
        log("[LoginScreen] Leaving constructor.");
    }

    void LoginScreen::onUI() {
        if (ImGui::CollapsingHeader("Login Screen")) {
            ImGui::TextWrapped(
                "Change Login Screen"
                "NOTE: You must restart the game after changing settings for this mod."
            );
            ImGui::Spacing();

            ImGui::Checkbox("Change Login Screen", &m_isEnabled);

            if (ImGui::Combo("Login Scene", &m_choice, m_comboStr.c_str())) {
                m_sceneName = m_loginScenes[m_choice].m_name;
            }
        }
    }

    void LoginScreen::onConfigLoad(const Config& cfg) {
        m_isEnabled = cfg.get<bool>("LoginScreen.Enabled").value_or(false);

        m_sceneName = cfg.get("LoginScreen.SceneName").value_or("");

        for (size_t i = 0; i < m_loginScenes.size(); ++i)
        {
            if (m_loginScenes[i].m_name == m_sceneName)
                m_choice = i;
        }

        if (m_isEnabled) {
            apply();
        }
    }

    void LoginScreen::onConfigSave(Config& cfg) {
        cfg.set<bool>("LoginScreen.Enabled", m_isEnabled);
        cfg.set("LoginScreen.SceneName", m_sceneName);
    }

    void LoginScreen::apply()
    {
        if (m_isApplied) return;

        uintptr_t constructorAddr = 0;

        for (auto& scene : m_loginScenes)
        {
            if (scene.m_name == m_sceneName)
                constructorAddr = scene.m_constructorAddr;
        }

        if (constructorAddr == 0) {
            log("[LoginScreen] The chosen login scene (%s) is not available", m_sceneName.c_str());
            return;
        }

        // 700.2: pleione::CLoginHandler::CLoginHandler (Pleione.dll FUN_1800cf280) creates the
        // login scene. The two special scenes with two-argument constructors (GreatHall,
        // G13S1) are reached through their own blocks in the handler; everyone else is built by
        // the one-argument create block that the gate jump reaches.
        const bool isGreatHall = (m_sceneName == "CLoginScene_GreatHall");
        const bool isG13S1 = (m_sceneName == "CLoginScene_G13S1");

        if (isGreatHall || isG13S1) {
            // Drop the feature gate (0x1c9): always enter the feature block.
            auto featureGate = scan(kTargetModule, featureGatePattern);

            if (!featureGate || *(uint8_t*)(*featureGate + featureGateJumpOffset) != 0x0F) {
                log("[LoginScreen] Failed to find the login handler feature gate");
                return;
            }

            Patch gatePatch{};
            gatePatch.address = *featureGate + featureGateJumpOffset;
            gatePatch.bytes = { 0x90, 0x90, 0x90, 0x90, 0x90, 0x90 }; // je -> nop
            patch(gatePatch);

            if (isGreatHall) {
                // Ignore both file-existence checks (the two "je skip" after the test al,al) so
                // the GreatHall block (mov ecx,0xb0; operator new; lea rdx,[..]; call ctor) runs.
                auto checks = scan(kTargetModule, greatHallCheckPattern);

                if (!checks ||
                    *(uint8_t*)(*checks + greatHallCheckOneOffset) != 0x74 ||
                    *(uint8_t*)(*checks + greatHallCheckTwoOffset) != 0x74) {
                    log("[LoginScreen] Failed to find the GreatHall checks");
                    return;
                }

                Patch one{};
                one.address = *checks + greatHallCheckOneOffset;
                one.bytes = { 0x90, 0x90 };
                patch(one);

                Patch two{};
                two.address = *checks + greatHallCheckTwoOffset;
                two.bytes = { 0x90, 0x90 };
                patch(two);
            }
            else {
                // G13S1: jump past the first check straight to the second check path, and ignore
                // the halloween-file existence check, so the G13S1 block (mov ecx,0x48; operator
                // new; lea rdx,[..]; call ctor) runs.
                auto ghChecks = scan(kTargetModule, greatHallCheckPattern);

                if (!ghChecks || *(uint8_t*)(*ghChecks + greatHallCheckOneOffset) != 0x74) {
                    log("[LoginScreen] Failed to find the GreatHall checks");
                    return;
                }

                Patch skip{};
                skip.address = *ghChecks + greatHallCheckOneOffset;
                skip.bytes = { 0xEB }; // jnz +0x2f: jump over the GreatHall block to its "skip" target
                patch(skip);

                auto g13Check = scan(kTargetModule, g13s1CheckPattern);

                if (!g13Check || *(uint8_t*)(*g13Check + g13s1CheckJumpOffset) != 0x74) {
                    log("[LoginScreen] Failed to find the G13S1 check");
                    return;
                }

                Patch ignore{};
                ignore.address = *g13Check + g13s1CheckJumpOffset;
                ignore.bytes = { 0x90, 0x90 };
                patch(ignore);
            }

            m_isApplied = true;
            log("[LoginScreen] Patched the login handler for %s", m_sceneName.c_str());
            return;
        }

        // One-argument constructors: force the gate jump into the create block, set its
        // allocation size, and retarget its constructor call.
        auto gate = scan(kTargetModule, loginHandlerGatePattern);

        if (!gate || *(uint8_t*)(*gate + loginHandlerGateJumpOffset) != 0x75) {
            log("[LoginScreen] Failed to find the login handler gate");
            return;
        }

        auto block = scan(kTargetModule, loginHandlerCreateBlockPattern);

        if (!block || *(uint8_t*)(*block) != 0xB9 ||
            *(uint8_t*)(*block + loginHandlerCreateCallOffset) != 0xE8) {
            log("[LoginScreen] Failed to find the login scene create block");
            return;
        }

        auto sizeAddr = *block + loginHandlerCreateSizeOffset;
        auto callAddr = *block + loginHandlerCreateCallOffset;
        auto size = max<uint32_t>(loginHandlerCreateMinSize, loginSceneSize(m_sceneName));

        // "jne 0x1800cf396" -> "jmp 0x1800cf36f" (the create block right after the skipped test).
        Patch gatePatch{};
        gatePatch.address = *gate + loginHandlerGateJumpOffset;
        gatePatch.bytes = { 0xEB, 0x16 };
        patch(gatePatch);

        // Allocation size: little-endian uint32 (engine default 0x90; 0x98 for Neamhain).
        Patch sizePatch{};
        sizePatch.address = sizeAddr;
        sizePatch.bytes = {
            (int16_t)(size & 0xFF), (int16_t)((size >> 8) & 0xFF),
            (int16_t)((size >> 16) & 0xFF), (int16_t)((size >> 24) & 0xFF)
        };
        patch(sizePatch);

        // Retarget the constructor call ("call rel32" at callAddr).
        auto rel = (int32_t)(constructorAddr - (callAddr + 5));
        auto bytes = (uint8_t*)&rel;

        Patch callPatch{};
        callPatch.address = callAddr + 1;
        callPatch.bytes = { bytes[0], bytes[1], bytes[2], bytes[3] };
        patch(callPatch);

        m_isApplied = true;
        log("[LoginScreen] Patched the login handler for %s (ctor %p, size 0x%x)",
            m_sceneName.c_str(), (void*)constructorAddr, size);
    }
}

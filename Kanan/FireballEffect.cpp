#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif

#include <winsock2.h>
#include <ws2tcpip.h>
#include <Windows.h>
#include <shellapi.h>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <filesystem>
#include <fstream>
#include <string>
#include <unordered_map>
#include <vector>

#pragma comment(lib, "ws2_32.lib")

#include <miniz.h>
#include <imgui.h>
#include <json.hpp>

#include <Config.hpp>
#include <Scan.hpp>
#include <String.hpp>

#include "FireballEffect.hpp"
#include "Kanan.hpp"
#include "Log.hpp"
#include "MabiPacket.h"

using namespace std;
using nlohmann::json;
namespace fs = std::filesystem;

namespace kanan {
    namespace {
        // ---- Silent Loopback HTTP Bridge (127.0.0.1:47393 — Fireball FX Studio -> KananFireballFX/) ----
        constexpr uint16_t kFxBridgePort = 47393;
        constexpr size_t kMaxFxBridgeUploadBytes = 48u * 1024u * 1024u;

        // ---- Verified MabiPro G13 ESL.dll / Renderer2.dll ABI types ----
        struct EslStringW {
            void* data{ nullptr };
        };

        struct EmitterVector {
            uintptr_t begin;
            uintptr_t end;
            uintptr_t cap;
        };

        // ESL.dll CStringT<wchar_t> exports
        using EslStrCtorWFn       = EslStringW* (__fastcall*)(EslStringW* self, const wchar_t* text);
        using EslStrDtorWFn       = void (__fastcall*)(EslStringW* self);
        using EslStrSafeContentFn = const wchar_t* (__fastcall*)(const EslStringW* self);

        // Renderer2.dll exports
        using ResMgrEffectMgrFn       = void* (__fastcall*)(void* resMgr);
        using EffMgrLoadXmlStrFn      = bool (__fastcall*)(void* effMgr, const EslStringW* xmlStr, bool overwrite);
        using EffMgrGetEmitterTypeFn  = void* (__fastcall*)(void* effMgr, const EslStringW* name);
        using EffBaseMakeRefFn        = uint32_t (__fastcall*)(void* effBase);
        using EffBaseDestroyFn        = void (__fastcall*)(void* effBase);
        using TexMgrFindTexFn         = void* (__fastcall*)(void* texMgr, const EslStringW* name);
        using TexMgrLoadImmFn         = bool (__fastcall*)(void* texMgr, const EslStringW* name, const EslStringW* path);
        using TexMgrLoadImmMemFn      = bool (__fastcall*)(void* texMgr, const EslStringW* name, const uint8_t* bytes, uint32_t len);
        using TexMgrInvOrderFn        = void (__fastcall*)(void* texMgr);
        using MatMgrGetMatIdFn        = uint32_t (__fastcall*)(void* matMgr, const EslStringW* matName);
        using MatMgrFindFn            = const void* (__fastcall*)(void* matMgr, const EslStringW* matName);
        using MatMgrGetMatIdFromTexFn = uint32_t (__fastcall*)(void* matMgr, const EslStringW* texName);
        using MatMgrRegisterTexFn     = bool (__fastcall*)(void* matMgr, const EslStringW* texName, uint32_t matId);
        using EffPlayerAddEffectFn    = bool (__fastcall*)(void* ep, const EslStringW* emitterName, const EslStringW* instName, uint32_t* outIdx, bool flag);
        using EffPlayerPlayFn         = void (__fastcall*)(void* ep, uint32_t idx, uint32_t time, bool restart, bool flag);
        using EffPlayerSetSizeRateFn  = void (__fastcall*)(void* ep, uint32_t idx, float rate);
        using EffPlayerGetPlayLenFn   = uint32_t (__fastcall*)(void* ep, uint32_t idx);
        using EffPlayerSetPlayLenFn   = void (__fastcall*)(void* ep, uint32_t idx, uint32_t lengthMs);

        // Verified vtable helpers
        using RendererIsInitFn         = bool (__fastcall*)(void* rendererObj);
        using RendererGetCtxFn         = void* (__fastcall*)(void* rendererObj);
        using CtxGetSubMgrFn           = void* (__fastcall*)(void* ctx);
        using EmitterTypeDestroyPrimFn = void (__fastcall*)(void* emitterType, void* primitive);

        // 700.2 (x64) Pleione.dll fireball boom tick handler: FUN_18031bdb0 (0x18031BDB0, 1197
        // bytes), slot [3] of the fireball_effect_handler vtable (vtable 0x1808BFEA8, slot pointer
        // at 0x1808BFEC0, RTTI .?AVfireball_effect_handler@?A0x65A775AF@@). 1-of-1 pattern; the
        // old x86 pattern (6A ? B8 ? ? ? ? E8 ... 2B 43 ?) no longer exists.
        //
        // x64: void FireballTick(void* controller /*rcx, this*/, void* owner /*rdx*/); returns void.
        // The done byte is at controller+0x30 and the propId (uint64_t) the mod reads is at
        // controller+0x38 (old x86 +0x30; +0x30 is now the flag byte).
        constexpr auto kFireballTickPattern =
            "55 41 57 41 56 41 54 56 57 53 48 81 EC ? ? ? ? 48 8D AC 24 ? ? ? ? 44 0F 29 45 ? "
            "0F 29 7D ? 0F 29 75 ? 48 C7 45 ? FE FF FF FF 80 79 30 00 0F 85 ? ? ? ? "
            "48 89 D7 48 89 CE FF 15 ? ? ? ? 2B 46 2C";
        using FireballTickFn = void (__fastcall*)(void* controller, void* owner);

        // Resolved exports
        EslStrCtorWFn           g_strCtorW = nullptr;
        EslStrDtorWFn           g_strDtorW = nullptr;
        EslStrSafeContentFn     g_strGetSafe = nullptr;

        void*                   g_rendererBlockPtr = nullptr; // pointer-to-pointer (mov ecx, [g_cRendererBlock])
        void*                   g_resourceMgrBlock = nullptr; // in-place CResourceMgr object
        ResMgrEffectMgrFn       g_resMgrEffectMgr = nullptr;
        EffMgrLoadXmlStrFn      g_effMgrLoadXmlStr = nullptr;
        EffMgrGetEmitterTypeFn  g_effMgrGetEmitterType = nullptr;
        EffBaseMakeRefFn        g_effBaseMakeRef = nullptr;
        EffBaseDestroyFn        g_effBaseDestroy = nullptr;
        TexMgrFindTexFn         g_texMgrFindTex = nullptr;
        TexMgrLoadImmFn         g_texMgrLoadImm = nullptr;
        TexMgrLoadImmMemFn      g_texMgrLoadImmMem = nullptr;
        TexMgrInvOrderFn        g_texMgrInvOrder = nullptr;
        MatMgrGetMatIdFn        g_matMgrGetMatId = nullptr;
        MatMgrFindFn            g_matMgrFind = nullptr;

        // 605.0 dropped the ?GetMaterialId@CMaterialMgr export (it had no internal callers).
        // ?Find is still exported; GetMaterialId was Find + reading the id out of the material.
        uint32_t materialIdForName(void* matMgr, const EslStringW* matName) {
            if (g_matMgrGetMatId != nullptr) {
                return g_matMgrGetMatId(matMgr, matName);
            }

            if (g_matMgrFind == nullptr || matName == nullptr) {
                return 0;
            }

            const uint8_t* material = static_cast<const uint8_t*>(g_matMgrFind(matMgr, matName));
            if (material == nullptr) {
                return 0;
            }

            // 700.2: material + 0x58 is the pointer to the id holder (was +0x30 in 606.1);
            // verified in CMaterialMgr::GetMaterialIdFromTextureName (0x1800026F6), which reads
            // **(uint32_t**)(material + 0x58); 606.1 read material + 8 -> +0x30.
            const uint8_t* holder = *reinterpret_cast<const uint8_t* const*>(material + 0x58);
            return holder != nullptr ? *reinterpret_cast<const uint32_t*>(holder) : 0u;
        }
        MatMgrGetMatIdFromTexFn g_matMgrGetMatIdFromTex = nullptr;
        MatMgrRegisterTexFn     g_matMgrRegisterTex = nullptr;
        void*                   g_addEffectAddr = nullptr;
        void*                   g_playAddr = nullptr;
        EffPlayerSetSizeRateFn  g_epSetSizeRate = nullptr;
        EffPlayerGetPlayLenFn   g_epGetPlayLen = nullptr;
        EffPlayerSetPlayLenFn   g_epSetPlayLen = nullptr;

        FireballEffect* g_instance = nullptr;
        thread_local bool g_inHook = false;
        thread_local uint64_t g_activeFireballPropId = 0;

        class ScopedEslStringW {
        public:
            explicit ScopedEslStringW(const wchar_t* text) {
                if (g_strCtorW != nullptr) {
                    g_strCtorW(&m_str, text ? text : L"");
                    m_valid = true;
                }
            }
            ~ScopedEslStringW() {
                if (m_valid && g_strDtorW != nullptr) {
                    g_strDtorW(&m_str);
                }
            }
            ScopedEslStringW(const ScopedEslStringW&) = delete;
            ScopedEslStringW& operator=(const ScopedEslStringW&) = delete;

            const EslStringW* ptr() const { return &m_str; }
            bool valid() const { return m_valid; }

        private:
            EslStringW m_str{};
            bool m_valid{ false };
        };

        const wchar_t* safeEslContent(const void* eslStr) {
            if (eslStr == nullptr || g_strGetSafe == nullptr) {
                return L"";
            }
            const wchar_t* p = g_strGetSafe(reinterpret_cast<const EslStringW*>(eslStr));
            return p ? p : L"";
        }

        std::wstring utf8ToWide(const std::string& s) {
            if (s.empty()) {
                return {};
            }
            int len = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
            if (len <= 0) {
                return widen(s);
            }
            std::wstring out(static_cast<size_t>(len), L'\0');
            MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), out.data(), len);
            return out;
        }

        std::string toLowerAscii(std::string s) {
            for (auto& ch : s) {
                if (ch >= 'A' && ch <= 'Z') {
                    ch = static_cast<char>(ch - 'A' + 'a');
                }
            }
            return s;
        }

        std::wstring toLowerW(std::wstring s) {
            for (auto& ch : s) {
                if (ch >= L'A' && ch <= L'Z') {
                    ch = static_cast<wchar_t>(ch - L'A' + L'a');
                }
            }
            return s;
        }

        std::string normalizeZipEntryPath(const std::string& raw) {
            std::string s = raw;
            for (auto& c : s) {
                if (c == '\\') c = '/';
            }
            while (!s.empty() && (s.front() == '/' || s.front() == '.')) {
                if (s.size() >= 2 && s[0] == '.' && s[1] == '/') {
                    s.erase(0, 2);
                }
                else if (s.front() == '/') {
                    s.erase(0, 1);
                }
                else {
                    break;
                }
            }
            return toLowerAscii(s);
        }

        std::string urlDecode(const std::string& in) {
            std::string out;
            out.reserve(in.size());
            auto hexVal = [](char c) -> int {
                if (c >= '0' && c <= '9') return c - '0';
                if (c >= 'a' && c <= 'f') return c - 'a' + 10;
                if (c >= 'A' && c <= 'F') return c - 'A' + 10;
                return -1;
            };
            for (size_t i = 0; i < in.size(); ++i) {
                if (in[i] == '%' && i + 2 < in.size()) {
                    int hi = hexVal(in[i + 1]);
                    int lo = hexVal(in[i + 2]);
                    if (hi >= 0 && lo >= 0) {
                        out.push_back(static_cast<char>((hi << 4) | lo));
                        i += 2;
                        continue;
                    }
                }
                out.push_back(in[i] == '+' ? ' ' : in[i]);
            }
            return out;
        }

        std::string sanitizeBridgeFilename(const std::string& raw) {
            std::string s = urlDecode(raw);
            auto sl = s.find_last_of("/\\");
            if (sl != std::string::npos) s = s.substr(sl + 1);
            std::string out;
            out.reserve(s.size());
            for (unsigned char c : s) {
                if (c < 0x20 || c == '<' || c == '>' || c == ':' || c == '"' ||
                    c == '/' || c == '\\' || c == '|' || c == '?' || c == '*')
                {
                    continue;
                }
                out.push_back(static_cast<char>(c));
            }
            while (!out.empty() && (out.front() == ' ' || out.front() == '.' || out.front() == '_')) out.erase(out.begin());
            while (!out.empty() && (out.back() == ' ' || out.back() == '.')) out.pop_back();
            return out;
        }

        bool sendAllSock(SOCKET sock, const char* data, size_t len) {
            size_t sent = 0;
            while (sent < len) {
                int n = send(sock, data + sent, static_cast<int>((std::min<size_t>)(len - sent, 65536u)), 0);
                if (n <= 0) return false;
                sent += static_cast<size_t>(n);
            }
            return true;
        }

        void sendHttpJson(SOCKET sock, int code, const char* statusText, const std::string& body) {
            char hdr[640]{};
            int n = sprintf_s(hdr,
                "HTTP/1.1 %d %s\r\n"
                "Content-Type: application/json; charset=utf-8\r\n"
                "Content-Length: %zu\r\n"
                "Access-Control-Allow-Origin: *\r\n"
                "Access-Control-Allow-Methods: GET, POST, OPTIONS\r\n"
                "Access-Control-Allow-Headers: Content-Type\r\n"
                "Access-Control-Allow-Private-Network: true\r\n"
                "Cache-Control: no-store\r\n"
                "Connection: close\r\n\r\n",
                code, statusText, body.size());
            if (n > 0) sendAllSock(sock, hdr, static_cast<size_t>(n));
            if (!body.empty()) sendAllSock(sock, body.data(), body.size());
        }

        std::string parseQueryParam(const std::string& query, const std::string& key) {
            size_t pos = 0;
            while (pos < query.size()) {
                size_t amp = query.find('&', pos);
                std::string part = (amp == std::string::npos) ? query.substr(pos) : query.substr(pos, amp - pos);
                size_t eq = part.find('=');
                if (eq != std::string::npos && part.substr(0, eq) == key) {
                    return urlDecode(part.substr(eq + 1));
                }
                if (amp == std::string::npos) break;
                pos = amp + 1;
            }
            return {};
        }

        bool getRendererSubManagers(void*& outTexMgr, void*& outMatMgr, void*& outEffMgr) {
            outTexMgr = nullptr;
            outMatMgr = nullptr;
            outEffMgr = nullptr;

            // 700.2 (x64) Renderer2 walk, verified against the 700.2 export table and vtables:
            //   * ?g_cRendererBlock@pleione@@3PEAEEA (0x1802A0DD0) is the pointer variable that
            //     Renderer2 startup (FUN_180089d82) fills with &g_cRendererContextBlock
            //     (0x1802A0DD8, the CRendererContext object); dereference it once.
            //   * CRendererContext vtable 0x1801BAFD8: slot 3 = IsInitialized (0x18008A736),
            //     slot 7 = Device() returning the CDeviceContext (0x18008B4D8; old x86 byte
            //     offsets 0x0C / 0x1C were slots 3 / 7, so the slot indices are unchanged and
            //     the x64 byte offsets are 0x18 / 0x38).
            //   * CDeviceContext vtable 0x1801BEBE8: slot 48 = TextureMgr (0x18004B6BE), slot 49 =
            //     MaterialMgr (0x18004B6C4); old x86 byte offsets 0xC0 / 0xC4 were the same
            //     slots 48 / 49 (x64 byte offsets 0x180 / 0x188).
            //   * ?g_cResourceMgrBlock@pleione@@3PAEA (0x1802A1620) is still an in-place object;
            //     EffectMgr comes from the same CResourceMgr::EffectMgr call as before (the
            //     returned EffectMgr is the CEffectMgr behind g_cResourceMgrBlock).
            if (g_rendererBlockPtr == nullptr || g_resourceMgrBlock == nullptr || g_resMgrEffectMgr == nullptr) {
                return false;
            }

            void* rendererContext = *reinterpret_cast<void**>(g_rendererBlockPtr);
            if (rendererContext == nullptr) {
                return false;
            }

            auto** contextVtbl = *reinterpret_cast<void***>(rendererContext);
            if (contextVtbl == nullptr || contextVtbl[3] == nullptr || contextVtbl[7] == nullptr) {
                return false;
            }

            if (!reinterpret_cast<RendererIsInitFn>(contextVtbl[3])(rendererContext)) {
                return false;
            }

            void* deviceContext = reinterpret_cast<RendererGetCtxFn>(contextVtbl[7])(rendererContext);
            if (deviceContext == nullptr) {
                return false;
            }

            auto** deviceVtbl = *reinterpret_cast<void***>(deviceContext);
            if (deviceVtbl == nullptr || deviceVtbl[48] == nullptr || deviceVtbl[49] == nullptr) {
                return false;
            }

            outTexMgr = reinterpret_cast<CtxGetSubMgrFn>(deviceVtbl[48])(deviceContext);
            outMatMgr = reinterpret_cast<CtxGetSubMgrFn>(deviceVtbl[49])(deviceContext);
            outEffMgr = g_resMgrEffectMgr(g_resourceMgrBlock);
            return outTexMgr != nullptr && outMatMgr != nullptr && outEffMgr != nullptr;
        }

        bool readFileBytes(const fs::path& path, std::vector<uint8_t>& out) {
            std::ifstream ifs(path, std::ios::binary | std::ios::ate);
            if (!ifs) {
                return false;
            }
            const auto sz = ifs.tellg();
            if (sz <= 0 || sz > 64 * 1024 * 1024) {
                return false;
            }
            out.resize(static_cast<size_t>(sz));
            ifs.seekg(0, std::ios::beg);
            return static_cast<bool>(ifs.read(reinterpret_cast<char*>(out.data()), sz));
        }

        fs::path fxBundleRootPath() {
            if (g_kanan == nullptr) {
                return {};
            }
            return fs::path(widen(g_kanan->getPath())) / L"KananFireballFX";
        }

        // ---- Static Hook Trampolines ----
        // x64 MSVC member ABI: rcx = this (effectplayer*), then rdx, r8, r9, then stack. There is no
        // edx/this split, so the old dummy `edx` parameters are gone.
        bool __fastcall hookEffectPlayerAddEffect(void* ep, const void* emitterName, const void* instanceName, uint32_t* outIdx, bool flag) {
            if (g_instance != nullptr) {
                return g_instance->handleAddEffect(ep, emitterName, instanceName, outIdx, flag);
            }
            return false;
        }

        void __fastcall hookEffectPlayerPlay(void* ep, uint32_t idx, uint32_t time, bool restart, bool flag) {
            if (g_instance != nullptr) {
                g_instance->handlePlay(ep, idx, time, restart, flag);
            }
        }

        // 700.2: void (controller in rcx, owner context in rdx).
        void __fastcall hookFireballTick(void* controller, void* owner) {
            if (g_instance != nullptr) {
                g_instance->handleFireballTick(controller, owner);
            }
        }
    } // anonymous namespace

    FireballEffect::FireballEffect() {
        log("[FireballEffect] Entering constructor.");

        m_hasSend = false;
        m_hasRecv = true;
        m_isEnabled = false;
        m_op.push_back(0x9090); // NET_SHOW_EFFECT
        m_op.push_back(0x9091); // NET_SHOW_EFFECT (delayed)

        g_instance = this;

        if (resolveExports()) {
            installHooks();
        }
        else {
            m_statusText = "Failed to resolve Renderer2/ESL exports.";
            log("[FireballEffect] %s", m_statusText.c_str());
        }

        startBridgeServer();

        log("[FireballEffect] Leaving constructor.");
    }

    FireballEffect::~FireballEffect() {
        stopBridgeServer();
        m_fbTickHook.reset();
        m_playHook.reset();
        m_addEffectHook.reset();
        if (g_instance == this) {
            g_instance = nullptr;
        }
    }

    bool FireballEffect::resolveExports() {
        HMODULE esl = GetModuleHandleA("ESL.dll");
        HMODULE r2 = GetModuleHandleA("Renderer2.dll");
        if (esl == nullptr || r2 == nullptr) {
            log("[FireballEffect] ESL.dll or Renderer2.dll not loaded.");
            return false;
        }

        // 700.2 (x64) mangling: QAE -> QEAA/QEBA, UBE -> UEBA, ABV -> AEBV, AAV -> AEAV, AAK -> AEAK,
        // PAV -> PEAV, PB_W -> PEB_W, PBE -> PEBE, data 3PAEA -> 3PEAEEA (g_cRendererBlock only).
        g_strCtorW   = reinterpret_cast<EslStrCtorWFn>(GetProcAddress(esl, "??0?$CStringT@_WVunicode_string_trait@esl@@Vunicode_string_implement@2@@esl@@QEAA@PEB_W@Z"));
        g_strDtorW   = reinterpret_cast<EslStrDtorWFn>(GetProcAddress(esl, "??1?$CStringT@_WVunicode_string_trait@esl@@Vunicode_string_implement@2@@esl@@QEAA@XZ"));
        g_strGetSafe = reinterpret_cast<EslStrSafeContentFn>(GetProcAddress(esl, "?GetSafeContent@?$CStringT@_WVunicode_string_trait@esl@@Vunicode_string_implement@2@@esl@@QEBAPEB_WXZ"));

        // 700.2: ?g_cRendererBlock@pleione@@3PEAEEA is a pointer export (unsigned char*), not the
        // block itself (see getRendererSubManagers); ?g_cResourceMgrBlock is unchanged (3PAEA).
        g_rendererBlockPtr      = reinterpret_cast<void*>(GetProcAddress(r2, "?g_cRendererBlock@pleione@@3PEAEEA"));
        g_resourceMgrBlock      = reinterpret_cast<void*>(GetProcAddress(r2, "?g_cResourceMgrBlock@pleione@@3PAEA"));
        g_resMgrEffectMgr       = reinterpret_cast<ResMgrEffectMgrFn>(GetProcAddress(r2, "?EffectMgr@CResourceMgr@pleione@@QEAAAEAVCEffectMgr@2@XZ"));
        g_effMgrLoadXmlStr      = reinterpret_cast<EffMgrLoadXmlStrFn>(GetProcAddress(r2, "?LoadEmitterXMLString@CEffectMgr@pleione@@QEAA_NAEBV?$CStringT@_WVunicode_string_trait@esl@@Vunicode_string_implement@2@@esl@@_N@Z"));
        g_effMgrGetEmitterType  = reinterpret_cast<EffMgrGetEmitterTypeFn>(GetProcAddress(r2, "?GetEmitterType@CEffectMgr@pleione@@QEAAPEAVCEmitterType@2@AEBV?$CStringT@_WVunicode_string_trait@esl@@Vunicode_string_implement@2@@esl@@@Z"));
        g_effBaseMakeRef        = reinterpret_cast<EffBaseMakeRefFn>(GetProcAddress(r2, "?MakeReference@CEffectBase@pleione@@QEAAKXZ"));
        g_effBaseDestroy        = reinterpret_cast<EffBaseDestroyFn>(GetProcAddress(r2, "?Destroy@CEffectBase@pleione@@QEAAXXZ"));
        g_texMgrFindTex         = reinterpret_cast<TexMgrFindTexFn>(GetProcAddress(r2, "?FindTexture@CTextureMgrContext@pleione@@UEBAQEAUtexture@2@AEBV?$CStringT@_WVunicode_string_trait@esl@@Vunicode_string_implement@2@@esl@@@Z"));
        g_texMgrLoadImm         = reinterpret_cast<TexMgrLoadImmFn>(GetProcAddress(r2, "?_LoadImmediate@CTextureMgrContext@pleione@@AEAA_NAEBV?$CStringT@_WVunicode_string_trait@esl@@Vunicode_string_implement@2@@esl@@0@Z"));
        g_texMgrLoadImmMem      = reinterpret_cast<TexMgrLoadImmMemFn>(GetProcAddress(r2, "?_LoadImmediateFromMemory@CTextureMgrContext@pleione@@AEAA_NAEBV?$CStringT@_WVunicode_string_trait@esl@@Vunicode_string_implement@2@@esl@@PEBEK@Z"));
        g_texMgrInvOrder        = reinterpret_cast<TexMgrInvOrderFn>(GetProcAddress(r2, "?InvalidateRenderingOrder@CTextureMgrContext@pleione@@QEAAXXZ"));
        // 700.2: GetMaterialId is still not exported (unchanged x86 name kept on purpose; the lookup
        // just returns null and materialIdForName falls back to ?Find).
        g_matMgrGetMatId        = reinterpret_cast<MatMgrGetMatIdFn>(GetProcAddress(r2, "?GetMaterialId@CMaterialMgr@pleione@@QAEKABV?$CStringT@_WVunicode_string_trait@esl@@Vunicode_string_implement@2@@esl@@@Z"));
        // 605.0+ no longer exports GetMaterialId; ?Find returns the material and the id is read
        // from the material+0x58 -> holder -> uint32 pair (700.2; 606.1 was material+0x30).
        g_matMgrFind            = reinterpret_cast<MatMgrFindFn>(GetProcAddress(r2, "?Find@CMaterialMgr@pleione@@QEAAPEBUmaterial@2@AEBV?$CStringT@_WVunicode_string_trait@esl@@Vunicode_string_implement@2@@esl@@@Z"));
        g_matMgrGetMatIdFromTex = reinterpret_cast<MatMgrGetMatIdFromTexFn>(GetProcAddress(r2, "?GetMaterialIdFromTextureName@CMaterialMgr@pleione@@QEAAKAEBV?$CStringT@_WVunicode_string_trait@esl@@Vunicode_string_implement@2@@esl@@@Z"));
        g_matMgrRegisterTex     = reinterpret_cast<MatMgrRegisterTexFn>(GetProcAddress(r2, "?RegisterTexture@CMaterialMgr@pleione@@QEAA_NAEBV?$CStringT@_WVunicode_string_trait@esl@@Vunicode_string_implement@2@@esl@@K@Z"));
        g_addEffectAddr         = reinterpret_cast<void*>(GetProcAddress(r2, "?AddEffect@effectplayer@pleione@@QEAA_NAEBV?$CStringT@_WVunicode_string_trait@esl@@Vunicode_string_implement@2@@esl@@0AEAK_N@Z"));
        g_playAddr              = reinterpret_cast<void*>(GetProcAddress(r2, "?Play@effectplayer@pleione@@QEAAXKK_N0@Z"));
        g_epSetSizeRate         = reinterpret_cast<EffPlayerSetSizeRateFn>(GetProcAddress(r2, "?SetSizeRate@effectplayer@pleione@@QEAAXKM@Z"));
        g_epGetPlayLen          = reinterpret_cast<EffPlayerGetPlayLenFn>(GetProcAddress(r2, "?GetPlayLength@effectplayer@pleione@@QEAAKK@Z"));
        g_epSetPlayLen          = reinterpret_cast<EffPlayerSetPlayLenFn>(GetProcAddress(r2, "?SetPlayLength@effectplayer@pleione@@QEAAXKK@Z"));

        m_exportsReady =
            g_strCtorW && g_strDtorW && g_strGetSafe &&
            g_rendererBlockPtr && g_resourceMgrBlock && g_resMgrEffectMgr &&
            g_effMgrLoadXmlStr && g_effMgrGetEmitterType &&
            g_effBaseMakeRef && g_effBaseDestroy &&
            g_texMgrFindTex && g_texMgrLoadImm && g_texMgrLoadImmMem && g_texMgrInvOrder &&
            (g_matMgrGetMatId || g_matMgrFind) && g_matMgrGetMatIdFromTex && g_matMgrRegisterTex &&
            g_addEffectAddr && g_playAddr && g_epSetSizeRate;

        return m_exportsReady;
    }

    void FireballEffect::installHooks() {
        m_addEffectHook = make_unique<FunctionHook>(
            reinterpret_cast<uintptr_t>(g_addEffectAddr),
            reinterpret_cast<uintptr_t>(&hookEffectPlayerAddEffect));

        m_playHook = make_unique<FunctionHook>(
            reinterpret_cast<uintptr_t>(g_playAddr),
            reinterpret_cast<uintptr_t>(&hookEffectPlayerPlay));

        if (!m_addEffectHook->isValid() || !m_playHook->isValid()) {
            m_statusText = "Failed to hook Renderer2 effectplayer.";
            log("[FireballEffect] %s", m_statusText.c_str());
            return;
        }

        // Optional Pleione Fireball tick hook for exact Stage 4 (explosion) Alchemy Fireball tracking.
        auto fbTickAddr = scan("Pleione.dll", kFireballTickPattern);
        if (fbTickAddr) {
            m_fbTickHook = make_unique<FunctionHook>(*fbTickAddr, reinterpret_cast<uintptr_t>(&hookFireballTick));
            if (m_fbTickHook->isValid()) {
                log("[FireballEffect] Hooked Pleione Fireball tick @ %p.", (void*)*fbTickAddr);
            }
        }
        else {
            log("[FireballEffect] Pleione Fireball tick pattern not found; Stage 4 Alchemy filter fallback active.");
        }

        m_hooksInstalled = true;
        log("[FireballEffect] Hooks installed cleanly.");
    }

    // ---- Silent Loopback HTTP Bridge (127.0.0.1:47393) ----

    void FireballEffect::startBridgeServer() {
        if (m_bridgeRunning.load()) return;
        if (m_bridgeThread.joinable()) {
            m_bridgeThread.join();
        }
        if (m_bridgeOwnerEvent == nullptr) {
            HANDLE ev = CreateEventW(nullptr, TRUE, FALSE, L"Local\\KananMabiPro_Bridge_FireballFX_47393");
            if (ev != nullptr) {
                if (GetLastError() == ERROR_ALREADY_EXISTS) {
                    CloseHandle(ev);
                    log("[FireballEffect] Studio bridge port %u already owned by another client; skipping duplicate listener.", kFxBridgePort);
                    return;
                }
                m_bridgeOwnerEvent = ev;
            }
        }
        m_bridgeStop.store(false);
        m_bridgeThread = std::thread([this]() { bridgeServerLoop(); });
    }

    void FireballEffect::stopBridgeServer() {
        m_bridgeStop.store(true);
        if (m_bridgeListenSock != ~uintptr_t(0)) {
            closesocket(static_cast<SOCKET>(m_bridgeListenSock));
            m_bridgeListenSock = ~uintptr_t(0);
        }
        if (m_bridgeThread.joinable()) {
            m_bridgeThread.join();
        }
        m_bridgeRunning.store(false);
        if (m_bridgeOwnerEvent != nullptr) {
            CloseHandle(static_cast<HANDLE>(m_bridgeOwnerEvent));
            m_bridgeOwnerEvent = nullptr;
        }
    }

    void FireballEffect::bridgeServerLoop() {
        auto releaseOwner = [this]() {
            if (m_bridgeOwnerEvent != nullptr) {
                CloseHandle(static_cast<HANDLE>(m_bridgeOwnerEvent));
                m_bridgeOwnerEvent = nullptr;
            }
        };

        WSADATA wsa{};
        if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) {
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
        addr.sin_port = htons(kFxBridgePort);

        if (::bind(s, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0 || listen(s, 8) != 0) {
            log("[FireballEffect] Could not bind Studio bridge port %u (err %d).", kFxBridgePort, WSAGetLastError());
            closesocket(s);
            WSACleanup();
            releaseOwner();
            return;
        }

        m_bridgeListenSock = static_cast<uintptr_t>(s);
        m_bridgeRunning.store(true);
        log("[FireballEffect] FX Studio import bridge listening on http://127.0.0.1:%u/", kFxBridgePort);

        while (!m_bridgeStop.load()) {
            fd_set fds{};
            FD_ZERO(&fds);
            FD_SET(s, &fds);
            timeval tv{};
            tv.tv_sec = 0;
            tv.tv_usec = 250000;
            int sel = select(0, &fds, nullptr, nullptr, &tv);
            if (sel <= 0 || m_bridgeStop.load()) {
                continue;
            }
            SOCKET client = accept(s, nullptr, nullptr);
            if (client == INVALID_SOCKET) {
                continue;
            }
            try {
                handleBridgeClient(static_cast<uintptr_t>(client));
            }
            catch (const std::exception& e) {
                log("[FireballEffect] Bridge HTTP exception: %s", e.what());
            }
            closesocket(client);
        }

        if (m_bridgeListenSock != ~uintptr_t(0)) {
            closesocket(static_cast<SOCKET>(m_bridgeListenSock));
            m_bridgeListenSock = ~uintptr_t(0);
        }
        m_bridgeRunning.store(false);
        WSACleanup();
    }

    void FireballEffect::handleBridgeClient(uintptr_t clientSock) {
        SOCKET client = static_cast<SOCKET>(clientSock);
        DWORD timeoutMs = 4000;
        setsockopt(client, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&timeoutMs), sizeof(timeoutMs));
        setsockopt(client, SOL_SOCKET, SO_SNDTIMEO, reinterpret_cast<const char*>(&timeoutMs), sizeof(timeoutMs));

        std::string req;
        req.reserve(4096);
        char buf[4096];
        size_t hdrEnd = std::string::npos;
        while (hdrEnd == std::string::npos && req.size() < 65536) {
            int n = recv(client, buf, sizeof(buf), 0);
            if (n <= 0) return;
            req.append(buf, static_cast<size_t>(n));
            hdrEnd = req.find("\r\n\r\n");
        }
        if (hdrEnd == std::string::npos) {
            sendHttpJson(client, 400, "Bad Request", "{\"ok\":false,\"error\":\"Malformed HTTP request\"}");
            return;
        }

        std::string headerBlock = req.substr(0, hdrEnd);
        size_t firstLineEnd = headerBlock.find("\r\n");
        std::string reqLine = (firstLineEnd == std::string::npos) ? headerBlock : headerBlock.substr(0, firstLineEnd);

        size_t sp1 = reqLine.find(' ');
        size_t sp2 = (sp1 == std::string::npos) ? std::string::npos : reqLine.find(' ', sp1 + 1);
        if (sp1 == std::string::npos || sp2 == std::string::npos) {
            sendHttpJson(client, 400, "Bad Request", "{\"ok\":false,\"error\":\"Invalid request line\"}");
            return;
        }

        std::string method = reqLine.substr(0, sp1);
        std::string target = reqLine.substr(sp1 + 1, sp2 - sp1 - 1);
        std::string path = target;
        std::string query;
        size_t qpos = target.find('?');
        if (qpos != std::string::npos) {
            path = target.substr(0, qpos);
            query = target.substr(qpos + 1);
        }

        if (method == "OPTIONS") {
            sendHttpJson(client, 200, "OK", "{}");
            return;
        }

        if (method == "GET" && (path == "/ping" || path == "/status")) {
            std::string activeName;
            int presetCnt = 0;
            {
                std::lock_guard<std::mutex> lk(m_bridgeMutex);
                activeName = m_bridgeActivePresetName;
                presetCnt = m_bridgePresetCount;
            }
            json resp = {
                { "ok", true },
                { "app", "KananMabiPro" },
                { "feature", "FireballFX" },
                { "folder", "KananFireballFX" },
                { "activePreset", activeName },
                { "presetCount", presetCnt }
            };
            sendHttpJson(client, 200, "OK", resp.dump(-1, ' ', false, json::error_handler_t::replace));
            return;
        }

        if (method == "POST" && path == "/import") {
            size_t contentLen = 0;
            {
                std::string lowHdr = toLowerAscii(headerBlock);
                size_t clPos = lowHdr.find("content-length:");
                if (clPos != std::string::npos) {
                    size_t valStart = clPos + 15;
                    while (valStart < lowHdr.size() && (lowHdr[valStart] == ' ' || lowHdr[valStart] == '\t')) ++valStart;
                    contentLen = static_cast<size_t>(std::strtoull(lowHdr.c_str() + valStart, nullptr, 10));
                }
            }

            if (contentLen == 0 || contentLen > kMaxFxBridgeUploadBytes) {
                sendHttpJson(client, 400, "Bad Request", "{\"ok\":false,\"error\":\"Empty or oversized upload\"}");
                return;
            }

            std::vector<uint8_t> body;
            body.reserve(contentLen);
            size_t bodyOff = hdrEnd + 4;
            if (req.size() > bodyOff) {
                size_t have = (std::min<size_t>)(req.size() - bodyOff, contentLen);
                body.insert(body.end(),
                    reinterpret_cast<const uint8_t*>(req.data() + bodyOff),
                    reinterpret_cast<const uint8_t*>(req.data() + bodyOff + have));
            }
            while (body.size() < contentLen) {
                int n = recv(client, buf, static_cast<int>((std::min<size_t>)(sizeof(buf), contentLen - body.size())), 0);
                if (n <= 0) break;
                body.insert(body.end(),
                    reinterpret_cast<const uint8_t*>(buf),
                    reinterpret_cast<const uint8_t*>(buf + n));
            }

            if (body.size() != contentLen) {
                sendHttpJson(client, 400, "Bad Request", "{\"ok\":false,\"error\":\"Incomplete upload\"}");
                return;
            }

            // Must be a valid ZIP archive ("PK\x03\x04")
            if (body.size() < 4 || body[0] != 'P' || body[1] != 'K') {
                sendHttpJson(client, 400, "Bad Request", "{\"ok\":false,\"error\":\"Expected a .zip Fireball FX pack\"}");
                return;
            }

            std::string rawName = parseQueryParam(query, "name");
            std::string cleanName = sanitizeBridgeFilename(rawName);
            if (cleanName.empty()) {
                cleanName = "Custom_Fireball_FX.zip";
            }
            if (toLowerAscii(cleanName).size() < 4 || toLowerAscii(cleanName).substr(cleanName.size() - 4) != ".zip") {
                cleanName += ".zip";
            }

            std::string presetId = parseQueryParam(query, "id");
            std::string equipStr = parseQueryParam(query, "equip");
            bool equip = (equipStr.empty() || equipStr == "1" || toLowerAscii(equipStr) == "true");

            const auto root = fxBundleRootPath();
            if (root.empty()) {
                sendHttpJson(client, 500, "Internal Server Error", "{\"ok\":false,\"error\":\"KananFireballFX folder unavailable\"}");
                return;
            }

            std::error_code ec;
            fs::create_directories(root, ec);
            fs::path dstFile = root / utf8ToWide(cleanName);

            {
                std::ofstream ofs(dstFile, std::ios::binary | std::ios::trunc);
                if (!ofs || !ofs.write(reinterpret_cast<const char*>(body.data()), static_cast<std::streamsize>(body.size()))) {
                    sendHttpJson(client, 500, "Internal Server Error", "{\"ok\":false,\"error\":\"Failed to write .zip into KananFireballFX\"}");
                    return;
                }
            }

            {
                std::lock_guard<std::mutex> lk(m_bridgeMutex);
                m_pendingBridgeImport.savedPath = dstFile;
                m_pendingBridgeImport.presetId = presetId;
                m_pendingBridgeImport.equip = equip;
                m_pendingBridgeImport.statusMsg = "Imported from Fireball FX Studio: " + cleanName;
                m_hasPendingBridgeImport.store(true);
            }

            log("[FireballEffect] Studio imported '%s' (%zu bytes) -> %S", cleanName.c_str(), body.size(), dstFile.c_str());

            json resp = {
                { "ok", true },
                { "saved", cleanName },
                { "folder", "KananFireballFX" }
            };
            sendHttpJson(client, 200, "OK", resp.dump(-1, ' ', false, json::error_handler_t::replace));
            return;
        }

        sendHttpJson(client, 404, "Not Found", "{\"ok\":false,\"error\":\"Not found\"}");
    }

    void FireballEffect::openFxStudioInBrowser() {
        if (!m_bridgeRunning.load()) {
            startBridgeServer();
        }
        constexpr wchar_t kStudioPage[] = L"MabiFireballFXStudio_Standalone.html";
        if (g_kanan == nullptr) {
            return;
        }

        const fs::path base(widen(g_kanan->getPath()));
        const fs::path candidates[] = {
            base / kStudioPage,
            base / L"KananFireballFX" / kStudioPage,
            base / L"system" / L"mss" / kStudioPage,
        };

        fs::path found;
        std::error_code ec;
        for (const auto& c : candidates) {
            if (fs::exists(c, ec)) {
                found = c;
                break;
            }
        }

        if (found.empty()) {
            m_statusText = "MabiFireballFXStudio_Standalone.html not found in your Mabinogi folder.";
            return;
        }

        HINSTANCE res = ShellExecuteW(nullptr, L"open", found.c_str(), nullptr, found.parent_path().c_str(), SW_SHOWNORMAL);
        m_statusText = reinterpret_cast<intptr_t>(res) > 32
            ? "Opened Fireball FX Studio in your browser."
            : "Failed to launch Fireball FX Studio.";
    }

    void FireballEffect::ensureFolderReadme() const {
        const auto root = fxBundleRootPath();
        if (root.empty()) return;
        std::error_code ec;
        fs::create_directories(root, ec);
        const auto readmePath = root / L"README.txt";
        if (fs::exists(readmePath, ec)) return;

        std::ofstream ofs(readmePath, std::ios::binary | std::ios::trunc);
        if (!ofs) return;
        ofs <<
            "KananFireballFX - Custom Fireball Effect Packs\n"
            "==============================================\n\n"
            "How to install a Fireball FX pack:\n"
            "  1. Drop any Fireball FX .zip pack (or unzipped pack folder) directly into this folder.\n"
            "  2. In MabiPro, open Kanan -> Fireball Effect and click 'Reload'.\n"
            "  3. Pick the new effect from the 'Effect Style' dropdown!\n\n"
            "How to create or validate your own Fireball FX pack:\n"
            "  - Click 'FX Studio' inside Kanan -> Fireball Effect (or open MabiFireballFXStudio_Standalone.html).\n"
            "  - Pick a theme or upload your own PNG/DDS art for the Orb, Floating Particles, Magic Ring, and Glow.\n"
            "  - Preview Charging, Ready, Flying Projectile, and Explosion live, then click 'Save to KananFireballFX'.\n\n"
            "Pack .zip / folder layout:\n"
            "  MyPack.zip\n"
            "    fx.json          (or presets.json: preset stages + texture/material list)\n"
            "    emitters.xml     (G13-compatible Renderer2 <EffectGroup> emitters)\n"
            "    textures/*.dds   (power-of-2 DDS textures: A8R8G8B8 lossless or DXT5)\n";
    }

    // ---- Pack & Manifest Loader ----

    bool FireballEffect::hasPresetId(const std::string& id) const {
        for (const auto& p : m_presets) {
            if (p.id == id) return true;
        }
        return false;
    }

    void FireballEffect::addOrUpdateTexture(TextureReg tex) {
        if (tex.nameLower.empty()) return;
        for (auto& ex : m_textures) {
            if (ex.nameLower == tex.nameLower) {
                if (ex.memoryBytes.empty() && !tex.memoryBytes.empty()) {
                    ex.memoryBytes = std::move(tex.memoryBytes);
                    ex.inPack = false;
                }
                if (ex.diskPath.empty() && !tex.diskPath.empty()) {
                    ex.diskPath = std::move(tex.diskPath);
                    ex.inPack = false;
                }
                if (!tex.materialName.empty()) {
                    ex.materialName = std::move(tex.materialName);
                }
                return;
            }
        }
        m_textures.push_back(std::move(tex));
    }

    void FireballEffect::appendXmlPayload(const std::vector<uint8_t>& raw, const char* label) {
        if (raw.empty()) return;
        std::wstring xmlW;
        if (raw.size() >= 2 && raw[0] == 0xFF && raw[1] == 0xFE) {
            const size_t wcharCount = (raw.size() - 2) / 2;
            xmlW.resize(wcharCount);
            std::memcpy(xmlW.data(), raw.data() + 2, wcharCount * 2);
        }
        else {
            size_t off = (raw.size() >= 3 && raw[0] == 0xEF && raw[1] == 0xBB && raw[2] == 0xBF) ? 3 : 0;
            std::string utf8(reinterpret_cast<const char*>(raw.data() + off), raw.size() - off);
            xmlW = utf8ToWide(utf8);
        }
        if (!xmlW.empty()) {
            log("[FireballEffect] Loaded XML payload '%s' (%zu chars).", label, xmlW.size());
            m_xmlPayloadsW.push_back(std::move(xmlW));
        }
    }

    void FireballEffect::parsePackJson(
        const std::string& jsonText,
        const std::string& defaultCategory,
        const fs::path& baseDir,
        const std::unordered_map<std::string, std::vector<uint8_t>>* zipFiles)
    {
        json doc = json::parse(jsonText);

        // Register textures declared in this pack
        if (doc.count("textures") && doc["textures"].is_array()) {
            for (const auto& t : doc["textures"]) {
                if (!t.is_object()) continue;
                std::string nameUtf8 = t.value("name", "");
                std::wstring nm = toLowerW(utf8ToWide(nameUtf8));
                if (nm.empty()) continue;

                TextureReg reg{};
                reg.nameLower = nm;
                reg.materialName = utf8ToWide(t.value("material", "mat_effect_add"));
                reg.inPack = t.value("inPack", false);

                if (!reg.inPack) {
                    const std::string stemLower = toLowerAscii(nameUtf8);
                    const std::string ddsRel = "textures/" + stemLower + ".dds";
                    const std::string ddsBase = stemLower + ".dds";

                    if (zipFiles != nullptr) {
                        auto it = zipFiles->find(ddsRel);
                        if (it == zipFiles->end()) it = zipFiles->find(ddsBase);
                        if (it == zipFiles->end()) {
                            // Match any path ending with /<stem>.dds inside the zip (handles nested root folders)
                            const std::string suffix = "/" + ddsBase;
                            for (const auto& kv : *zipFiles) {
                                if (kv.first.size() >= suffix.size() &&
                                    kv.first.compare(kv.first.size() - suffix.size(), suffix.size(), suffix) == 0)
                                {
                                    it = zipFiles->find(kv.first);
                                    break;
                                }
                            }
                        }
                        if (it != zipFiles->end()) {
                            reg.memoryBytes = it->second;
                        }
                    }
                    else if (!baseDir.empty()) {
                        std::error_code ec;
                        fs::path p1 = baseDir / L"textures" / (nm + L".dds");
                        fs::path p2 = baseDir / (nm + L".dds");
                        if (fs::exists(p1, ec)) reg.diskPath = p1;
                        else if (fs::exists(p2, ec)) reg.diskPath = p2;
                    }
                }

                addOrUpdateTexture(std::move(reg));
            }
        }

        auto readPresetObj = [&](const json& p) {
            if (!p.is_object()) return;
            Preset pr{};
            pr.id = p.value("id", "");
            pr.name = p.value("name", pr.id);
            pr.category = p.value("category", defaultCategory);
            pr.castingEmitter = utf8ToWide(p.value("casting", ""));
            pr.castingEmitterG13 = utf8ToWide(p.value("castingG13", ""));
            if (p.count("castingOffset") && p["castingOffset"].is_array() && p["castingOffset"].size() == 3) {
                pr.castingOffset[0] = p["castingOffset"][0].get<float>();
                pr.castingOffset[1] = p["castingOffset"][1].get<float>();
                pr.castingOffset[2] = p["castingOffset"][2].get<float>();
            }
            pr.completeEmitter = utf8ToWide(p.value("complete", ""));
            pr.projectileEmitter = utf8ToWide(p.value("projectile", ""));
            pr.projectileEmitterG13 = utf8ToWide(p.value("projectileG13", ""));
            pr.boomEmitter = utf8ToWide(p.value("boom", ""));
            pr.boomEmitterG13 = utf8ToWide(p.value("boomG13", ""));

            if (pr.id.empty() || pr.castingEmitter.empty() || pr.completeEmitter.empty() ||
                pr.projectileEmitter.empty() || pr.boomEmitter.empty())
            {
                return;
            }
            if (hasPresetId(pr.id)) {
                return;
            }
            m_presets.push_back(std::move(pr));
        };

        if (doc.count("presets") && doc["presets"].is_array()) {
            for (const auto& p : doc["presets"]) {
                readPresetObj(p);
            }
        }
        else if (doc.count("id") && doc.count("casting")) {
            // Single-preset fx.json shorthand!
            readPresetObj(doc);
        }
    }

    void FireballEffect::loadPackFromZip(const fs::path& zipPath) {
        std::vector<uint8_t> zipBytes;
        if (!readFileBytes(zipPath, zipBytes)) {
            return;
        }

        mz_zip_archive zip{};
        if (!mz_zip_reader_init_mem(&zip, zipBytes.data(), zipBytes.size(), 0)) {
            log("[FireballEffect] Failed to open ZIP pack: %S", zipPath.filename().c_str());
            return;
        }

        std::unordered_map<std::string, std::vector<uint8_t>> files;
        std::string jsonKey;
        std::string xmlKey;

        const mz_uint numFiles = mz_zip_reader_get_num_files(&zip);
        for (mz_uint i = 0; i < numFiles; ++i) {
            if (mz_zip_reader_is_file_a_directory(&zip, i)) continue;
            mz_zip_archive_file_stat st{};
            if (!mz_zip_reader_file_stat(&zip, i, &st)) continue;
            if (st.m_uncomp_size == 0 || st.m_uncomp_size > 32u * 1024u * 1024u) continue;

            std::string key = normalizeZipEntryPath(st.m_filename);
            size_t sz = 0;
            void* mem = mz_zip_reader_extract_to_heap(&zip, i, &sz, 0);
            if (mem == nullptr) continue;

            std::vector<uint8_t> data(static_cast<const uint8_t*>(mem), static_cast<const uint8_t*>(mem) + sz);
            mz_free(mem);

            auto slash = key.find_last_of('/');
            std::string base = (slash == std::string::npos) ? key : key.substr(slash + 1);
            if (base == "fx.json" || base == "presets.json") {
                if (jsonKey.empty() || base == "fx.json") jsonKey = key;
            }
            else if (base == "emitters.xml") {
                if (xmlKey.empty()) xmlKey = key;
            }
            files[std::move(key)] = std::move(data);
        }
        mz_zip_reader_end(&zip);

        if (jsonKey.empty()) {
            return;
        }

        try {
            const auto& jBytes = files[jsonKey];
            size_t off = (jBytes.size() >= 3 && jBytes[0] == 0xEF && jBytes[1] == 0xBB && jBytes[2] == 0xBF) ? 3 : 0;
            std::string jText(reinterpret_cast<const char*>(jBytes.data() + off), jBytes.size() - off);
            parsePackJson(jText, "Custom / Studio", {}, &files);

            if (!xmlKey.empty()) {
                std::string lbl = narrow(zipPath.filename().wstring());
                appendXmlPayload(files[xmlKey], lbl.c_str());
            }
            ++m_zipPackCount;
            m_hasExternalBundle = true;
        }
        catch (const std::exception& e) {
            log("[FireballEffect] Failed parsing ZIP pack %S: %s", zipPath.filename().c_str(), e.what());
        }
    }

    void FireballEffect::loadPackFromDirectory(const fs::path& dirPath, const std::string& defaultCategory) {
        std::error_code ec;
        fs::path jsonPath = dirPath / L"fx.json";
        if (!fs::exists(jsonPath, ec)) {
            jsonPath = dirPath / L"presets.json";
        }
        if (!fs::exists(jsonPath, ec)) {
            return;
        }

        std::vector<uint8_t> jBytes;
        if (!readFileBytes(jsonPath, jBytes)) {
            return;
        }

        try {
            size_t off = (jBytes.size() >= 3 && jBytes[0] == 0xEF && jBytes[1] == 0xBB && jBytes[2] == 0xBF) ? 3 : 0;
            std::string jText(reinterpret_cast<const char*>(jBytes.data() + off), jBytes.size() - off);
            parsePackJson(jText, defaultCategory, dirPath, nullptr);

            const fs::path xmlPath = dirPath / L"emitters.xml";
            std::vector<uint8_t> xmlRaw;
            if (fs::exists(xmlPath, ec) && readFileBytes(xmlPath, xmlRaw)) {
                std::string lbl = narrow(dirPath.filename().wstring()) + "/emitters.xml";
                appendXmlPayload(xmlRaw, lbl.c_str());
            }
            m_hasExternalBundle = true;
        }
        catch (const std::exception& e) {
            log("[FireballEffect] Failed parsing pack in %S: %s", dirPath.filename().c_str(), e.what());
        }
    }

    void FireballEffect::loadManifestFromDisk() {
        m_presets.clear();
        m_textures.clear();
        m_xmlPayloadsW.clear();
        m_zipPackCount = 0;
        m_hasExternalBundle = false;
        m_manifestLoaded = true;
        m_emittersLoaded = false;
        m_presetsVerified = false;
        m_readyPresetCount = 0;
        m_loadedTexCount = 0;
        m_verifyRetryCount = 0;
        m_lastVerifyMs = 0;

        const auto root = fxBundleRootPath();
        std::error_code ec;
        if (!root.empty() && fs::exists(root, ec) && fs::is_directory(root, ec)) {
            // 1. Scan self-contained .zip packs and unpacked subfolders inside KananFireballFX/
            std::vector<fs::path> zipPaths;
            std::vector<fs::path> subDirs;
            for (const auto& ent : fs::directory_iterator(root, ec)) {
                if (ent.is_regular_file(ec)) {
                    std::wstring ext = toLowerW(ent.path().extension().wstring());
                    if (ext == L".zip") {
                        zipPaths.push_back(ent.path());
                    }
                }
                else if (ent.is_directory(ec)) {
                    std::wstring fn = toLowerW(ent.path().filename().wstring());
                    if (fn != L"textures" && fn != L"__macosx") {
                        subDirs.push_back(ent.path());
                    }
                }
            }
            std::sort(zipPaths.begin(), zipPaths.end());
            std::sort(subDirs.begin(), subDirs.end());

            for (const auto& zp : zipPaths) {
                loadPackFromZip(zp);
            }
            for (const auto& sd : subDirs) {
                loadPackFromDirectory(sd, "Custom / Studio");
            }

            // 2. Also load flat KananFireballFX/presets.json + emitters.xml bundle if present.
            if (fs::exists(root / L"presets.json", ec) || fs::exists(root / L"fx.json", ec)) {
                loadPackFromDirectory(root, "Effect Change Card");
            }
        }

        // 3. Built-in MabiPro-native fallback presets (zero external files; only added if not already provided by a pack).
        auto addBuiltInIfMissing = [this](Preset p) {
            if (hasPresetId(p.id)) return;
            p.builtIn = true;
            m_presets.push_back(std::move(p));
        };

        addBuiltInIfMissing({
            "mcwaffles_shooting_star",
            "McWaffles 2nd Title (Shooting Star)",
            "2nd Title",
            L"shooting_star_event_02", L"", { 70.0f, 0.0f, 0.0f },
            L"starcandy_ball_casting",
            L"starcandy_ball", L"",
            L"starcandy_boom", L""
        });

        addBuiltInIfMissing({
            "echoing_void",
            "Echoing Void",
            "Effect Change Card",
            L"grief_foot", L"", { 100.0f, 0.0f, 0.0f },
            L"grief_dark spirits_pre",
            L"grief_pof_pre", L"",
            L"grief_pof", L""
        });

        addBuiltInIfMissing({
            "fireworks",
            "Fireworks",
            "Bonus Variant",
            L"item_bomb01_firework", L"", { 100.0f, 0.0f, 0.0f },
            L"item_bomb01_firework",
            L"title_fireworks01", L"",
            L"firework_freestyle_finale", L""
        });

        // Fireworks fallback texture (already in MabiPro's main_full_2.pack, just unregistered in material/_define).
        addOrUpdateTexture({ L"common_effect_add_21", L"mat_effect_add", true, {}, {} });

        selectPresetById(m_selectedPresetId);
        m_forceReinject = true;
    }

    void FireballEffect::selectPresetById(const std::string& id) {
        for (size_t i = 0; i < m_presets.size(); ++i) {
            if (m_presets[i].id == id) {
                m_selectedIndex = static_cast<int>(i);
                m_selectedPresetId = m_presets[i].id;
                std::lock_guard<std::mutex> lk(m_bridgeMutex);
                m_bridgeActivePresetName = m_presets[i].name;
                m_bridgePresetCount = static_cast<int>(m_presets.size());
                return;
            }
        }
        if (!m_presets.empty()) {
            m_selectedIndex = 0;
            m_selectedPresetId = m_presets[0].id;
            std::lock_guard<std::mutex> lk(m_bridgeMutex);
            m_bridgeActivePresetName = m_presets[0].name;
            m_bridgePresetCount = static_cast<int>(m_presets.size());
        }
        else {
            m_selectedIndex = -1;
        }
    }

    void FireballEffect::ensureAssetsInjected() {
        if (!m_exportsReady) {
            return;
        }
        if (!m_manifestLoaded) {
            loadManifestFromDisk();
        }

        void* texMgr = nullptr;
        void* matMgr = nullptr;
        void* effMgr = nullptr;
        if (!getRendererSubManagers(texMgr, matMgr, effMgr)) {
            return;
        }

        // Check if textures need registration (first time, manual reload, or after D3D device destroy/recreate).
        bool needTexCheck = m_forceReinject;
        if (!needTexCheck && !m_textures.empty()) {
            ScopedEslStringW probe(m_textures[0].nameLower.c_str());
            if (g_texMgrFindTex(texMgr, probe.ptr()) == nullptr) {
                needTexCheck = true;
            }
        }

        if (needTexCheck) {
            const auto texDir = fxBundleRootPath() / L"textures";
            std::error_code ec;
            bool changedAny = false;
            int loadedCount = 0;

            for (const auto& t : m_textures) {
                ScopedEslStringW texName(t.nameLower.c_str());

                // 1) Ensure texture is declared & loaded into CTextureMgrContext.
                bool texPresent = (g_texMgrFindTex(texMgr, texName.ptr()) != nullptr);
                if (!texPresent) {
                    if (!t.memoryBytes.empty()) {
                        texPresent = g_texMgrLoadImmMem(
                            texMgr, texName.ptr(), t.memoryBytes.data(),
                            static_cast<uint32_t>(t.memoryBytes.size()));
                        if (texPresent) changedAny = true;
                    }
                    else {
                        fs::path diskPath = !t.diskPath.empty() ? t.diskPath : (texDir / (t.nameLower + L".dds"));
                        std::vector<uint8_t> ddsBytes;
                        if (!diskPath.empty() && fs::exists(diskPath, ec) && readFileBytes(diskPath, ddsBytes)) {
                            texPresent = g_texMgrLoadImmMem(
                                texMgr, texName.ptr(), ddsBytes.data(),
                                static_cast<uint32_t>(ddsBytes.size()));
                            if (texPresent) changedAny = true;
                        }
                        else if (t.inPack) {
                            std::wstring packPath = L"data/material/fx/effect/" + t.nameLower + L".dds";
                            ScopedEslStringW eslPackPath(packPath.c_str());
                            texPresent = g_texMgrLoadImm(texMgr, texName.ptr(), eslPackPath.ptr());
                            if (texPresent) changedAny = true;
                        }
                    }
                }

                if (texPresent) {
                    ++loadedCount;
                }
                else {
                    log("[FireballEffect] WARNING: Texture '%S' failed to load.", t.nameLower.c_str());
                }

                // 2) Ensure lowercased texture name is bound to its G13 effect material in CMaterialMgr.
                //    (CMaterialMgr::RegisterTexture does NOT lowercase internally, while lookup does.)
                if (g_matMgrGetMatIdFromTex(matMgr, texName.ptr()) == 0) {
                    ScopedEslStringW matName(t.materialName.c_str());
                    uint32_t matId = materialIdForName(matMgr, matName.ptr());
                    if (matId != 0) {
                        if (g_matMgrRegisterTex(matMgr, texName.ptr(), matId)) {
                            changedAny = true;
                        }
                    }
                }
            }

            if (changedAny) {
                g_texMgrInvOrder(texMgr);
            }
            m_loadedTexCount = loadedCount;
            m_forceReinject = false;
            log("[FireballEffect] Textures ready: %d/%zu (changed=%d).", loadedCount, m_textures.size(), changedAny ? 1 : 0);
        }

        // Load all pack XML payloads into CEffectMgr (overwrite=true so Studio live-reloads take effect immediately!).
        if (!m_emittersLoaded) {
            int okCnt = 0;
            for (const auto& xmlW : m_xmlPayloadsW) {
                ScopedEslStringW xmlStr(xmlW.c_str());
                bool ok = g_effMgrLoadXmlStr(effMgr, xmlStr.ptr(), true);
                if (ok) ++okCnt;
            }
            m_emittersLoaded = true;
            m_presetsVerified = false;
            if (!m_xmlPayloadsW.empty()) {
                log("[FireballEffect] LoadEmitterXMLString loaded %d/%zu XML packs.", okCnt, m_xmlPayloadsW.size());
            }
        }

        if (!m_presetsVerified) {
            verifyPresets(true);
        }
    }

    void FireballEffect::verifyPresets(bool logMissing) {
        void* texMgr = nullptr;
        void* matMgr = nullptr;
        void* effMgr = nullptr;
        if (!getRendererSubManagers(texMgr, matMgr, effMgr)) {
            return;
        }

        auto checkEm = [&](const std::wstring& em) -> bool {
            if (em.empty()) return true;
            ScopedEslStringW s(em.c_str());
            return g_effMgrGetEmitterType(effMgr, s.ptr()) != nullptr;
        };

        int ready = 0;
        for (auto& p : m_presets) {
            bool ok1 = checkEm(p.castingEmitter);
            bool ok2 = checkEm(p.completeEmitter);
            bool ok3 = checkEm(p.projectileEmitter);
            bool ok4 = checkEm(p.boomEmitter);
            bool okG1 = checkEm(p.castingEmitterG13);
            bool okG3 = checkEm(p.projectileEmitterG13);
            bool okG4 = checkEm(p.boomEmitterG13);
            p.verified = ok1 && ok2 && ok3 && ok4 && okG1 && okG3 && okG4;
            if (p.verified) {
                ++ready;
            }
            else if (logMissing) {
                log("[FireballEffect] Preset '%s' waiting/missing emitters (cast=%d comp=%d proj=%d boom=%d g13=%d/%d/%d).",
                    p.id.c_str(), ok1, ok2, ok3, ok4, okG1, okG3, okG4);
            }
        }

        const int prevReady = m_readyPresetCount;
        m_readyPresetCount = ready;
        m_presetsVerified = true;
        m_lastVerifyMs = GetTickCount64();

        // Keep user's saved selection intact so async pack completion activates it cleanly!
        char buf[224];
        if (m_hasExternalBundle) {
            std::snprintf(buf, sizeof(buf), "%d/%zu effects ready (%d .zip packs, %d/%zu textures loaded).",
                ready, m_presets.size(), m_zipPackCount, m_loadedTexCount, m_textures.size());
        }
        else {
            std::snprintf(buf, sizeof(buf), "%d/%zu effects ready (add .zip packs in KananFireballFX/ or open FX Studio).",
                ready, m_presets.size());
        }
        m_statusText = buf;
        if (logMissing || ready != prevReady || m_verifyRetryCount >= 15) {
            log("[FireballEffect] %s", m_statusText.c_str());
        }

        {
            std::lock_guard<std::mutex> lk(m_bridgeMutex);
            m_bridgePresetCount = ready;
            if (m_selectedIndex >= 0 && m_selectedIndex < static_cast<int>(m_presets.size())) {
                m_bridgeActivePresetName = m_presets[static_cast<size_t>(m_selectedIndex)].name;
            }
        }
    }

    const FireballEffect::Preset* FireballEffect::activePreset() const {
        if (!m_isEnabled || m_selectedIndex < 0 || m_selectedIndex >= static_cast<int>(m_presets.size())) {
            return nullptr;
        }
        const auto& p = m_presets[static_cast<size_t>(m_selectedIndex)];
        return p.verified ? &p : nullptr;
    }

    void FireballEffect::pruneTrackersLocked(uint64_t nowMs) {
        while (!m_readyQueue.empty() && (nowMs - m_readyQueue.front().tickMs) > 5000) {
            m_readyQueue.pop_front();
        }
        while (!m_launchQueue.empty() && (nowMs - m_launchQueue.front().tickMs) > 5000) {
            m_launchQueue.pop_front();
        }
        if (m_propFlags.size() > 64) {
            for (auto it = m_propFlags.begin(); it != m_propFlags.end(); ) {
                if ((nowMs - it->second.tickMs) > 30000) {
                    it = m_propFlags.erase(it);
                }
                else {
                    ++it;
                }
            }
        }
    }

    FireballEffect::TimedFlag FireballEffect::consumeReadyFlag() {
        std::lock_guard<std::mutex> lock(m_trackMutex);
        const uint64_t now = GetTickCount64();
        pruneTrackersLocked(now);
        if (m_readyQueue.empty()) {
            return {};
        }
        TimedFlag flag = m_readyQueue.front();
        m_readyQueue.pop_front();
        return flag;
    }

    FireballEffect::TimedFlag FireballEffect::consumeLaunchFlag() {
        std::lock_guard<std::mutex> lock(m_trackMutex);
        const uint64_t now = GetTickCount64();
        pruneTrackersLocked(now);
        if (m_launchQueue.empty()) {
            return {};
        }
        TimedFlag flag = m_launchQueue.front();
        m_launchQueue.pop_front();
        return flag;
    }

    bool FireballEffect::lookupPropFlag(uint64_t propId, TimedFlag& outFlag) {
        if (propId == 0) {
            return false;
        }
        std::lock_guard<std::mutex> lock(m_trackMutex);
        auto it = m_propFlags.find(propId);
        if (it == m_propFlags.end()) {
            return false;
        }
        outFlag = it->second;
        return true;
    }

    void FireballEffect::onRecv(MabiMessage mabiMessage) {
        if (mabiMessage.buffer == nullptr || mabiMessage.size <= 0) {
            return;
        }

        CMabiPacket pkt;
        pkt.SetSource(mabiMessage.buffer, mabiMessage.size);
        const int op = pkt.GetOP();
        if (op != 0x9090 && op != 0x9091) {
            return;
        }

        const int count = pkt.GetElementNum();
        const int base = (op == 0x9091) ? 1 : 0; // 0x9091 starts with u32 delayMs
        if (base >= count) {
            return;
        }

        const auto* eType = pkt.GetElement(static_cast<unsigned int>(base));
        if (eType == nullptr || eType->type != T_INT) {
            return;
        }

        const uint32_t effectType = eType->int32;
        const uint64_t recvId = static_cast<uint64_t>(pkt.GetReciverId());
        const uint64_t now = GetTickCount64();

        // Case 0x0C: CAction::PlayEffect -> Skill Ready (Stage 2: Prepare_fire_Casting_complete)
        if (effectType == 0x0C) {
            if (base + 1 < count) {
                const auto* eSkill = pkt.GetElement(static_cast<unsigned int>(base + 1));
                if (eSkill != nullptr && eSkill->type == T_STRING && eSkill->str != nullptr &&
                    _stricmp(eSkill->str, "fireball") == 0)
                {
                    bool isAlchemy = false;
                    if (base + 2 < count) {
                        const auto* eFlag = pkt.GetElement(static_cast<unsigned int>(base + 2));
                        if (eFlag != nullptr && eFlag->type == T_SHORT && eFlag->word16 == 0xC371) {
                            isAlchemy = true;
                        }
                    }
                    if (!isAlchemy) {
                        std::lock_guard<std::mutex> lock(m_trackMutex);
                        pruneTrackersLocked(now);
                        m_readyQueue.push_back({ false, now });
                    }
                }
            }
            return;
        }

        // Case 0x27: CProp::PlayEffect -> Fireball Launch (Stage 3 projectile + Stage 4 boom propId -> isAlchemy)
        if (effectType == 0x27) {
            bool isAlchemy = false;
            for (int i = base + 7; i < count; ++i) {
                const auto* el = pkt.GetElement(static_cast<unsigned int>(i));
                if (el != nullptr && el->type == T_SHORT) {
                    isAlchemy = (el->word16 == 0xC371);
                    break;
                }
            }

            std::lock_guard<std::mutex> lock(m_trackMutex);
            pruneTrackersLocked(now);
            m_propFlags[recvId] = { isAlchemy, now };
            m_launchQueue.push_back({ isAlchemy, now });
        }
    }

    // 700.2 (x64): void FireballTick(controller /*rcx*/, owner /*rdx*/). The propId the mod wants
    // (uint64) moved from controller+0x30 to controller+0x38 (+0x30 is now the done flag byte).
    void FireballEffect::handleFireballTick(void* controller, void* owner) {
        auto orig = reinterpret_cast<FireballTickFn>(m_fbTickHook->getOriginal());
        if (controller == nullptr) {
            orig(controller, owner);
            return;
        }

        const uint64_t prevPropId = g_activeFireballPropId;
        g_activeFireballPropId = *reinterpret_cast<const uint64_t*>(reinterpret_cast<uintptr_t>(controller) + 0x38);
        orig(controller, owner);
        g_activeFireballPropId = prevPropId;
    }

    bool FireballEffect::handleAddEffect(void* ep, const void* emitterName, const void* instanceName, uint32_t* outIdx, bool flag) {
        auto orig = reinterpret_cast<EffPlayerAddEffectFn>(m_addEffectHook->getOriginal());
        const auto* emStr = reinterpret_cast<const EslStringW*>(emitterName);
        const auto* instStr = reinterpret_cast<const EslStringW*>(instanceName);

        if (g_inHook || !m_isEnabled || ep == nullptr || emitterName == nullptr) {
            return orig(ep, emStr, instStr, outIdx, flag);
        }

        const wchar_t* rawName = safeEslContent(emitterName);
        if (rawName[0] == L'\0') {
            return orig(ep, emStr, instStr, outIdx, flag);
        }

        int stage = 0;
        if (_wcsicmp(rawName, L"Prepare_fire_Casting_complete") == 0) {
            stage = 2;
        }
        else if (_wcsicmp(rawName, L"magic_fireball_projectile") == 0) {
            stage = 3;
        }
        else if (_wcsicmp(rawName, L"magic_fireball_boom") == 0) {
            stage = 4;
        }
        else {
            return orig(ep, emStr, instStr, outIdx, flag);
        }

        g_inHook = true;
        ensureAssetsInjected();

        const Preset* preset = activePreset();
        bool apply = (preset != nullptr);

        TimedFlag tf{};
        if (stage == 2) {
            tf = consumeReadyFlag();
        }
        else if (stage == 3) {
            tf = consumeLaunchFlag();
        }
        else if (stage == 4 && m_fbTickHook && m_fbTickHook->isValid()) {
            lookupPropFlag(g_activeFireballPropId, tf);
        }

        if (apply && !m_includeAlchemy && tf.isAlchemy) {
            apply = false;
        }

        bool result = false;
        if (apply) {
            const std::wstring& targetEmitter =
                (stage == 2) ? preset->completeEmitter :
                (stage == 3) ? ((m_matchG13Timing && !preset->projectileEmitterG13.empty()) ? preset->projectileEmitterG13 : preset->projectileEmitter) :
                               ((m_matchG13Timing && !preset->boomEmitterG13.empty()) ? preset->boomEmitterG13 : preset->boomEmitter);

            ScopedEslStringW replacement(targetEmitter.c_str());
            // Keep instanceName unchanged so Pleione's FindEffectByName(...) still finds & stops it cleanly!
            result = orig(ep, replacement.ptr(), instStr, outIdx, flag);
            if (result && outIdx != nullptr) {
                if (std::fabs(m_scale - 1.0f) > 0.001f) {
                    g_epSetSizeRate(ep, *outIdx, m_scale);
                }
                // Match G13 Stage 4 boom lifetime (5500ms) BEFORE Pleione reads GetPlayLength for CFactory lifetime!
                if (stage == 4 && m_matchG13Timing && g_epSetPlayLen != nullptr) {
                    g_epSetPlayLen(ep, *outIdx, 5500u);
                }
            }
        }
        else {
            result = orig(ep, emStr, instStr, outIdx, flag);
        }

        g_inHook = false;
        return result;
    }

    void FireballEffect::handlePlay(void* ep, uint32_t idx, uint32_t time, bool restart, bool flag) {
        auto orig = reinterpret_cast<EffPlayerPlayFn>(m_playHook->getOriginal());
        if (g_inHook || ep == nullptr || !m_exportsReady || (!m_isEnabled && !m_everAppliedCustomCast)) {
            orig(ep, idx, time, restart, flag);
            return;
        }

        // The emitter array lives inline in effectplayer: begin at +0x08, end at +0x10, 0x80 bytes
        // per unit (700.2 x64: GetEmitterUnit 0x1800CFF18 shifts the index by 7 and Play 0x1800D007C
        // reads [rcx+8] .. [rcx+0x10]; the old x86 build had the end at +0x0C and a 0x70 stride).
        // The unit's instance-name CStringT is at unit+0x10 (FindEffectByName 0x1800CFD34 compares
        // `unit + 0x10`; old x86 unit+0x08).
        const uintptr_t epBase = reinterpret_cast<uintptr_t>(ep);
        const uintptr_t begin = *reinterpret_cast<const uintptr_t*>(epBase + 0x08);
        const uintptr_t end = *reinterpret_cast<const uintptr_t*>(epBase + 0x10);

        if (begin == 0 || end <= begin) {
            orig(ep, idx, time, restart, flag);
            return;
        }

        const uint32_t count = static_cast<uint32_t>((end - begin) / 0x80);
        if (idx >= count) {
            orig(ep, idx, time, restart, flag);
            return;
        }

        const uintptr_t unit = begin + static_cast<uintptr_t>(idx) * 0x80;
        const wchar_t* instName = safeEslContent(reinterpret_cast<const void*>(unit + 0x10));

        // Stage 3 projectile latency safety buffer:
        // Pleione (FUN_639f4a23) sets SetPlayLength(flightMs), while CFactory lives flightMs + 1000
        // and FIREBALL_EXPLOSION explicitly calls Stop(). Extending playLength by +1000ms prevents
        // the flying projectile from disappearing right before impact on network jitter.
        if (_wcsicmp(instName, L"magic_fireball_projectile") == 0) {
            if (m_isEnabled && m_matchG13Timing && g_epGetPlayLen != nullptr && g_epSetPlayLen != nullptr) {
                uint32_t playLen = g_epGetPlayLen(ep, idx);
                if (playLen > 0 && playLen < 12000u) {
                    g_epSetPlayLen(ep, idx, playLen + 1000u);
                }
            }
            orig(ep, idx, time, restart, flag);
            return;
        }

        // Match Stage 1 casting effects (regular Fireball & Alchemy Mana Forming).
        bool isRegularCast = (_wcsicmp(instName, L"fireball_casting_renew") == 0);
        const wchar_t* vanillaEmitter = nullptr;
        if (isRegularCast) {
            vanillaEmitter = L"Prepare_fire_Casting";
        }
        else if (_wcsicmp(instName, L"ManaForming_human_Fire_casting_01") == 0 ||
                 _wcsicmp(instName, L"ManaForming_human_Fire_casting_01_turret") == 0)
        {
            vanillaEmitter = L"ManaForming_human_Fire_casting";
        }
        else if (_wcsicmp(instName, L"ManaForming_giantF_Fire_casting_01") == 0 ||
                 _wcsicmp(instName, L"ManaForming_giantF_Fire_casting_01_turret") == 0)
        {
            vanillaEmitter = L"ManaForming_giantF_Fire_casting";
        }
        else if (_wcsicmp(instName, L"ManaForming_giantM_Fire_casting_01") == 0 ||
                 _wcsicmp(instName, L"ManaForming_giantM_Fire_casting_01_turret") == 0)
        {
            vanillaEmitter = L"ManaForming_giantM_Fire_casting";
        }
        else {
            orig(ep, idx, time, restart, flag);
            return;
        }

        const bool isAlchemyCast = !isRegularCast;

        g_inHook = true;
        if (m_isEnabled) {
            ensureAssetsInjected();
        }

        const Preset* preset = activePreset();
        const bool applyCustom = (preset != nullptr) && (!isAlchemyCast || m_includeAlchemy);

        void* texMgr = nullptr;
        void* matMgr = nullptr;
        void* effMgr = nullptr;
        if (getRendererSubManagers(texMgr, matMgr, effMgr)) {
            const wchar_t* desiredName = vanillaEmitter;
            if (applyCustom) {
                desiredName = (m_matchG13Timing && !preset->castingEmitterG13.empty())
                    ? preset->castingEmitterG13.c_str()
                    : preset->castingEmitter.c_str();
            }
            const float desiredScale = applyCustom ? m_scale : 1.0f;

            ScopedEslStringW eslDesired(desiredName);
            void* desiredType = g_effMgrGetEmitterType(effMgr, eslDesired.ptr());
            if (desiredType != nullptr) {
                if (applyCustom) {
                    m_everAppliedCustomCast = true;
                }
                // 700.2 x64 unit layout: +0x00 emitter type*, +0x08 primitive* (was +0x04),
                // +0x10 instance-name CStringT, +0x1C start time, +0x20 accumulated time,
                // +0x28 state, +0x74 scale (SetSizeRate 0x1800D08C8 stores there), +0x78 flags.
                // The type vtable's destroy-primitive slot is [4] (byte offset 0x20; see
                // RemoveAllEffects 0x1800CFA4D).
                void* oldType = *reinterpret_cast<void**>(unit + 0x00);
                if (oldType != desiredType) {
                    void* oldPrim = *reinterpret_cast<void**>(unit + 0x08);
                    if (oldPrim != nullptr && oldType != nullptr) {
                        auto** typeVtbl = *reinterpret_cast<void***>(oldType);
                        if (typeVtbl != nullptr && typeVtbl[4] != nullptr) {
                            auto destroyPrim = reinterpret_cast<EmitterTypeDestroyPrimFn>(typeVtbl[4]);
                            destroyPrim(oldType, oldPrim);
                        }
                        *reinterpret_cast<void**>(unit + 0x08) = nullptr;
                    }
                    if (oldType != nullptr) {
                        g_effBaseDestroy(oldType);
                    }
                    g_effBaseMakeRef(desiredType);
                    *reinterpret_cast<void**>(unit + 0x00) = desiredType;
                    // Old x86 zeroed the two timing dwords at unit+0x10/+0x14; in the 700.2 unit
                    // layout those are start time at +0x1C and accumulated time at +0x20 (Play
                    // 0x1800D007C reads [unit+0x1C] / [unit+0x20]; old Play 0x1008D07F read +0x10
                    // / +0x14). Reset both when swapping the emitter type.
                    *reinterpret_cast<int*>(unit + 0x1C) = 0;
                    *reinterpret_cast<int*>(unit + 0x20) = 0;
                }

                if (isRegularCast) {
                    // Casting-offset matrix: old x86 wrote translation entries mat[3]/[7]/[11]
                    // at unit+0x20 (the old local transform matrix); in 700.2
                    // GetLocalTransform (0x1800CFF88) / SetLocalTransform (0x1800D084A) use
                    // unit+0x2C (old unit+0x20). Keep the preset offset for a selected pack, or
                    // the 100/0/0 default (preset struct default) for the vanilla cast.
                    std::array<float, 3> offset{ 100.0f, 0.0f, 0.0f };
                    if (applyCustom && preset != nullptr) {
                        offset = preset->castingOffset;
                    }
                    auto* matrix = reinterpret_cast<float*>(unit + 0x2C);
                    matrix[3] = offset[0];
                    matrix[7] = offset[1];
                    matrix[11] = offset[2];
                }
                *reinterpret_cast<float*>(unit + 0x74) = desiredScale;  // 700.2: was unit+0x68
            }
        }

        g_inHook = false;
        orig(ep, idx, time, restart, flag);
    }

    bool FireballEffect::onWindow() {
        // Runs every frame on the main render thread (safe to register Renderer2 textures & emitters here).
        if (m_hasPendingBridgeImport.exchange(false)) {
            PendingBridgeImport req{};
            {
                std::lock_guard<std::mutex> lk(m_bridgeMutex);
                req = std::move(m_pendingBridgeImport);
            }
            if (req.equip) {
                m_isEnabled = true;
            }
            if (!req.presetId.empty()) {
                m_selectedPresetId = req.presetId;
            }
            m_manifestLoaded = false;
            m_forceReinject = true;
            ensureAssetsInjected();
            if (!req.presetId.empty()) {
                selectPresetById(req.presetId);
            }
            if (!req.statusMsg.empty()) {
                m_statusText = req.statusMsg;
            }
            return false;
        }

        if (m_exportsReady && m_isEnabled && (!m_manifestLoaded || !m_presetsVerified || m_forceReinject)) {
            ensureAssetsInjected();
        }

        // Re-verify periodically if any built-in MabiPro pack presets were still loading asynchronously at startup!
        if (m_exportsReady && m_isEnabled && m_presetsVerified &&
            m_readyPresetCount < static_cast<int>(m_presets.size()) &&
            m_verifyRetryCount < 15)
        {
            const uint64_t now = GetTickCount64();
            if (now - m_lastVerifyMs >= 2000) {
                ++m_verifyRetryCount;
                verifyPresets(false);
            }
        }
        return false;
    }

    void FireballEffect::onUI() {
        if (!ImGui::TreeNode("Fireball Effect")) {
            return;
        }

        ImGui::TextWrapped("Replaces Fireball's visual effects (charging, ready, flying projectile, and explosion) with custom Fireball FX packs (.zip or folder in KananFireballFX/).");
        ImGui::Dummy(ImVec2{ 0.0f, 4.0f });

        if (ImGui::Checkbox("Enable Fireball Effect", &m_isEnabled)) {
            if (m_isEnabled) {
                m_forceReinject = true;
            }
        }

        if (!m_exportsReady || !m_hooksInstalled) {
            ImGui::TextColored(ImVec4(1.0f, 0.45f, 0.45f, 1.0f), "%s", m_statusText.c_str());
            ImGui::TreePop();
            return;
        }

        if (!m_manifestLoaded) {
            loadManifestFromDisk();
        }

        const char* previewName = "(None)";
        if (m_selectedIndex >= 0 && m_selectedIndex < static_cast<int>(m_presets.size())) {
            previewName = m_presets[static_cast<size_t>(m_selectedIndex)].name.c_str();
        }

        ImGui::BeginDisabled(!m_isEnabled);

        ImGui::SetNextItemWidth(280.0f);
        if (ImGui::BeginCombo("Effect Style##FireballFX", previewName)) {
            if (m_readyPresetCount < static_cast<int>(m_presets.size())) {
                verifyPresets(false);
            }

            static const char* const kCategories[] = {
                "Custom / Studio",
                "Example Pack",
                "2nd Title",
                "Effect Change Card",
                "Bonus Variant"
            };
            bool firstCat = true;
            auto drawCategory = [&](const std::string& catName, bool catchOther) {
                bool headerDrawn = false;
                for (size_t i = 0; i < m_presets.size(); ++i) {
                    const auto& p = m_presets[i];
                    if (catchOther) {
                        bool known = false;
                        for (const char* kc : kCategories) {
                            if (p.category == kc) { known = true; break; }
                        }
                        if (known) continue;
                    }
                    else if (p.category != catName) {
                        continue;
                    }
                    if (!headerDrawn) {
                        if (!firstCat) ImGui::Separator();
                        firstCat = false;
                        ImGui::TextDisabled("%s", catName.c_str());
                        headerDrawn = true;
                    }
                    const bool isSelected = (static_cast<int>(i) == m_selectedIndex);
                    const bool disabled = m_presetsVerified && !p.verified;
                    if (disabled) ImGui::BeginDisabled();
                    if (ImGui::Selectable(p.name.c_str(), isSelected)) {
                        m_selectedIndex = static_cast<int>(i);
                        m_selectedPresetId = p.id;
                        std::lock_guard<std::mutex> lk(m_bridgeMutex);
                        m_bridgeActivePresetName = p.name;
                    }
                    if (isSelected) ImGui::SetItemDefaultFocus();
                    if (disabled) ImGui::EndDisabled();
                }
            };

            for (const char* cat : kCategories) {
                drawCategory(cat, false);
            }
            drawCategory("Other Packs", true);

            ImGui::EndCombo();
        }

        ImGui::Checkbox("Match MabiPro Timing##FireballFX", &m_matchG13Timing);
        if (ImGui::IsItemHovered()) {
            ImGui::SetTooltip("Loops finite charge/flight effects and stretches short explosions to match MabiPro's full Fireball cadence.");
        }

        ImGui::Checkbox("Include Alchemy Fireball (Mana Forming)##FireballFX", &m_includeAlchemy);
        if (ImGui::IsItemHovered()) {
            ImGui::SetTooltip("Also applies the selected effect to Alchemy Fireball crystals fired via Mana Forming (cylinder charge, projectile, and explosion).");
        }

        ImGui::SetNextItemWidth(180.0f);
        ImGui::SliderFloat("Effect Scale##FireballFX", &m_scale, 0.5f, 2.0f, "%.2fx");
        ImGui::SameLine();
        if (ImGui::Button("Reset##fbScale")) {
            m_scale = 1.0f;
        }

        ImGui::EndDisabled();

        if (ImGui::Button("FX Studio##fbStudio")) {
            openFxStudioInBrowser();
        }
        if (ImGui::IsItemHovered()) {
            ImGui::SetTooltip("Open MabiFireballFXStudio_Standalone.html in your browser to create, preview, and validate custom Fireball FX packs.");
        }
        ImGui::SameLine();
        if (ImGui::Button("Reload##fbReload")) {
            m_manifestLoaded = false;
            m_forceReinject = true;
            ensureAssetsInjected();
        }
        if (ImGui::IsItemHovered()) {
            ImGui::SetTooltip("Rescan KananFireballFX/ (.zip packs, folders, and bundles) and reload emitters & textures live.");
        }
        ImGui::SameLine();
        if (ImGui::Button("Open Folder##fbDir")) {
            ensureFolderReadme();
            auto root = fxBundleRootPath();
            if (!root.empty()) {
                ShellExecuteW(nullptr, L"open", root.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
            }
        }

        if (!m_statusText.empty()) {
            ImGui::TextDisabled("%s", m_statusText.c_str());
        }

        ImGui::TreePop();
    }

    void FireballEffect::onConfigLoad(const Config& cfg) {
        m_isEnabled = cfg.get<bool>("FireballEffect.Enabled").value_or(false);
        m_selectedPresetId = cfg.get("FireballEffect.Preset").value_or("example_sakura_tempest");
        m_includeAlchemy = cfg.get<bool>("FireballEffect.IncludeAlchemy").value_or(true);
        m_matchG13Timing = cfg.get<bool>("FireballEffect.MatchG13Timing").value_or(true);
        m_scale = std::clamp(cfg.get<float>("FireballEffect.Scale").value_or(1.0f), 0.5f, 2.0f);
        if (m_manifestLoaded) {
            selectPresetById(m_selectedPresetId);
        }
        if (m_isEnabled) {
            m_forceReinject = true;
        }
    }

    void FireballEffect::onConfigSave(Config& cfg) {
        cfg.set<bool>("FireballEffect.Enabled", m_isEnabled);
        cfg.set("FireballEffect.Preset", m_selectedPresetId);
        cfg.set<bool>("FireballEffect.IncludeAlchemy", m_includeAlchemy);
        cfg.set<bool>("FireballEffect.MatchG13Timing", m_matchG13Timing);
        cfg.set<float>("FireballEffect.Scale", m_scale);
    }
}

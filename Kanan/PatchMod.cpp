#include <algorithm>

#include <imgui.h>

#include <Pattern.hpp>
#include <Scan.hpp>
#include <String.hpp>

#include "Log.hpp"
#include "MenuLocalization.hpp"
#include "PatchMod.hpp"

using namespace std;
using nlohmann::json;

namespace kanan {
    PatchMod::PatchMod(string patchName, string tooltip)
        : m_isEnabled{ false },
        m_patches{},
        m_hasFailingPatch{ false },
        m_patchName{ move(patchName) },
        m_tooltip{ move(tooltip) },
        m_configName{},
        m_category{}
    {
        buildConfigName();
    }

    bool PatchMod::addPatch(const string& location, const string& pattern, int offset, vector<int16_t> patchBytes, int n) {
        auto address = scan(location, pattern);
        
        if (!address) {
            log("[%s] Failed to find pattern %s", m_patchName.c_str(), pattern.c_str());

            m_hasFailingPatch = true;

            return false;
        }

        for (int i = 0; i < n; ++i) {
            address = scan(location, *address + 1, pattern);

            if (!address) {
                log("[%s] Failed to find pattern (I=%d, N=%d) %s", m_patchName.c_str(), i, n, pattern.c_str());

                m_hasFailingPatch = true;

                return false;
            }
        }

        log("[%s] Found address %p for pattern %s", m_patchName.c_str(), *address, pattern.c_str());

        Patch patch{};

        patch.address = *address + offset;
        patch.bytes = move(patchBytes);

        m_patches.emplace_back(patch);

        return true;
    }

    static string hexOf(const uint8_t* data, size_t size) {
        static const char digits[] = "0123456789ABCDEF";
        string out{};

        for (size_t i = 0; i < size; ++i) {
            out += digits[data[i] >> 4];
            out += digits[data[i] & 0xF];
            out += ' ';
        }

        return out;
    }

    // The one instruction in the module that pushes the address of a whole UTF-16 string
    // (68 imm32). Strings and the code that uses them survive client rebuilds far better than
    // code bytes, so this anchors a patch without baking in any address.
    optional<uintptr_t> PatchMod::findStringPush(const string& location, const string& text) {
        vector<uint8_t> utf16{};

        for (auto c : widen(text)) {
            utf16.push_back((uint8_t)(c & 0xFF));
            utf16.push_back((uint8_t)(c >> 8));
        }

        utf16.push_back(0);
        utf16.push_back(0);

        auto stringPattern = hexOf(utf16.data(), utf16.size());
        auto str = scan(location, stringPattern);

        if (!str || scan(location, *str + 2, stringPattern)) {
            log("[%s] %s the string \"%s\"", m_patchName.c_str(), str ? "Found more than one copy of" : "Failed to find", text.c_str());
            return {};
        }

        uint8_t push[5]{ 0x68 };
        auto strAddress = (uint32_t)*str;
        memcpy(push + 1, &strAddress, 4);

        auto pushPattern = hexOf(push, sizeof(push));
        auto site = scan(location, pushPattern);

        if (!site || scan(location, *site + 1, pushPattern)) {
            log("[%s] %s push of \"%s\"", m_patchName.c_str(), site ? "Found more than one" : "Failed to find the", text.c_str());
            return {};
        }

        log("[%s] Found the push of \"%s\" at %p", m_patchName.c_str(), text.c_str(), (void*)*site);

        return site;
    }

    // A jmp from the patch site to the code found by a second signature, searched for in the
    // `range` bytes after the site. The jump distance is computed here, so it keeps working when
    // a client rebuild moves the code around.
    bool PatchMod::addJumpPatch(const string& location, uintptr_t site, const string& targetPattern, int targetOffset,
        size_t range, vector<int16_t> tailBytes)
    {
        auto target = scan(site + 1, range, targetPattern);

        if (!target) {
            log("[%s] Failed to find the jump target %s", m_patchName.c_str(), targetPattern.c_str());
            m_hasFailingPatch = true;
            return false;
        }

        auto end = site + 1 + range;

        if (*target + 1 < end && scan(*target + 1, end - (*target + 1), targetPattern)) {
            log("[%s] Found more than one jump target %s", m_patchName.c_str(), targetPattern.c_str());
            m_hasFailingPatch = true;
            return false;
        }

        auto to = *target + targetOffset;
        auto rel = (int32_t)(to - (site + 5));

        Patch patch{};

        patch.address = site;
        patch.bytes = { 0xE9 };

        for (int i = 0; i < 4; ++i) {
            patch.bytes.push_back((int16_t)((rel >> (i * 8)) & 0xFF));
        }

        patch.bytes.insert(patch.bytes.end(), tailBytes.begin(), tailBytes.end());

        log("[%s] Jump at %p to %p (%s)", m_patchName.c_str(), (void*)site, (void*)to, location.c_str());

        m_patches.emplace_back(patch);

        return true;
    }

    void PatchMod::buildConfigName() {
        // Generate the config name from the name of the patch.
        m_configName = m_patchName;

        // Remove spaces.
        m_configName.erase(remove_if(begin(m_configName), end(m_configName), isspace), end(m_configName));

        // Add .Enabled
        m_configName.append(".Enabled");
    }

    void PatchMod::onPatchUI() {
        if (m_patches.empty() || m_hasFailingPatch) {
            return;
        }

        markLastPatchUILocalized();

        const char* locName = trModName(m_patchName);
        if (getMenuLanguage() != MenuLanguage::English && locName != m_patchName.c_str()) {
            std::string label = std::string(locName) + "###" + m_patchName;
            if (ImGui::Checkbox(label.c_str(), &m_isEnabled)) {
                apply();
            }
        }
        else {
            if (ImGui::Checkbox(m_patchName.c_str(), &m_isEnabled)) {
                apply();
            }
        }

        const char* locDesc = trModDesc(m_patchName, m_tooltip);
        if (locDesc != nullptr && locDesc[0] != '\0' && ImGui::IsItemHovered()) {
            ImGui::BeginTooltip();
            ImGui::PushTextWrapPos(ImGui::GetFontSize() * 24.0f);
            ImGui::TextUnformatted(locDesc);
            ImGui::PopTextWrapPos();
            ImGui::EndTooltip();
        }
    }

    void PatchMod::onConfigLoad(const Config& cfg) {
        const bool wasEnabled = m_isEnabled;

        m_isEnabled = cfg.get<bool>(m_configName).value_or(false);

        // apply() also undoes the patches, so call it when the setting turns a mod off (a config
        // profile switch used to leave the old patches applied).
        if (m_isEnabled || wasEnabled) {
            apply();
        }
    }

    void PatchMod::onConfigSave(Config& cfg) {
        cfg.set<bool>(m_configName, m_isEnabled);
    }

    void PatchMod::apply() {
        if (m_patches.empty() || m_hasFailingPatch) {
            return;
        }

        log("[%s] Toggling %s", m_patchName.c_str(), m_isEnabled ? "on" : "off");

        if (m_isEnabled) {
            for (auto& p : m_patches) {
                patch(p);
            }
        }
        else {
            for (auto& p : m_patches) {
                undoPatch(p);
            }
        }
    }

    bool Hookcall(void* toHook, void* ourFunct, int len)
    {
        if (len < 5)
        {
            return false;
        }
        DWORD curProtection;
        VirtualProtect(toHook, len, PAGE_EXECUTE_READWRITE, &curProtection);

        // x64: addresses are 64-bit; the rel32 is (target - site - 5) and must fit in int32.
        const int64_t relativeAddress = (int64_t)ourFunct - (int64_t)toHook - 5;
        if (relativeAddress < INT32_MIN || relativeAddress > INT32_MAX)
        {
            VirtualProtect(toHook, len, curProtection, &curProtection);
            return false;
        }

        memset(toHook, 0x90, len);
        *(BYTE*)toHook = 0xE8;
        *(int32_t*)((BYTE*)toHook + 1) = (int32_t)relativeAddress;

        DWORD temp;
        VirtualProtect(toHook, len, curProtection, &temp);

        return true;
    }

	bool Hookjmp(void* toHook, void* ourFunct, int len)
	{
		if (len < 5)
		{
			return false;
		}
		DWORD curProtection;
		VirtualProtect(toHook, len, PAGE_EXECUTE_READWRITE, &curProtection);

		const int64_t relativeAddress = (int64_t)ourFunct - (int64_t)toHook - 5;
		if (relativeAddress < INT32_MIN || relativeAddress > INT32_MAX)
		{
			VirtualProtect(toHook, len, curProtection, &curProtection);
			return false;
		}

		memset(toHook, 0x90, len);
		*(BYTE*)toHook = 0xE9;
		*(int32_t*)((BYTE*)toHook + 1) = (int32_t)relativeAddress;

		DWORD temp;
		VirtualProtect(toHook, len, curProtection, &temp);

		return true;
	}

	//the code i use for injecting stuff
	//patch bytes
	void Patchmem(BYTE* dst, BYTE* src, unsigned int size)
	{
		DWORD oldprotect;
		//set prems of area of memory to execute&read&write, copy the old perms into oldprotect
		VirtualProtect(dst, size, PAGE_EXECUTE_READWRITE, &oldprotect);
		//write our new bytes into the dst with the bytes in src
		memcpy(dst, src, size);
		//set the perms of the area of memory back to what ever it was before we were here
		VirtualProtect(dst, size, oldprotect, &oldprotect);

	}

    void from_json(const json& j, PatchMod& mod) {
        mod.m_patchName = j.at("name").get<string>();

        if (j.find("desc") != j.end()) {
            mod.m_tooltip = j.at("desc").get<string>();
        }

        if (j.find("category") != j.end()) {
            mod.m_category = j.at("category").get<string>();
        }

        for (const auto& patch : j.at("patches")) {
			auto location = patch.at("location").get<string>();
            int offset{ 0 };

            if (patch.find("offset") != patch.end()) {
                offset = patch.at("offset").get<int>();
            }

            int n{ 0 };

            if (patch.find("n") != patch.end()) {
                n = patch.at("n").get<int>();
            }

            // Optional: write a jmp to a second signature instead of fixed bytes.
            //   "jumpTo": { "pattern": "...", "offset": 0, "range": 4096 }
            // "patch" (optional) then holds the bytes written after the 5-byte jmp.
            // The site is "pattern" (+ "offset") or, with "pushString", the push of that string.
            if (patch.find("jumpTo") != patch.end()) {
                const auto& jumpTo = patch.at("jumpTo");
                optional<uintptr_t> site{};

                if (patch.find("pushString") != patch.end()) {
                    site = mod.findStringPush(location, patch.at("pushString").get<string>());
                }
                else {
                    auto pattern = patch.at("pattern").get<string>();

                    site = scan(location, pattern);
                    log(site ? "[%s] Found address for pattern %s" : "[%s] Failed to find pattern %s",
                        mod.m_patchName.c_str(), pattern.c_str());
                }

                if (!site) {
                    mod.m_hasFailingPatch = true;
                    continue;
                }

                auto tail = patch.find("patch") != patch.end() ? buildPattern(patch.at("patch").get<string>()) : vector<int16_t>{};

                mod.addJumpPatch(location, *site + offset, jumpTo.at("pattern").get<string>(),
                    jumpTo.value("offset", 0), jumpTo.value("range", (size_t)0x1000), move(tail));
                continue;
            }

            auto patchPattern = patch.at("patch").get<string>();

            if (patch.find("pushString") != patch.end()) {
                auto site = mod.findStringPush(location, patch.at("pushString").get<string>());

                if (!site) {
                    mod.m_hasFailingPatch = true;
                    continue;
                }

                Patch p{};
                p.address = *site + offset;
                p.bytes = buildPattern(patchPattern);
                mod.m_patches.emplace_back(p);
                continue;
            }

            auto pattern = patch.at("pattern").get<string>();

            mod.addPatch(location, pattern, offset, buildPattern(patchPattern), n);
        }

        mod.buildConfigName();
    }
}

#include <algorithm>
#include <cctype>
#include <cstdio>

#include <Windows.h>
#include <commdlg.h>
#include <shellapi.h>

#include <imgui.h>
#include <String.hpp>

#include "Kanan.hpp"
#include "Log.hpp"
#include "OpenProgram.hpp"

using namespace std;

namespace kanan {
    static string trimCopy(const string& s) {
        size_t begin = 0;
        size_t end = s.size();
        while (begin < end && isspace((unsigned char)s[begin])) {
            ++begin;
        }
        while (end > begin && isspace((unsigned char)s[end - 1])) {
            --end;
        }
        return s.substr(begin, end - begin);
    }

    OpenProgram::OpenProgram() {}

    void OpenProgram::onUI() {
        if (!ImGui::TreeNode(getName().c_str())) {
            return;
        }

        ImGui::TextWrapped(
            "Debug utility (Test builds only): opens any program or file of your choice. "
            "The program runs separately from the game.");

        ImGui::Spacing();

        if (ImGui::InputText("Program##OpenProgramPath", m_program.data(), m_program.size())) {
            m_status.clear();
        }
        ImGui::SameLine();
        if (ImGui::Button("Browse...##OpenProgramBrowse")) {
            browse();
        }

        ImGui::InputText("Arguments##OpenProgramArgs", m_arguments.data(), m_arguments.size());
        ImGui::InputTextWithHint("Start in##OpenProgramDir", "Optional folder",
            m_workingDirectory.data(), m_workingDirectory.size());

        if (ImGui::Button("Open##OpenProgramOpen")) {
            launch();
        }

        if (!m_status.empty()) {
            ImGui::TextWrapped("%s", m_status.c_str());
        }

        ImGui::TreePop();
    }

    void OpenProgram::browse() {
        wchar_t fileBuf[MAX_PATH * 4]{};
        string currentProgram = trimCopy(m_program.data());
        if (!currentProgram.empty()) {
            auto current = widen(currentProgram);
            wcsncpy_s(fileBuf, current.c_str(), _TRUNCATE);
        }

        OPENFILENAMEW ofn{};
        ofn.lStructSize = sizeof(ofn);
        ofn.hwndOwner = g_kanan != nullptr ? g_kanan->getWindow() : nullptr;
        ofn.lpstrFilter = L"Programs (*.exe)\0*.exe\0All Files (*.*)\0*.*\0";
        ofn.lpstrFile = fileBuf;
        ofn.nMaxFile = (DWORD)(sizeof(fileBuf) / sizeof(fileBuf[0]));
        ofn.lpstrTitle = L"Choose a program to open";
        ofn.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR;

        if (!GetOpenFileNameW(&ofn)) {
            return;
        }

        auto picked = narrow(fileBuf);
        strncpy_s(m_program.data(), m_program.size(), picked.c_str(), _TRUNCATE);
        m_status.clear();
    }

    void OpenProgram::launch() {
        string program = trimCopy(m_program.data());
        if (program.empty()) {
            m_status = "Enter a program path or click Browse to choose one.";
            return;
        }

        auto wideProgram = widen(program);
        auto args = trimCopy(m_arguments.data());
        auto wideArgs = widen(args);
        auto dir = trimCopy(m_workingDirectory.data());
        auto wideDir = widen(dir);

        auto result = (intptr_t)ShellExecuteW(
            nullptr,
            L"open",
            wideProgram.c_str(),
            args.empty() ? nullptr : wideArgs.c_str(),
            dir.empty() ? nullptr : wideDir.c_str(),
            SW_SHOWNORMAL);

        if (result > 32) {
            m_status = "Opened: " + program;
            log("[OpenProgram] Opened %s", program.c_str());
        }
        else {
            char buf[128]{};
            snprintf(buf, sizeof(buf), "Failed to open \"%s\" (ShellExecute error %d).",
                program.c_str(), (int)result);
            m_status = buf;
            log("[OpenProgram] Failed to open %s: %d", program.c_str(), (int)result);
        }
    }

    void OpenProgram::onConfigLoad(const Config& cfg) {
        strncpy_s(m_program.data(), m_program.size(),
            cfg.get("OpenProgram.Path").value_or("").c_str(), _TRUNCATE);
        strncpy_s(m_arguments.data(), m_arguments.size(),
            cfg.get("OpenProgram.Arguments").value_or("").c_str(), _TRUNCATE);
        strncpy_s(m_workingDirectory.data(), m_workingDirectory.size(),
            cfg.get("OpenProgram.WorkingDirectory").value_or("").c_str(), _TRUNCATE);
    }

    void OpenProgram::onConfigSave(Config& cfg) {
        auto saveString = [&](const char* key, const char* value) {
            string text = trimCopy(value);
            if (text.empty()) {
                cfg.getKeyValues().erase(key);
            }
            else {
                cfg.set(key, text);
            }
        };

        saveString("OpenProgram.Path", m_program.data());
        saveString("OpenProgram.Arguments", m_arguments.data());
        saveString("OpenProgram.WorkingDirectory", m_workingDirectory.data());
    }
}

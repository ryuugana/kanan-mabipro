#pragma once

#include <memory>

#include <FunctionHook.hpp>
#include <Patch.hpp>

#include "PatchMod.hpp"

namespace kanan {
    // Replaces Pleione's legacy ANSI (CF_TEXT) clipboard copy/paste with UTF-16 (CF_UNICODETEXT)
    // so Korean, Japanese, Chinese, and other Unicode text copy-pastes cleanly on any Windows locale.
    class UnicodeClipboard : public PatchMod {
    public:
        UnicodeClipboard();
        ~UnicodeClipboard();

        bool isAvailable() const override { return m_isAvailable; }
        int getQuickEnabledState() const override { return m_isAvailable ? (m_enabled ? 1 : 0) : -1; }

        void onPatchUI() override;

        void onConfigLoad(const Config& cfg) override;
        void onConfigSave(Config& cfg) override;

        bool isEnabled() const { return m_enabled; }

    private:
        void apply();

        bool m_enabled{ true };
        bool m_isAvailable{ false };
        Patch m_editTruncPatch{};
        std::unique_ptr<FunctionHook> m_setHook;
        std::unique_ptr<FunctionHook> m_getHook;
    };
}

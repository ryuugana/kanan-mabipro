#pragma once

#include <FunctionHook.hpp>

#include "Mod.hpp"

namespace kanan {
class AutoChangeChannels : public Mod {
public:
    AutoChangeChannels();

    void onFrame() override;
    void onUI() override;

    void onConfigLoad(const Config& cfg) override;
    void onConfigSave(Config& cfg) override;

private:
    bool m_is_enabled{};
    bool m_cc_when_targeted{};
    int m_channel{1};
    std::unique_ptr<FunctionHook> m_add_condition_hook{};

    // 700.2 x64: hooked core::IConditionMgr::OnAdd (Standard.dll 0x1801e9596):
    //   void OnAdd(IConditionMgr* this /*rcx*/, ECharacterCondition id /*edx*/, bool flag /*r8b*/)
    // (The old x86 anchor scanned Client.exe for a call to CConditionMgr::AddCondition with a
    // ConditionInfo*; that code is not in 700.2 Client.exe or Pleione.dll.)
    static void __fastcall hooked_on_add(void* condMgr, int conditionId, bool flag);
};
}

#include <Windows.h>
#include <cstdint>
#include <String.hpp>

#include "KCharacter.hpp"

using namespace std;

namespace kanan {
    namespace {
        using GetParameterFn = uintptr_t(__thiscall*)(uintptr_t character);

        // Verified against live G13 Pleione.dll / Standard.dll / ESL.dll:
        //   CCharacter vtable +0x50 -> core::IParameter* (IParameterBase2)
        //   IParameterBase2 +0x14   -> esl::CStringT<wchar_t> (unicode_string_implement*)
        //   unicode_string_implement +0x0C -> length, +0x1A -> wchar_t[]
        bool readCharacterNameSafe(uintptr_t character, wchar_t* out, size_t cap) {
            if (character < 0x10000 || out == nullptr || cap == 0) {
                return false;
            }
            out[0] = L'\0';
            __try {
                auto vtable = *(const uintptr_t**)character;
                if (vtable == nullptr) {
                    return false;
                }
                auto getParameter = (GetParameterFn)vtable[0x38 / sizeof(uintptr_t)];  // 606.1: was 0x50
                if (getParameter == nullptr) {
                    return false;
                }
                auto param = getParameter(character);
                if (param < 0x10000) {
                    return false;
                }
                auto impl = *(const uintptr_t*)(param + 0x14);
                if (impl < 0x10000) {
                    return false;
                }
                auto len = *(const uint32_t*)(impl + 0x0C);
                if (len == 0 || len >= 256) {
                    return false;
                }
                auto text = (const wchar_t*)(impl + 0x1A);
                size_t n = len < (cap - 1) ? len : (cap - 1);
                for (size_t i = 0; i < n; ++i) {
                    wchar_t c = text[i];
                    if (c == L'\0') {
                        n = i;
                        break;
                    }
                    out[i] = c;
                }
                out[n] = L'\0';
                return n > 0;
            }
            __except (EXCEPTION_EXECUTE_HANDLER) {
                out[0] = L'\0';
                return false;
            }
        }
    }

    optional<uint64_t> KCharacter::getID() const {
        if (entityID == nullptr) {
            return {};
        }

        return *entityID;
    }

    optional<std::string> KCharacter::getName() const {
        wchar_t buf[256]{};
        if (!readCharacterNameSafe((uintptr_t)this, buf, _countof(buf))) {
            return {};
        }
        return narrow(buf);
    }

    optional<Vector3> KCharacter::getPosition() const {
        if (action == nullptr) {
            return {};
        }

        auto context = action->animatorContext;

        if (context == nullptr) {
            return {};
        }

        auto framework = context->framework;

        if (framework == nullptr) {
            return {};
        }

        return framework->position;
    }

    optional<bool> KCharacter::isDead() const {
        if (parameter == nullptr) {
            return {};
        }

        return (parameter->status.value >> 1) & 1;
    }
}

// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <cstdlib>

#include "common/common_types.h"
#include "common/title_ids.h"

namespace VideoCore {

[[nodiscard]] constexpr bool IsXenoblade2CloudTitle(u64 program_id) noexcept {
    return program_id == Common::TitleId::Xenoblade2 || program_id == Common::TitleId::Xenoblade2Switch2;
}

[[nodiscard]] inline bool IsXenoblade2CloudPolicyEnabled(u64 program_id) noexcept {
    if (!IsXenoblade2CloudTitle(program_id)) {
        return false;
    }
    const char* const value = std::getenv("EDEN_NX2_NO_XC2_CLOUDS");
    return value == nullptr || value[0] == '\0' || value[0] == '0';
}

}

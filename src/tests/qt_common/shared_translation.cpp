// SPDX-FileCopyrightText: Copyright 2026 Orchid Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>

#include <QObject>
#include <catch2/catch_test_macros.hpp>

#include "common/settings_enums.h"
#include "qt_common/config/shared_translation.h"

TEST_CASE("CPU backend combobox lists NCE only when HAS_NCE is enabled",
          "[qt_common][cpu_backend_list]") {
    QObject parent;
    const auto translations = ConfigurationShared::ComboboxEnumeration(&parent);
    REQUIRE(translations != nullptr);

    const auto it = translations->find(Settings::EnumMetadata<Settings::CpuBackend>::Index());
    REQUIRE(it != translations->end());

    const auto has_backend = [&](Settings::CpuBackend backend) {
        return std::any_of(it->second.begin(), it->second.end(), [&](const auto& entry) {
            return entry.first == static_cast<u32>(backend);
        });
    };

    CHECK(has_backend(Settings::CpuBackend::Dynarmic));
#ifdef HAS_NCE
    CHECK(has_backend(Settings::CpuBackend::Nce));
#else
    CHECK_FALSE(has_backend(Settings::CpuBackend::Nce));
#endif
}

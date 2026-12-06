// SPDX-FileCopyrightText: Copyright 2026 Orchid Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <cstdint>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#ifdef ARCHITECTURE_x86_64
#include "dynarmic/src/dynarmic/backend/x64/commit_retry.h"

TEST_CASE("Dynarmic code space commit retries transient failures with stepped backoff",
          "[core][dynarmic_code_commit]") {
    using Dynarmic::Backend::X64::CommitCodeSpaceWithRetry;

    SECTION("immediate success commits in one call without sleeping") {
        int calls = 0;
        std::vector<std::uint32_t> sleeps;
        CHECK(CommitCodeSpaceWithRetry(
            16ULL << 20,
            [&] {
                ++calls;
                return true;
            },
            [] { return 1455U; },
            [&](std::uint32_t ms) { sleeps.push_back(ms); }));
        CHECK(calls == 1);
        CHECK(sleeps.empty());
    }

    SECTION("transient failure retries 10ms ten times then 100ms before succeeding") {
        int calls = 0;
        std::vector<std::uint32_t> sleeps;
        CHECK(CommitCodeSpaceWithRetry(
            32ULL << 20,
            [&] {
                ++calls;
                return calls == 13;
            },
            [] { return 1455U; },
            [&](std::uint32_t ms) { sleeps.push_back(ms); }));
        CHECK(calls == 13);
        REQUIRE(sleeps.size() == 12);
        for (std::size_t i = 0; i < 10; ++i) {
            CHECK(sleeps[i] == 10U);
        }
        CHECK(sleeps[10] == 100U);
        CHECK(sleeps[11] == 100U);
    }

    SECTION("persistent failure stops after 100 retries") {
        int calls = 0;
        std::vector<std::uint32_t> sleeps;
        CHECK_FALSE(CommitCodeSpaceWithRetry(
            64ULL << 20,
            [&] {
                ++calls;
                return false;
            },
            [] { return 1455U; },
            [&](std::uint32_t ms) { sleeps.push_back(ms); }));
        CHECK(calls == 101);
        CHECK(sleeps.size() == 100);
        CHECK(sleeps[9] == 10U);
        CHECK(sleeps[10] == 100U);
        CHECK(sleeps[99] == 100U);
    }
}
#endif

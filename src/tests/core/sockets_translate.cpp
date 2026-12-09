// SPDX-FileCopyrightText: Copyright 2026 Orchid Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <catch2/catch_test_macros.hpp>

#include "core/hle/service/sockets/sockets.h"
#include "core/hle/service/sockets/sockets_translate.h"
#include "core/internal_network/network.h"

using Service::Sockets::Errno;

TEST_CASE("Guest errno translation keeps failures failures", "[core][sockets]") {
    CHECK(Service::Sockets::Translate(Network::Errno::MSGSIZE) == Errno::MSGSIZE);
    CHECK(Service::Sockets::Translate(Network::Errno::NETUNREACH) == Errno::NETUNREACH);
    CHECK(Service::Sockets::Translate(Network::Errno::HOSTUNREACH) == Errno::HOSTUNREACH);
    CHECK(Service::Sockets::Translate(Network::Errno::NETDOWN) == Errno::NETDOWN);
    CHECK(Service::Sockets::Translate(Network::Errno::OTHER) != Errno::SUCCESS);
    CHECK(Service::Sockets::Translate(Network::Errno::OTHER) == Errno::INVAL);
    CHECK(Service::Sockets::Translate(Network::Errno::SUCCESS) == Errno::SUCCESS);
}

TEST_CASE("Guest errno values match the guest libc", "[core][sockets]") {
    CHECK(static_cast<u32>(Errno::MSGSIZE) == 90);
    CHECK(static_cast<u32>(Errno::NETDOWN) == 100);
    CHECK(static_cast<u32>(Errno::NETUNREACH) == 101);
    CHECK(static_cast<u32>(Errno::HOSTUNREACH) == 113);
}

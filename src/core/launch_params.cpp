// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <cctype>
#include <charconv>
#include <regex>
#include <string_view>

#include "common/assert.h"
#include "common/logging.h"
#include "common/settings.h"
#include "common/string_util.h"
#include "common/scm_rev.h"
#include "core/core.h"
#include "core/hle/service/acc/profile_manager.h"
#include "core/launch_params.h"

#undef _UNICODE
#include <getopt.h>
#ifndef _MSC_VER
#include <unistd.h>
#endif

namespace Core {
LaunchParams ParseLaunchParams(Core::System& system, int argc, char *argv[], wchar_t *argv_w[]) noexcept {
    LaunchParams p{};

    int option_index = 0;
    static struct option long_options[] = {
        // clang-format off
        {"debug", optional_argument, 0, 'd'},
        {"config", required_argument, 0, 'c'},
        {"fullscreen", no_argument, 0, 'f'},
        {"help", no_argument, 0, 'h'},
        {"home-menu", no_argument, 0, 'Q'},
        {"game", required_argument, 0, 'g'},
        {"multiplayer", required_argument, 0, 'm'},
        {"program", optional_argument, 0, 'p'},
        {"user", required_argument, 0, 'u'},
        {"version", no_argument, 0, 'v'},
        {"input-profile", required_argument, 0, 'i'},
        {"null-render", no_argument, 0, 'n'},
        {"singlecore", no_argument, 0, 's'},
        {"filter", no_argument, 0, 'x'},
        {"pack-nup", required_argument, 0, 'N'},
        {"extract-nup", required_argument, 0, 'X'},
        {"nup-chunked", no_argument, 0, 'C'},
        {"chunk-nup", required_argument, 0, 'K'},
        {"nup-chunk-min", required_argument, 0, 'M'},
        {0, 0, 0, 0},
        // clang-format on
    };

    constexpr char short_options[] = "d::c:fhg:m:p:u:vi:nsx";
    optind = 0;
    getopt_long(1, argv, short_options, long_options, &option_index);
    while (optind < argc) {
        if (std::string_view{argv[optind]} == "-qlaunch") {
            p.launch_qlaunch = true;
            ++optind;
            continue;
        }
        // -d takes an optional port (-d1234); -i takes the input profile. Both read optarg but
        // were declared without arguments, so optarg was null and they crashed.
        if (int arg = getopt_long(argc, argv, short_options, long_options, &option_index); arg != -1) {
            switch (char(arg)) {
            case 'd':
                p.override_gdb_port = optarg != nullptr
                                          ? uint16_t(atoi(optarg))
                                          : Settings::values.gdbstub_port.GetValue();
                break;
            case 'c':
                p.config_path = optarg;
                break;
            case 'f':
                p.fullscreen = true;
                LOG_INFO(Frontend, "Starting in fullscreen mode...");
                break;
            case 'Q':
                p.launch_qlaunch = true;
                break;
            case 'h':
                p.print_help = true;
                break;
            case 'g':
                p.filepath = std::string(optarg);
                break;
            case 'N':
                p.pack_nup_source = std::string(optarg);
                break;
            case 'X':
                p.extract_nup_source = std::string(optarg);
                break;
            case 'M':
                p.nup_chunk_min = std::strtoull(optarg, nullptr, 10);
                break;
            case 'K':
                p.chunk_nup_source = std::string(optarg);
                break;
            case 'C':
                p.nup_chunked = true;
                break;
            case 'i': {
                p.input_profile = std::string(optarg);
                break;
            }
            case 'm': {
                p.use_multiplayer = true;
                const std::string str_arg(optarg);
                // regex to check if the format is nickname:password@ip:port
                // with optional :password
                const std::regex re("^([^:]+)(?::(.+))?@([^:]+)(?::([0-9]+))?$");
                if (std::regex_match(str_arg, re)) {
                    std::smatch match;
                    std::regex_search(str_arg, match, re);
                    ASSERT(match.size() == 5);
                    p.nickname = match[1];
                    p.password = match[2];
                    p.address = match[3];
                    if (!match[4].str().empty()) {
                        p.port = u16(std::strtoul(match[4].str().c_str(), nullptr, 0));
                    }
                    std::regex nickname_re("^[a-zA-Z0-9._\\- ]+$");
                    ASSERT(std::regex_match(p.nickname, nickname_re) && "Nickname is not valid. Must be 4 to 20 alphanumeric characters");
                    ASSERT(!p.address.empty() && "Address is empty");
                }
                break;
            }
            case 'p':
                p.program_args = argv[optind];
                ++optind;
                break;
            case 'u': {
                // Launch game with a specific user
                const std::string_view argument{optarg};
                const bool argument_ok = !argument.empty() && std::ranges::all_of(argument, [](char c) {
                    return isdigit(static_cast<unsigned char>(c)) != 0;
                });
                p.selected_user.reset();
                int candidate = -1;
                if (argument_ok) {
                    const auto parsed = std::from_chars(argument.data(),
                                                        argument.data() + argument.size(), candidate);
                    if (parsed.ec != std::errc{}) {
                        LOG_ERROR(Frontend, "Invalid user index '{}'", argument);
                        break;
                    }
                } else {
                    // try to look it up by username, only finds the first username that matches.
                    auto const user_idx = system.GetProfileManager().GetUserIndex(optarg);
                    if (user_idx != std::nullopt) {
                        candidate = static_cast<int>(user_idx.value());
                    } else {
                        LOG_ERROR(Frontend, "Invalid user argument '{}'", optarg);
                        break;
                    }
                }
                if (candidate >= 0 &&
                    system.GetProfileManager().UserExistsIndex(static_cast<std::size_t>(candidate))) {
                    p.selected_user = candidate;
                } else {
                    LOG_ERROR(Frontend, "Selected user {} doesn't exist", candidate);
                }
                break;
            }
            case 'v':
                p.print_version = true;
                break;
            case 'n':
                p.force_null_render = true;
                break;
            case 's':
                p.force_single_core = true;
                break;
            case 'x':
                p.log_filter = argv[optind];
                ++optind;
                break;
            }
        } else if (optind < argc) {
            if (strcmp(argv[optind], "-hlaunch") == 0) {
                p.launch_hlaunch = true;
            } else if (strcmp(argv[optind], "-setup") == 0) {
                p.launch_setup = true;
            } else {
                // qt feeds utf8 data, sdl frontend feeds raw utf16 data
#ifdef _WIN32
                p.filepath = argv_w != nullptr
                    ? Common::UTF16ToUTF8(argv_w[optind])
                    : argv[optind];
#else
                p.filepath = argv[optind];
#endif
            }
            optind++;
        }
    }
    p.argv0 = argv[0];
    return p;
}

void ApplyLaunchParams(LaunchParams const& lp) noexcept {
    // apply the log_filter setting
    // the logger was initialized before and doesn't pick up the filter on its own
    Common::Log::Filter filter{};
    filter.ParseFilterString(lp.log_filter.value_or(Settings::values.log_filter.GetValue()));
    Common::Log::SetGlobalFilter(filter);

    if (!lp.program_args.empty()) {
        Settings::values.program_args = lp.program_args;
    }
    if (!lp.input_profile.empty()) {
        auto& players = Settings::values.players.GetValue();
        players[0].profile_name = lp.input_profile;
    }
    if (lp.selected_user.has_value()) {
        Settings::values.current_user = std::clamp(*lp.selected_user, 0, 7);
    }
    if (lp.override_gdb_port.has_value()) {
        Settings::values.use_gdbstub = true;
        Settings::values.gdbstub_port = *lp.override_gdb_port;
    }
    if (lp.force_single_core) {
        Settings::values.use_multi_core = false;
    }
    if (lp.force_null_render) {
        Settings::values.renderer_backend = Settings::RendererBackend::Null;
    }

    if (lp.print_version) {
        LOG_INFO(Frontend, "Eden {} {}", Common::g_scm_branch, Common::g_scm_desc);
    }
    if (lp.print_help) {
        LOG_INFO(Frontend,
            "Usage: {}"
            " [options] <filename>\n"
            "-c, --config          Load the specified configuration file\n"
            "-f, --fullscreen      Start in fullscreen mode\n"
            "-g, --game            File path of the game to load\n"
            "-h, --help            Display this help and exit\n"
            "--home-menu           Start the firmware Home Menu (Qt)\n"
            "-m, --multiplayer=nick:password@address:port"
            " Nickname, password, address and port for multiplayer\n"
            "-p, --program         Pass following string as arguments to executable\n"
            "-u, --user            Select a specific user profile from 0 to 7\n"
            "-d, --debug           Run the GDB stub on a port from 1 to 65535\n"
            "-v, --version         Output version information and exit\n"
            "--pack-nup <dump> [<out.nup>]"
            " Pack a loose dump with all its updates and DLC into a NUP file and exit\n"
            "--extract-nup <in.nup> [<folder>]"
            " Extract and verify every package of a NUP file and exit\n"
            "--chunk-nup <in.nup> <out.nup>"
            " Rewrite every member of a NUP as zstd-chunked (codec 3), keeping its layout, and exit\n"
            "--nup-chunk-min <bytes>"
            " With --pack-nup/--chunk-nup: members up to this size keep codec 1 (default 64 KiB)\n"
            "--nup-chunked         With --pack-nup: store members as zstd-chunked (64 KiB blocks)\n",
            lp.argv0
        );
    }
}

}

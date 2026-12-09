// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <catch2/catch_test_macros.hpp>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string_view>
#include <vector>
#include "common/fs/fs_util.h"
#include "core/core.h"
#include "core/file_sys/vfs/vfs_real.h"
#include "core/loader/loose_directory.h"
#include "core/loader/deconstructed_rom_directory.h"
#include "core/file_sys/romfs.h"
#include "core/file_sys/registered_cache.h"
#include "core/file_sys/romfs_factory.h"
#include "core/hle/service/am/applet_manager.h"
#include "core/hle/service/filesystem/filesystem.h"
#include "core/loader/loader.h"
#include "core/file_sys/nup_writer.h"
#include "qt_common/game_list/discovery.h"

namespace {
namespace fs = std::filesystem;
struct LooseTestDirectory {
    fs::path root = fs::temp_directory_path() /
                    ("loose-program-test-" +
                     std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    ~LooseTestDirectory() {
        std::error_code ec;
        fs::remove_all(root, ec);
    }
    static void Put(const fs::path& file, std::string_view content = "main") {
        fs::create_directories(file.parent_path());
        std::ofstream(file, std::ios::binary) << content;
    }
    static void ExeFS(const fs::path& dir, std::string_view content = "main") {
        Put(dir / "main", content);
        Put(dir / "main.npdm", "npdm");
    }
};
} // namespace

TEST_CASE("Loose consolidated cross-generation program1 layouts resolve to the native program",
          "[loose_directory]") {
    LooseTestDirectory t;
    const auto game = t.root / fs::path{u8"Kirby 星のカービィ"};
    const auto version = game / "updates/65536";
    const auto program1 = version / "program1";
    // Consolidated cross-generation update package: the program folder is the package
    // itself, with its ExeFS beside a structurally empty RomFS placeholder.
    LooseTestDirectory::ExeFS(program1 / "exefs");
    LooseTestDirectory::Put(program1 / "romfs/Empty", "");
    LooseTestDirectory::ExeFS(game / "base/exefs", "base");
    LooseTestDirectory::Put(game / "base/romfs/data.bin", "basedata");

    for (const auto& directory : {game, program1, program1 / "exefs"}) {
        CHECK(Loader::ResolveLooseProgramPath(directory) == program1 / "exefs/main");
    }
    // The game root carries dlc/ and sidecars: unwinding package, program1 and version
    // folder must land here and not at the update package.
    CHECK(Loader::LooseGameRootFromMain(program1 / "exefs/main") == game);
    const auto vfs = std::make_shared<FileSys::RealVfsFilesystem>();
    auto main = Core::GetGameFileFromPath(vfs, Common::FS::PathToUTF8String(game));
    REQUIRE(main);
    CHECK(main->ReadAllBytes() == std::vector<u8>{'m', 'a', 'i', 'n'});
    main.reset();

    SECTION("upgrade alias") {
        LooseTestDirectory::ExeFS(game / "upgrade/65536/program1/exefs", "upgrade program1");
        fs::remove_all(game / "updates");
        CHECK(Loader::ResolveLooseProgramPath(game) ==
              game / "upgrade/65536/program1/exefs/main");
        CHECK(Loader::LooseGameRootFromMain(game / "upgrade/65536/program1/exefs/main") == game);
    }
    SECTION("empty program1 falls back") {
        fs::remove(program1 / "exefs/main.npdm");
        // An incomplete program1 is not selected and does not throw; the complete base
        // package still resolves.
        CHECK(Loader::ResolveLooseProgramPath(game) == game / "base/exefs/main");
        CHECK_FALSE(Loader::ResolveLooseProgramPath(program1));
    }
    SECTION("base directory is structured") {
        const auto base = game / "base";
        // The complete consolidated program1 under updates/ keeps winning until removed.
        fs::remove_all(game / "updates");
        fs::remove_all(base / "exefs");
        LooseTestDirectory::ExeFS(base / "program/0/exefs", "structured base");
        CHECK(Loader::ResolveLooseProgramPath(game) == base / "program/0/exefs/main");
        CHECK(Loader::LooseGameRootFromMain(base / "program/0/exefs/main") == game);
    }
}

TEST_CASE("Loose consolidated program1 beside numbered programs resolves and keeps the game root",
          "[loose_directory]") {
    LooseTestDirectory t;
    const auto game = t.root / "Game";
    const auto programs = game / "upgrade/65536/program";
    // A numbered program wins while complete; the consolidated package takes over once
    // the numbered programs cannot provide a full ExeFS.
    LooseTestDirectory::ExeFS(programs / "1/exefs", "numbered");
    LooseTestDirectory::ExeFS(programs / "program1/exefs", "consolidated");
    CHECK(Loader::ResolveLooseProgramPath(game) == programs / "1/exefs/main");

    LooseTestDirectory::ExeFS(programs / "0/exefs", "zero");
    CHECK(Loader::ResolveLooseProgramPath(game) == programs / "1/exefs/main");
    fs::remove(programs / "1/exefs/main.npdm");
    fs::remove(programs / "0/exefs/main.npdm");
    CHECK(Loader::ResolveLooseProgramPath(game) == programs / "program1/exefs/main");
    CHECK(Loader::LooseGameRootFromMain(programs / "program1/exefs/main") == game);
}

TEST_CASE("Loose edition folders prefer a complete native program and retain legacy fallback",
          "[loose_directory]") {
    LooseTestDirectory t;
    const auto game = t.root / fs::path{u8"Kirby 日本語"};
    const auto programs = game / "upgrade/65536/program";
    LooseTestDirectory::ExeFS(game / "base/exefs", "base");
    LooseTestDirectory::ExeFS(game / "updates/65536/exefs", "update");
    LooseTestDirectory::ExeFS(game / "updates/999999_old/exefs", "invalid update directory");
    LooseTestDirectory::ExeFS(programs / "0/exefs", "program0");
    LooseTestDirectory::ExeFS(programs / "1/exefs", "program1");
    for (const auto& directory : {game, game / "upgrade", programs.parent_path(), programs,
                                  programs / "0", programs / "1"}) {
        REQUIRE(Loader::ResolveLooseProgramPath(directory) == programs / "1/exefs/main");
    }
    REQUIRE(Loader::LooseGameRootFromMain(programs / "1/exefs/main") == game);
    const auto vfs = std::make_shared<FileSys::RealVfsFilesystem>();
    auto main = Core::GetGameFileFromPath(vfs, Common::FS::PathToUTF8String(game));
    REQUIRE(main);
    CHECK(main->ReadAllBytes() == std::vector<u8>{'p', 'r', 'o', 'g', 'r', 'a', 'm', '1'});
    main.reset();
    fs::remove(programs / "1/exefs/main.npdm");
    CHECK(Loader::ResolveLooseProgramPath(game) == programs / "0/exefs/main");
    fs::remove(programs / "0/exefs/main");
    CHECK(Loader::ResolveLooseProgramPath(game) == game / "updates/65536/exefs/main");
    fs::remove_all(game / "updates");
    CHECK(Loader::ResolveLooseProgramPath(game) == game / "base/exefs/main");
    CHECK(Loader::ResolveLooseProgramPath(game / "base/exefs") == game / "base/exefs/main");
    LooseTestDirectory::Put(game / "main", "direct main");
    CHECK(Loader::ResolveLooseProgramPath(game) == game / "main");
}

TEST_CASE("Loose edition discovery chooses one program in shallow and deep scans",
          "[loose_directory]") {
    LooseTestDirectory t;
    const auto game = t.root / "Game";
    const auto programs = game / "upgrade/327680/program";
    LooseTestDirectory::ExeFS(game / "base/exefs");
    LooseTestDirectory::ExeFS(game / "updates/65536/exefs");
    const auto scan = [](const fs::path& root, bool deep) {
        return GameListDiscovery::Discover(root, deep,
                                           [](const fs::path& file) { return file.filename() == "main"; },
                                           [] { return false; });
    };
    for (const bool deep : {false, true}) {
        REQUIRE(scan(t.root, deep).files.size() == 2);
    }
    LooseTestDirectory::ExeFS(programs / "0/exefs");
    LooseTestDirectory::ExeFS(programs / "1/exefs");
    for (const auto& root : {t.root, game, programs, programs / "0", programs / "0/exefs"}) {
        for (const bool deep : {false, true}) {
            const auto result = scan(root, deep);
            REQUIRE(result.files.size() == 1);
            CHECK(result.files.front() == programs / "1/exefs/main");
        }
    }
    fs::remove(programs / "1/exefs/main.npdm");
    for (const bool deep : {false, true}) {
        const auto fallback = scan(t.root, deep);
        REQUIRE(fallback.files.size() == 1);
        CHECK(fallback.files.front() == programs / "0/exefs/main");
    }
}

TEST_CASE("Loose consolidated program1 discovery chooses the native program in shallow and deep scans",
          "[loose_directory]") {
    LooseTestDirectory t;
    const auto game = t.root / "Game";
    const auto program1 = game / "updates/65536/program1";
    const auto native_main = program1 / "exefs/main";
    LooseTestDirectory::ExeFS(game / "base/exefs", "legacy base");
    LooseTestDirectory::ExeFS(program1 / "exefs", "native edition");

    const auto scan = [](const fs::path& root, bool deep) {
        return GameListDiscovery::Discover(root, deep,
                                           [](const fs::path& file) {
                                               return file.filename() == "main";
                                           },
                                           [] { return false; });
    };

    for (const bool deep : {false, true}) {
        for (const auto& root : {t.root, game}) {
            const auto result = scan(root, deep);
            REQUIRE(result.files.size() == 1);
            CHECK(result.files.front() == native_main);
        }
    }
}

TEST_CASE("Loose nested updates select the newest complete program and preserve the game root",
          "[loose_directory]") {
    LooseTestDirectory t;
    const auto game = t.root / fs::path{u8"Xenoblade 日本語"};
    const auto base = game / "base/program/0";
    const auto old = game / "updates/65536/program";
    const auto newest = game / "updates/262144/program";
    LooseTestDirectory::ExeFS(base / "exefs", "base");
    LooseTestDirectory::ExeFS(old / "1/exefs", "old native");
    LooseTestDirectory::ExeFS(newest / "0/exefs", "new legacy");
    LooseTestDirectory::ExeFS(newest / "1/exefs", "new native");
    LooseTestDirectory::ExeFS(game / "updates/999999_old/program/1/exefs", "invalid version");
    for (const auto& directory : {game, newest.parent_path(), newest, newest / "0", newest / "1"}) {
        CHECK(Loader::ResolveLooseProgramPath(directory) == newest / "1/exefs/main");
    }
    for (const auto& package : {base, old / "1", newest / "0", newest / "1"}) {
        CHECK(Loader::LooseGameRootFromMain(package / "exefs/main") == game);
    }
    const auto vfs = std::make_shared<FileSys::RealVfsFilesystem>();
    auto main = Core::GetGameFileFromPath(vfs, Common::FS::PathToUTF8String(game));
    REQUIRE(main);
    CHECK(main->ReadAllBytes() == std::vector<u8>{'n', 'e', 'w', ' ', 'n', 'a', 't', 'i', 'v', 'e'});
    main.reset();
    fs::remove(newest / "1/exefs/main.npdm");
    CHECK(Loader::ResolveLooseProgramPath(game) == newest / "0/exefs/main");
    fs::remove(newest / "0/exefs/main.npdm");
    CHECK(Loader::ResolveLooseProgramPath(game) == old / "1/exefs/main");
    fs::remove_all(game / "updates");
    CHECK(Loader::ResolveLooseProgramPath(game) == base / "exefs/main");
    CHECK(Loader::ResolveLooseProgramPath(game / "base") == base / "exefs/main");
}

TEST_CASE("Loose nested edition discovery omits sibling and DLC executables",
          "[loose_directory]") {
    LooseTestDirectory t;
    const auto game = t.root / "Game";
    const auto programs = game / "updates/262144/program";
    LooseTestDirectory::ExeFS(game / "base/program/0/exefs");
    LooseTestDirectory::ExeFS(programs / "0/exefs");
    LooseTestDirectory::ExeFS(programs / "1/exefs");
    LooseTestDirectory::ExeFS(game / "dlc/0100ff500e34b001/0/base/program/0/exefs");
    const auto scan = [](const fs::path& root, bool deep) {
        return GameListDiscovery::Discover(root, deep,
                                           [](const fs::path& file) { return file.filename() == "main"; },
                                           [] { return false; });
    };
    for (const auto& root : {t.root, game, programs, programs / "0/exefs"}) {
        for (const bool deep : {false, true}) {
            const auto result = scan(root, deep);
            REQUIRE(result.files.size() == 1);
            CHECK(result.files.front() == programs / "1/exefs/main");
        }
    }
    fs::remove_all(game / "updates");
    for (const bool deep : {false, true}) {
        const auto result = scan(t.root, deep);
        REQUIRE(result.files.size() == 1);
        CHECK(result.files.front() == game / "base/program/0/exefs/main");
    }
}

TEST_CASE("Loose discovery lists an update-only edition in a dotted version folder",
          "[loose_directory]") {
    LooseTestDirectory t;
    const auto game = t.root / "Game";
    const auto exefs = game / "updates/1.2.1/program/1/exefs";
    LooseTestDirectory::ExeFS(exefs);
    LooseTestDirectory::Put(exefs.parent_path() / "romfs/data.bin", "payload");
    for (const bool deep : {false, true}) {
        const auto result = GameListDiscovery::Discover(
            t.root, deep, [](const fs::path& file) { return file.filename() == "main"; },
            [] { return false; });
        REQUIRE(result.files.size() == 1);
        CHECK(result.files.front() == exefs / "main");
        const auto root = FileSys::Nup::DumpRootFromMain(result.files.front());
        REQUIRE(root.has_value());
        CHECK(*root == game);
    }
}

TEST_CASE("Loose discovery keeps only the newest flat update beside an older edition",
          "[loose_directory]") {
    LooseTestDirectory t;
    const auto game = t.root / "Game";
    LooseTestDirectory::ExeFS(game / "updates/327680/exefs");
    LooseTestDirectory::ExeFS(game / "updates/262144/program/1/exefs");
    const auto result = GameListDiscovery::Discover(
        t.root, false, [](const fs::path& file) { return file.filename() == "main"; },
        [] { return false; });
    REQUIRE(result.files.size() == 1);
    CHECK(result.files.front() == game / "updates/327680/exefs/main");
}

TEST_CASE("Loose flat updates cold start the edition program like the packed NUP",
          "[loose_directory]") {
    constexpr u64 legacy_id = 0x0100ABCD00010000ULL;
    constexpr u64 edition_id = 0x0400ABCD00010001ULL;
    const auto program = [](const fs::path& exefs, u64 id, size_t size = 0x20) {
        std::string npdm(0x20, '\0');
        npdm.replace(0, 4, "ACI0");
        for (size_t i = 0; i < 8; ++i) {
            npdm[0x10 + i] = static_cast<char>(id >> (8 * i));
        }
        npdm.resize(size);
        LooseTestDirectory::Put(exefs / "main", "main");
        LooseTestDirectory::Put(exefs / "main.npdm", npdm);
    };
    LooseTestDirectory t;
    const auto game = t.root / "Game";
    const auto updates = game / "updates";
    program(game / "base/exefs", legacy_id);

    SECTION("an older edition beats a newer legacy update") {
        program(updates / "131072/exefs", legacy_id);
        program(updates / "65536/exefs", edition_id);
        CHECK(Loader::ResolveLooseProgramPath(game) == updates / "65536/exefs/main");
    }
    SECTION("the newest of several editions wins") {
        program(updates / "65536/exefs", edition_id);
        program(updates / "131072/exefs", legacy_id);
        program(updates / "196608/exefs", edition_id);
        program(updates / "262144/exefs", legacy_id);
        CHECK(Loader::ResolveLooseProgramPath(game) == updates / "196608/exefs/main");
    }
    SECTION("only legacy updates keep the newest") {
        program(updates / "65536/exefs", legacy_id);
        program(updates / "131072/exefs", legacy_id);
        CHECK(Loader::ResolveLooseProgramPath(game) == updates / "131072/exefs/main");
    }
    SECTION("only an edition update") {
        program(updates / "65536/exefs", edition_id);
        CHECK(Loader::ResolveLooseProgramPath(game) == updates / "65536/exefs/main");
    }
    SECTION("no updates folder boots the base") {
        CHECK(Loader::ResolveLooseProgramPath(game) == game / "base/exefs/main");
    }
    SECTION("a Switch 2 program 0 is an edition only beside a Switch 1 base") {
        program(updates / "131072/exefs", legacy_id);
        program(updates / "65536/exefs", edition_id - 1);
        CHECK(Loader::ResolveLooseProgramPath(game) == updates / "65536/exefs/main");
        program(game / "base/exefs", edition_id - 1);
        CHECK(Loader::ResolveLooseProgramPath(game) == updates / "131072/exefs/main");
    }
    SECTION("an unreadable NPDM keeps the newest update") {
        LooseTestDirectory::ExeFS(updates / "131072/exefs");
        program(updates / "65536/exefs", edition_id);
        CHECK(Loader::ResolveLooseProgramPath(game) == updates / "131072/exefs/main");
    }
    SECTION("a program ID ending at the NPDM end is read") {
        program(updates / "131072/exefs", legacy_id, 0x18);
        program(updates / "65536/exefs", edition_id);
        CHECK(Loader::ResolveLooseProgramPath(game) == updates / "65536/exefs/main");
    }
    SECTION("a program ID cut off by the NPDM end keeps the newest update") {
        program(updates / "131072/exefs", legacy_id, 0x17);
        program(updates / "65536/exefs", edition_id);
        CHECK(Loader::ResolveLooseProgramPath(game) == updates / "131072/exefs/main");
    }
    SECTION("a zero program ID is not an edition") {
        program(updates / "131072/exefs", 0);
        program(updates / "65536/exefs", edition_id);
        CHECK(Loader::ResolveLooseProgramPath(game) == updates / "65536/exefs/main");
    }
}

TEST_CASE("Loose add-on content resolves nested extracted program data", "[loose_directory]") {
    LooseTestDirectory t;
    const auto game = t.root / "Game";
    const auto exefs = game / "updates/262144/program/1/exefs";
    LooseTestDirectory::ExeFS(exefs);
    const auto addon = game / "dlc/0100ff500e34b001";
    SECTION("legacy flat RomFS") {
        LooseTestDirectory::Put(addon / "0/romfs/data.bin", "payload");
    }
    SECTION("nested base program RomFS") {
        LooseTestDirectory::Put(addon / "0/base/program/0/romfs/data.bin", "payload");
    }
    SECTION("nested program RomFS") {
        LooseTestDirectory::Put(addon / "0/program/0/romfs/data.bin", "payload");
    }
    SECTION("base RomFS") {
        LooseTestDirectory::Put(addon / "0/base/romfs/data.bin", "payload");
    }
    SECTION("newest valid version wins") {
        LooseTestDirectory::Put(addon / "0/romfs/data.bin", "old");
        LooseTestDirectory::Put(addon / "65536/base/program/0/romfs/data.bin", "payload");
        LooseTestDirectory::Put(addon / "999999_old/romfs/data.bin", "invalid");
    }
    SECTION("patched add-on replaces its base") {
        LooseTestDirectory::Put(addon / "0/base/program/0/romfs/data.bin", "old");
        LooseTestDirectory::Put(addon / "0/updates/65536/program/0/romfs/data.bin", "payload");
        LooseTestDirectory::Put(addon / "0/updates/x1/program/0/romfs/data.bin", "invalid");
    }
    SECTION("a version name too long for a number is skipped") {
        LooseTestDirectory::Put(addon / "0/romfs/data.bin", "payload");
        LooseTestDirectory::Put(addon / "123456789012345678901234567890/romfs/data.bin", "invalid");
    }
    SECTION("a patch name too long for a number is skipped") {
        LooseTestDirectory::Put(addon / "0/base/program/0/romfs/data.bin", "old");
        LooseTestDirectory::Put(addon / "0/updates/65536/program/0/romfs/data.bin", "payload");
        LooseTestDirectory::Put(
            addon / "0/updates/123456789012345678901234567890/program/0/romfs/data.bin", "invalid");
    }
    SECTION("newest version wins when created first") {
        LooseTestDirectory::Put(addon / "65536/romfs/data.bin", "payload");
        LooseTestDirectory::Put(addon / "0/romfs/data.bin", "old");
    }
    SECTION("a patch without program data keeps the base") {
        LooseTestDirectory::Put(addon / "0/base/program/0/romfs/data.bin", "payload");
        LooseTestDirectory::Put(addon / "0/updates/65536/readme.txt", "invalid");
    }
    FileSys::RealVfsFilesystem vfs;
    const auto dir = vfs.OpenDirectory(exefs.string());
    const auto entries = Loader::FindLooseAOC(dir, 0x0100FF500E34A000ULL);
    REQUIRE(entries.size() == 1);
    CHECK(entries.front().first == 0x0100FF500E34B001ULL);
    const auto data = entries.front().second->GetFile("data.bin");
    REQUIRE(data);
    const auto bytes = data->ReadAllBytes();
    CHECK(std::string(bytes.begin(), bytes.end()) == "payload");
    CHECK(Loader::FindLooseAOC(dir, 0x0100123400000000ULL).empty());
}

TEST_CASE("Loose add-on version names never abort the boot for any shape",
          "[loose_directory][loose_addon_names]") {
    struct Row {
        std::string name;
        bool valid;
    };
    const std::vector<Row> rows = {
        {"0", true},
        {"65536", true},
        {"18446744073709551615", true},
        {"18446744073709551616", false},
        {"99999999999999999999999999", false},
        {"", false},
        {"-1", false},
        {"+1", false},
        {" 1", false},
        {"1 ", false},
        {"0x10", false},
        {"1.2", false},
        {"abc", false},
        {"\xff\xfe", false},
    };
    for (const auto& row : rows) {
        INFO("version folder name = '" << row.name << "'");
        LooseTestDirectory t;
        const auto game = t.root / "Game";
        const auto exefs = game / "updates/196608/exefs";
        LooseTestDirectory::ExeFS(exefs);
        const auto addon = game / "dlc/0100ff500e34b001";
        LooseTestDirectory::Put(addon / row.name / "romfs/data.bin", "payload");
        LooseTestDirectory::Put(addon / row.name / "romfs/marker", row.name);
        FileSys::RealVfsFilesystem vfs;
        std::vector<std::pair<u64, FileSys::VirtualDir>> entries;
        CHECK_NOTHROW(entries = Loader::FindLooseAOC(vfs.OpenDirectory(exefs.string()),
                                                     0x0100FF500E34A000ULL));
        if (row.valid) {
            REQUIRE(entries.size() == 1);
            const auto data = entries.front().second->GetFile("data.bin");
            REQUIRE(data);
            const auto bytes = data->ReadAllBytes();
            CHECK(std::string(bytes.begin(), bytes.end()) == "payload");
        } else {
            CHECK(entries.empty());
        }
    }

    LooseTestDirectory t;
    const auto game = t.root / "Game";
    const auto exefs = game / "updates/196608/exefs";
    LooseTestDirectory::ExeFS(exefs);
    const auto addon = game / "dlc/0100ff500e34b001";
    LooseTestDirectory::Put(addon / "18446744073709551615/romfs/data.bin", "newest");
    LooseTestDirectory::Put(addon / "1/romfs/data.bin", "oldest");
    LooseTestDirectory::Put(addon / "99999999999999999999999999/romfs/data.bin", "invalid");
    FileSys::RealVfsFilesystem vfs;
    const auto entries = Loader::FindLooseAOC(vfs.OpenDirectory(exefs.string()),
                                              0x0100FF500E34A000ULL);
    REQUIRE(entries.size() == 1);
    const auto data = entries.front().second->GetFile("data.bin");
    REQUIRE(data);
    const auto bytes = data->ReadAllBytes();
    CHECK(std::string(bytes.begin(), bytes.end()) == "newest");
}

TEST_CASE("Loose sibling programs resolve by program index", "[loose_directory]") {
    LooseTestDirectory t;
    const auto programs = t.root / "Game/updates/196608/program";
    LooseTestDirectory::ExeFS(programs / "1/exefs");
    LooseTestDirectory::Put(programs / "1/romfs/own.bin", "own");
    LooseTestDirectory::Put(programs / "0/romfs/data.bin", "payload");
    LooseTestDirectory::Put(programs / "2/exefs/main", "no romfs");
    LooseTestDirectory::Put(programs / "old/romfs/data.bin", "invalid");
    FileSys::RealVfsFilesystem vfs;
    const auto entries =
        Loader::FindLooseSiblingPrograms(vfs.OpenDirectory((programs / "1/exefs").string()),
                                         0x0400453019AA8001ULL);
    REQUIRE(entries.size() == 1);
    CHECK(entries.front().first == 0x0400453019AA8000ULL);
    REQUIRE(entries.front().second->GetFile("data.bin"));

    LooseTestDirectory::ExeFS(t.root / "Flat/exefs");
    CHECK(Loader::FindLooseSiblingPrograms(vfs.OpenDirectory((t.root / "Flat/exefs").string()),
                                           0x0400453019AA8001ULL)
              .empty());

    // No program 0 in the dump: nothing to register, fsp-srv stands the running program in.
    const auto lone = t.root / "Lone/updates/1114112/program";
    LooseTestDirectory::ExeFS(lone / "1/exefs");
    LooseTestDirectory::Put(lone / "1/romfs/dummy.bin", "own");
    CHECK(Loader::FindLooseSiblingPrograms(vfs.OpenDirectory((lone / "1/exefs").string()),
                                           0x0400E95004038001ULL)
              .empty());

    // A running program 0 never points at itself.
    const auto zero = t.root / "Zero/program";
    LooseTestDirectory::ExeFS(zero / "0/exefs");
    LooseTestDirectory::Put(zero / "0/romfs/data.bin", "own");
    CHECK(Loader::FindLooseSiblingPrograms(vfs.OpenDirectory((zero / "0/exefs").string()),
                                           0x0400E95004038000ULL)
              .empty());
}

namespace {
struct NoRomFSLoader final : Loader::AppLoader {
    NoRomFSLoader() : AppLoader(nullptr) {}
    Loader::FileType GetFileType() const override {
        return Loader::FileType::Unknown;
    }
    LoadResult Load(Kernel::KProcess&, Core::System&) override {
        return {Loader::ResultStatus::ErrorNotImplemented, {}};
    }
};
} // namespace

TEST_CASE("RomFS factory serves loose sibling programs by program index", "[loose_directory]") {
    LooseTestDirectory t;
    const auto programs = t.root / "Game/program";
    LooseTestDirectory::ExeFS(programs / "1/exefs");
    LooseTestDirectory::Put(programs / "0/romfs/data.bin", "payload");
    LooseTestDirectory::Put(t.root / "Game/dlc/0100453019AA9001/0/romfs/addon.bin", "addon");
    FileSys::RealVfsFilesystem vfs;
    const auto exefs = vfs.OpenDirectory((programs / "1/exefs").string());
    std::vector<FileSys::BootContent> content;
    for (auto& [id, romfs] : Loader::FindLooseSiblingPrograms(exefs, 0x0400453019AA8001ULL)) {
        content.push_back({id, FileSys::ContentRecordType::Program, std::move(romfs)});
    }
    for (auto& [id, romfs] : Loader::FindLooseAOC(exefs, 0x0400453019AA8001ULL)) {
        content.push_back({id, FileSys::ContentRecordType::Data, std::move(romfs)});
    }

    Core::System system;
    NoRomFSLoader loader;
    FileSys::ContentProviderUnion provider;
    for (std::size_t slot = 0; slot < std::size_t(FileSys::ContentProviderUnionSlot::Count); ++slot) {
        provider.SetSlot(FileSys::ContentProviderUnionSlot(slot), nullptr);
    }
    FileSys::RomFSFactory factory{loader, provider, system.GetFileSystemController()};
    factory.SetBootContent(std::move(content));
    const auto romfs = factory.OpenPatchedRomFSWithProgramIndex(
        0x0400453019AA8001ULL, 0, FileSys::ContentRecordType::Program);
    REQUIRE(romfs);
    const auto extracted = FileSys::ExtractRomFS(romfs);
    REQUIRE(extracted);
    CHECK(extracted->GetFile("data.bin"));
    CHECK(factory.OpenPatchedRomFSWithProgramIndex(0x0400453019AA8001ULL, 0,
                                                   FileSys::ContentRecordType::Data) == nullptr);
    CHECK(factory.OpenPatchedRomFSWithProgramIndex(0x0400453019AA8001ULL, 2,
                                                   FileSys::ContentRecordType::Program) == nullptr);
    // Add-on content is served as Data under the running program's platform byte.
    CHECK(factory.ListBootContent(FileSys::ContentRecordType::Data) ==
          std::vector<u64>{0x0400453019AA9001ULL});
    const auto addon = factory.Open(0x0400453019AA9001ULL, FileSys::StorageId::None,
                                    FileSys::ContentRecordType::Data);
    REQUIRE(addon);
    const auto addon_files = FileSys::ExtractRomFS(addon);
    REQUIRE(addon_files);
    CHECK(addon_files->GetFile("addon.bin"));
}

TEST_CASE("Loose program1 packages mount their own RomFS and serve the Switch 1 data as program 0",
          "[loose_directory]") {
    LooseTestDirectory t;
    const auto game = t.root / "Game";
    LooseTestDirectory::ExeFS(game / "base/exefs", "base");
    LooseTestDirectory::Put(game / "base/romfs/base.bin", "base");
    LooseTestDirectory::Put(game / "base/romfs/System/AddressTable", "nx");

    FileSys::RealVfsFilesystem vfs;
    const auto compose = [&vfs](const fs::path& exefs) {
        Loader::AppLoader_DeconstructedRomDirectory loader{
            vfs.OpenDirectory(exefs.string(), FileSys::OpenMode::Read)};
        FileSys::VirtualFile romfs;
        REQUIRE(loader.ReadRomFS(romfs) == Loader::ResultStatus::Success);
        const auto tree = FileSys::ExtractRomFS(romfs);
        REQUIRE(tree);
        return tree;
    };
    const auto program_zero = [&vfs](const fs::path& exefs) {
        const auto entries = Loader::FindLooseSiblingPrograms(
            vfs.OpenDirectory(exefs.string(), FileSys::OpenMode::Read), 0x040015100B514001ULL);
        REQUIRE(entries.size() == 1);
        CHECK(entries.front().first == 0x040015100B514000ULL);
        return entries.front().second;
    };

    for (const auto layout : {"updates/65536/program1", "upgrade/65536/program/program1"}) {
        DYNAMIC_SECTION(layout) {
            const auto program1 = game / layout;
            const auto version = game / (std::string_view{layout}.starts_with("updates")
                                             ? "updates/65536"
                                             : "upgrade/65536");
            // The native main differs in size from the legacy main of the same version.
            LooseTestDirectory::ExeFS(version / "exefs", "legacy");
            LooseTestDirectory::Put(version / "romfs/update.bin", "update");
            LooseTestDirectory::ExeFS(program1 / "exefs", "native edition");
            LooseTestDirectory::Put(program1 / "romfs/Empty", "");

            const auto tree = compose(program1 / "exefs");
            CHECK(tree->GetFile("Empty"));
            CHECK_FALSE(tree->GetFile("update.bin"));
            CHECK_FALSE(tree->GetFile("base.bin"));
            CHECK_FALSE(tree->GetSubdirectory("System"));

            const auto zero = program_zero(program1 / "exefs");
            REQUIRE(zero->GetFile("update.bin"));
            REQUIRE(zero->GetFile("base.bin"));
            CHECK(zero->GetSubdirectory("System"));
        }
    }
    SECTION("a wrapped program1 prefers a program/0 sibling") {
        const auto programs = game / "updates/65536/program";
        LooseTestDirectory::Put(game / "updates/65536/romfs/update.bin", "update");
        LooseTestDirectory::ExeFS(programs / "program1/exefs", "native edition");
        LooseTestDirectory::Put(programs / "program1/romfs/Empty", "");
        LooseTestDirectory::Put(programs / "0/romfs/zero.bin", "zero");

        const auto zero = program_zero(programs / "program1/exefs");
        CHECK(zero->GetFile("zero.bin"));
        CHECK_FALSE(zero->GetFile("update.bin"));
    }
    SECTION("a program1 without its own RomFS keeps the layered data") {
        const auto program1 = game / "updates/65536/program1";
        LooseTestDirectory::ExeFS(game / "updates/65536/exefs", "legacy");
        LooseTestDirectory::Put(game / "updates/65536/romfs/update.bin", "update");
        LooseTestDirectory::ExeFS(program1 / "exefs", "native edition");

        const auto tree = compose(program1 / "exefs");
        CHECK(tree->GetFile("update.bin"));
        CHECK(tree->GetFile("base.bin"));
    }
    SECTION("a program1 RomFS without a Switch 1 program beside it stays layered") {
        const auto program1 = game / "updates/65536/program1";
        LooseTestDirectory::Put(game / "updates/65536/romfs/update.bin", "update");
        LooseTestDirectory::ExeFS(program1 / "exefs", "native edition");
        LooseTestDirectory::Put(program1 / "romfs/own.bin", "own");

        const auto tree = compose(program1 / "exefs");
        CHECK(tree->GetFile("own.bin"));
        CHECK(tree->GetFile("update.bin"));
        CHECK(tree->GetFile("base.bin"));
    }
    SECTION("a program1 with nothing beside it keeps its layered RomFS") {
        fs::remove_all(game / "base");
        const auto program1 = game / "updates/65536/program1";
        LooseTestDirectory::ExeFS(program1 / "exefs", "native edition");
        LooseTestDirectory::Put(program1 / "romfs/own.bin", "own");

        CHECK(Loader::FindLooseSiblingPrograms(
                  vfs.OpenDirectory((program1 / "exefs").string(), FileSys::OpenMode::Read),
                  0x040015100B514001ULL)
                  .empty());
        CHECK(compose(program1 / "exefs")->GetFile("own.bin"));
    }
    SECTION("a program outside the version folder still skips a different build") {
        LooseTestDirectory::ExeFS(game / "updates/65536/exefs", "legacy");
        LooseTestDirectory::Put(game / "updates/65536/romfs/update.bin", "update");
        LooseTestDirectory::ExeFS(game / "program/1/exefs", "native edition");
        LooseTestDirectory::Put(game / "program/1/romfs/Empty", "");

        const auto tree = compose(game / "program/1/exefs");
        CHECK_FALSE(tree->GetFile("update.bin"));
        CHECK(tree->GetFile("base.bin"));
    }
}

TEST_CASE("ExecuteProgram restarts switch between the edition and its Switch 1 program",
          "[loose_directory]") {
    Service::AM::FrontendAppletParameters switch_params;
    CHECK_FALSE(switch_params.switched_program_index);
    switch_params.SetApplicationInitiatedProgramSwitch(1);
    CHECK(switch_params.launch_type == Service::AM::LaunchType::ApplicationInitiated);
    REQUIRE(switch_params.switched_program_index);
    CHECK(*switch_params.switched_program_index == 1);

    switch_params.SetApplicationInitiatedProgramSwitch(0);
    REQUIRE(switch_params.switched_program_index);
    CHECK(*switch_params.switched_program_index == 0);

    using Service::AM::ProgramSpecifyKind;
    constexpr u64 running_edition = 0x040015100B514001ULL;
    CHECK(Service::AM::ExecuteProgramIndex(ProgramSpecifyKind::RestartProgram, 0,
                                           running_edition) == 1);
    CHECK(Service::AM::ExecuteProgramIndex(ProgramSpecifyKind::RestartProgram, 0,
                                           0x040015100B514000ULL) == 0);
    CHECK(Service::AM::ExecuteProgramIndex(ProgramSpecifyKind::ExecuteProgram, 0,
                                           running_edition) == 0);
    CHECK(Service::AM::ExecuteProgramIndex(ProgramSpecifyKind::ExecuteProgram, 1,
                                           0x040015100B514000ULL) == 1);

    LooseTestDirectory t;
    const auto game = t.root / "Wonder";
    LooseTestDirectory::ExeFS(game / "base/exefs", "base");
    LooseTestDirectory::Put(game / "base/romfs/base.bin", "base");
    const auto version = game / "updates/327680";
    LooseTestDirectory::ExeFS(version / "exefs", "update");
    LooseTestDirectory::Put(version / "romfs/update.bin", "update");
    LooseTestDirectory::ExeFS(version / "program1/exefs", "edition");
    LooseTestDirectory::ExeFS(game / "updates/65536/program1/exefs", "older edition");

    FileSys::RealVfsFilesystem vfs;
    const auto open = [&vfs](const fs::path& path) {
        return vfs.OpenFile(path.string(), FileSys::OpenMode::Read);
    };
    const auto main_of = [&](const fs::path& main, std::size_t index) -> std::string {
        const auto found = Loader::FindLooseProgramMain(open(main), index);
        if (found == nullptr) {
            return {};
        }
        const auto bytes = found->ReadAllBytes();
        return {bytes.begin(), bytes.end()};
    };

    CHECK(main_of(version / "program1/exefs/main", 0) == "update");
    CHECK(main_of(version / "exefs/main", 1) == "edition");
    CHECK(main_of(game / "base/exefs/main", 1) == "edition");
    CHECK(main_of(version / "program1/exefs/main", 1) == "edition");
    CHECK(main_of(version / "exefs/main", 0) == "update");
    CHECK(main_of(version / "program1/exefs/main", 2).empty());

    SECTION("without an updated Switch 1 program the base one runs") {
        fs::remove_all(version / "exefs");
        CHECK(main_of(version / "program1/exefs/main", 0) == "base");
    }
    SECTION("falling back to the base program keeps newer update data out") {
        fs::remove_all(version / "exefs");
        bool base_romfs_only = false;
        const auto selected = Loader::FindLooseProgramMain(
            open(version / "program1/exefs/main"), 0, &base_romfs_only);
        REQUIRE(selected);
        CHECK(base_romfs_only);

        Loader::AppLoader_DeconstructedRomDirectory loader{selected, false, base_romfs_only};
        FileSys::VirtualFile romfs;
        REQUIRE(loader.ReadRomFS(romfs) == Loader::ResultStatus::Success);
        const auto tree = FileSys::ExtractRomFS(romfs);
        REQUIRE(tree);
        CHECK(tree->GetFile("base.bin"));
        CHECK_FALSE(tree->GetFile("update.bin"));
    }
    SECTION("returning to the base path after an edition switch keeps base-only data") {
        fs::remove_all(version / "exefs");
        const auto edition = Loader::FindLooseProgramMain(open(game / "base/exefs/main"), 1);
        REQUIRE(edition);
        const auto edition_bytes = edition->ReadAllBytes();
        CHECK(std::string{edition_bytes.begin(), edition_bytes.end()} == "edition");

        bool base_romfs_only = false;
        const auto base = Loader::FindLooseProgramMain(open(game / "base/exefs/main"), 0,
                                                       &base_romfs_only);
        REQUIRE(base);
        CHECK(base_romfs_only);
        Loader::AppLoader_DeconstructedRomDirectory loader{base, false, base_romfs_only};
        FileSys::VirtualFile romfs;
        REQUIRE(loader.ReadRomFS(romfs) == Loader::ResultStatus::Success);
        const auto tree = FileSys::ExtractRomFS(romfs);
        REQUIRE(tree);
        CHECK(tree->GetFile("base.bin"));
        CHECK_FALSE(tree->GetFile("update.bin"));
    }
    SECTION("a wrapped program1 prefers its program/0 sibling") {
        const auto programs = game / "upgrade/65536/program";
        LooseTestDirectory::ExeFS(programs / "program1/exefs", "wrapped edition");
        LooseTestDirectory::ExeFS(programs / "0/exefs", "zero");
        CHECK(main_of(programs / "program1/exefs/main", 0) == "zero");
        fs::remove_all(programs / "0");
        LooseTestDirectory::ExeFS(game / "upgrade/65536/exefs", "upgrade");
        CHECK(main_of(programs / "program1/exefs/main", 0) == "upgrade");
    }
    SECTION("a dump without a Switch 1 program has nothing to switch to") {
        fs::remove_all(version / "exefs");
        fs::remove_all(game / "base");
        CHECK(main_of(version / "program1/exefs/main", 0).empty());
        Core::System system;
        const auto loader = Loader::GetLoader(
            system, open(version / "program1/exefs/main"), 0, 0, std::size_t{0});
        CHECK(loader == nullptr);
    }
    SECTION("an edition under upgrade/ switches to the Switch 1 update under updates/") {
        fs::remove_all(game / "updates");
        const auto edition = game / "upgrade/327680/program1";
        LooseTestDirectory::ExeFS(edition / "exefs", "edition");
        LooseTestDirectory::ExeFS(game / "updates/65536/exefs", "older update");
        LooseTestDirectory::ExeFS(game / "updates/131072/exefs", "switch1 update");
        LooseTestDirectory::Put(game / "updates/131072/romfs/update.bin", "update");

        bool base_romfs_only = true;
        const auto selected =
            Loader::FindLooseProgramMain(open(edition / "exefs/main"), 0, &base_romfs_only);
        REQUIRE(selected);
        const auto bytes = selected->ReadAllBytes();
        CHECK(std::string{bytes.begin(), bytes.end()} == "switch1 update");
        CHECK_FALSE(base_romfs_only);

        CHECK(main_of(game / "base/exefs/main", 0) == "switch1 update");
        const auto entries = Loader::FindLooseSiblingPrograms(
            vfs.OpenDirectory((edition / "exefs").string(), FileSys::OpenMode::Read),
            0x040015100B514001ULL);
        REQUIRE(entries.size() == 1);
        CHECK(entries.front().second->GetFile("update.bin"));
        CHECK(entries.front().second->GetFile("base.bin"));
    }
    SECTION("numbered program folders resolve further program indices") {
        const auto programs = version / "program";
        LooseTestDirectory::ExeFS(programs / "0/exefs", "zero");
        LooseTestDirectory::ExeFS(programs / "2/exefs", "two");
        CHECK(main_of(programs / "2/exefs/main", 0) == "zero");
        CHECK(main_of(programs / "0/exefs/main", 2) == "two");
        CHECK(main_of(programs / "0/exefs/main", 3).empty());
    }
    SECTION("program index one searches wrapped program1 and upgrade aliases") {
        fs::remove_all(game / "updates");
        fs::remove_all(game / "upgrade");
        for (const auto layout : {"updates/65536/program/program1",
                                  "upgrade/65536/program1",
                                  "upgrade/65536/program/program1"}) {
            DYNAMIC_SECTION(layout) {
                fs::remove_all(game / "updates");
                fs::remove_all(game / "upgrade");
                const auto edition_dir = game / layout;
                LooseTestDirectory::ExeFS(edition_dir / "exefs", "wrapped edition");
                const auto edition =
                    Loader::FindLooseProgramMain(open(game / "base/exefs/main"), 1);
                REQUIRE(edition);
                const auto bytes = edition->ReadAllBytes();
                CHECK(std::string{bytes.begin(), bytes.end()} == "wrapped edition");
            }
        }
    }
}

// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <thread>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iterator>
#include <list>
#include <map>
#include <memory>
#include <optional>
#include <random>
#include <string>
#include <vector>

#include <fmt/format.h>
#include <openssl/evp.h>
#ifndef _WIN32
#include <unistd.h>
#endif

#include "common/cpu_features.h"
#include "common/fs/path_util.h"
#include "common/hex_util.h"
#include "common/scope_exit.h"
#include "common/settings.h"
#include "core/core.h"
#include "core/core_timing.h"
#include "core/file_sys/common_funcs.h"
#include "core/file_sys/content_archive.h"
#include "core/file_sys/control_metadata.h"
#include "core/file_sys/fssystem/fssystem_nca_header.h"
#include "core/file_sys/nca_metadata.h"
#include "core/file_sys/nup_container.h"
#include "core/file_sys/nup_writer.h"
#include "core/file_sys/nx_content.h"
#include "core/file_sys/patch_manager.h"
#include "core/file_sys/program_metadata.h"
#include "core/file_sys/registered_cache.h"
#include "core/file_sys/romfs.h"
#include "core/file_sys/submission_package.h"
#include "core/file_sys/vfs/vfs_real.h"
#include "core/file_sys/vfs/vfs_vector.h"
#include "core/hle/kernel/k_process.h"
#include "core/hle/kernel/k_readable_event.h"
#include "core/hle/kernel/k_scheduler.h"
#include "core/hle/kernel/k_thread.h"
#include "core/hle/kernel/kernel.h"
#include "core/hle/kernel/svc.h"
#include "core/hle/kernel/svc_results.h"
#include "core/hle/service/acc/acc.h"
#include "core/hle/service/am/am_results.h"
#include "core/hle/service/am/applet.h"
#include "core/hle/service/am/applet_manager.h"
#include "core/hle/service/am/event_observer.h"
#include "core/hle/service/am/process_creation.h"
#include "core/hle/service/am/service/application_accessor.h"
#include "core/hle/service/am/service/application_creator.h"
#include "core/hle/service/am/service/application_functions.h"
#include "core/hle/service/am/window_system.h"
#include "core/hle/service/aoc/addon_content_manager.h"
#include "core/hle/service/filesystem/filesystem.h"
#include "core/hle/service/filesystem/romfs_controller.h"
#include "core/hle/service/glue/arp.h"
#include "core/hle/service/glue/glue_manager.h"
#include "core/hle/service/hle_ipc.h"
#include "core/hle/service/ns/read_only_application_control_data_interface.h"
#include "common/stb.h"
#include "core/hle/service/os/process.h"
#include "core/hle/service/server_manager.h"
#include "core/launch_timestamp_cache.h"
#include "core/loader/deconstructed_rom_directory.h"
#include "core/loader/nca.h"
#include "core/loader/nup.h"
#include "core/loader/nx.h"
#include "core/memory.h"
#include "core/memory/cheat_engine.h"
#include "tests/core/system_test_context.h"
#ifdef QT_GUI_LIB
#include "qt_common/embedded_addon.h"
#endif

namespace {

namespace fs = std::filesystem;
using FileSys::NupContainer;

struct TempDir {
    fs::path path = fs::temp_directory_path() /
                    ("nup-test-" +
                     std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    TempDir() {
        fs::create_directories(path);
    }
    ~TempDir() {
        std::error_code ec;
        fs::remove_all(path, ec);
    }
};

void Put(const fs::path& p, std::string_view value) {
    fs::create_directories(p.parent_path());
    std::ofstream(p, std::ios::binary) << value;
}

std::string ReadAll(const fs::path& p) {
    std::ifstream in(p, std::ios::binary);
    return {std::istreambuf_iterator<char>(in), {}};
}

std::string Read(const FileSys::VirtualFile& f) {
    std::string out(f->GetSize(), '\0');
    f->Read(reinterpret_cast<u8*>(out.data()), out.size(), 0);
    return out;
}

// Enough of an NPDM for the packer: the program ID at ACI0 + 0x10.
std::string Npdm(u64 program_id) {
    std::string npdm(0x100, '\0');
    npdm.replace(0x80, 4, "ACI0");
    for (int i = 0; i < 8; ++i) {
        npdm[0x90 + i] = static_cast<char>(program_id >> (8 * i));
    }
    return npdm;
}

std::array<u8, 32> Sha256(std::string_view data) {
    std::array<u8, 32> out{};
    unsigned int length{};
    EVP_Digest(data.data(), data.size(), out.data(), &length, EVP_sha256(), nullptr);
    return out;
}

u64 Le(const std::string& buf, size_t at, size_t bytes) {
    u64 value = 0;
    for (size_t i = 0; i < bytes; ++i) {
        value |= static_cast<u64>(static_cast<u8>(buf[at + i])) << (8 * i);
    }
    return value;
}

struct RawFile {
    std::string name;
    u64 size;
    std::array<u8, 32> sha256;
    u64 extent_offset;
    u64 extent_size;
    u8 codec;
};

// Reads the file records straight from the TOC, which NupContainer does not expose.
std::vector<RawFile> RawFiles(const std::string& nup) {
    const u64 toc = Le(nup, 0x08, 8);
    const u64 packages = Le(nup, toc + 0x04, 4);
    const u64 dirs = Le(nup, toc + 0x08, 8);
    const u64 files = Le(nup, toc + 0x10, 8);
    const u64 pool = toc + Le(nup, toc + 0x18, 8);
    std::vector<RawFile> out;
    u64 pos = toc + 0x30 + packages * 0x40 + dirs * 0x18;
    for (u64 i = 0; i < files; ++i, pos += 0x50) {
        RawFile file{nup.substr(pool + Le(nup, pos, 4), Le(nup, pos + 4, 4)),
                     Le(nup, pos + 0x08, 8),
                     {},
                     Le(nup, pos + 0x10, 8),
                     Le(nup, pos + 0x18, 8),
                     static_cast<u8>(nup[pos + 0x40])};
        std::copy_n(nup.begin() + static_cast<std::ptrdiff_t>(pos + 0x20), 32,
                    file.sha256.begin());
        out.push_back(file);
    }
    return out;
}

// Every file under `dir` with its contents, keyed by its path relative to `dir`.
std::map<std::string, std::string> SourceTree(const fs::path& dir) {
    std::map<std::string, std::string> out;
    for (const auto& entry : fs::recursive_directory_iterator(dir)) {
        if (entry.is_regular_file() && entry.path().filename() != ".listing" &&
            entry.path().filename() != ".nupmeta") {
            out[fs::relative(entry.path(), dir).generic_string()] = ReadAll(entry.path());
        }
    }
    return out;
}

void PackedTree(const FileSys::VirtualDir& dir, const std::string& prefix,
                std::map<std::string, std::string>& out) {
    if (dir == nullptr) {
        return;
    }
    for (const auto& file : dir->GetFiles()) {
        out[prefix + file->GetName()] = Read(file);
    }
    for (const auto& sub : dir->GetSubdirectories()) {
        PackedTree(sub, prefix + sub->GetName() + "/", out);
    }
}

std::map<std::string, std::string> PackedTree(const FileSys::VirtualDir& dir) {
    std::map<std::string, std::string> out;
    PackedTree(dir, "", out);
    return out;
}

constexpr u64 TitleId = 0x0400ABCD00010000ULL;

void MakeDump(const fs::path& root) {
    Put(root / "Base/ExeFS/main", "base main");
    Put(root / "Base/ExeFS/main.npdm", Npdm(TitleId));
    Put(root / "Base/RomFS/shared.bin", std::string(5000, 's'));
    Put(root / "Base/RomFS/copy/shared.bin", std::string(5000, 's'));
    Put(root / "Base/RomFS/empty", "");
    Put(root / "Base/RomFS/.listing", "listing");
    Put(root / "Base/RomFS/System/Resource/ResourceSizeTable.Product.100.rsizetable", "rst");
    Put(root / "Base/RomFS/big.bin", std::string(64 * 1024, 'b'));
    Put(root / "Base/RomFS/random.bin", [] {
        std::string data(3000, '\0');
        u32 x = 12345;
        for (auto& c : data) {
            x = x * 1664525 + 1013904223;
            c = static_cast<char>(x >> 24);
        }
        return data;
    }());
    Put(root / "updates/65536/exefs/main", "update main");
    Put(root / "updates/65536/exefs/main.npdm", Npdm(TitleId));
    Put(root / "updates/65536/romfs/shared.bin", std::string(5000, 's'));
    Put(root / "updates/65536/romfs/System/Resource/ResourceSizeTable.Product.110.rsizetable",
        "rst");
    Put(root / "updates/65536/romfs/Zeta/a", "a");
    Put(root / "updates/65536/romfs/alpha", "alpha");
    Put(root / "updates/131072/exefs/main", "update 2 main");
    Put(root / "updates/131072/exefs/main.npdm", Npdm(TitleId));
    Put(root / "dlc/0400ABCD00011001/0/romfs/addon.bin", "addon data");
}

void SetLe(std::string& buf, size_t at, u64 value, size_t bytes) {
    for (size_t i = 0; i < bytes; ++i) {
        buf[at + i] = static_cast<char>(value >> (8 * i));
    }
}

// A structurally valid native NPDM, including the Switch 2 ACID signature area. The loader
// needs this distinction to select control/Acd_1 rather than the legacy control metadata.
std::string NativeNpdm(u64 program_id) {
    std::string npdm(0x500, '\0');
    npdm.replace(0, 4, "META");
    SetLe(npdm, 0x70, 0x80, 4); // ACI0 offset
    SetLe(npdm, 0x78, 0x100, 4); // ACID offset
    npdm.replace(0x80, 4, "ACI0");
    SetLe(npdm, 0x90, program_id, 8);
    SetLe(npdm, 0xA0, 0x40, 4); // FAH offset relative to ACI0
    npdm.replace(0x400, 4, "ACID");
    SetLe(npdm, 0x420, 0x340, 4); // FAC offset relative to ACID
    return npdm;
}

std::string BootNpdm(u64 program_id, bool switch2) {
    const u32 shift = switch2 ? 0x100 : 0;
    std::string npdm(0x480 + shift, '\0');
    npdm.replace(0, 4, "META");
    SetLe(npdm, 0x70, 0x400 + shift, 4);
    SetLe(npdm, 0x74, 0x40, 4);
    SetLe(npdm, 0x78, 0x100, 4);
    SetLe(npdm, 0x7C, 0x240 + shift, 4);
    npdm.replace(0x300 + shift, 4, "ACID");
    SetLe(npdm, 0x320 + shift, 0x240 + shift, 4);
    SetLe(npdm, 0x324 + shift, 0x2C, 4);
    npdm.replace(0x400 + shift, 4, "ACI0");
    SetLe(npdm, 0x410 + shift, program_id, 8);
    SetLe(npdm, 0x420 + shift, 0x40, 4);
    SetLe(npdm, 0x424 + shift, 0x1C, 4);
    SetLe(npdm, 0x430 + shift, 0x60, 4);
    return npdm;
}

std::string RunnableNso() {
    std::string nso(0x10C, '\0');
    nso.replace(0, 4, "NSO0");
    for (u32 segment = 0; segment < 3; ++segment) {
        SetLe(nso, 0x10 + segment * 0x10, 0x100 + segment * 4, 4);
        SetLe(nso, 0x14 + segment * 0x10, segment * 0x1000, 4);
        SetLe(nso, 0x18 + segment * 0x10, 4, 4);
    }
    SetLe(nso, 0x100, 0x14000000, 4);
    return nso;
}

std::string RunnableNpdm(u64 id, bool native, u32 stack = 0x4000) {
    auto npdm = BootNpdm(id, native);
    SetLe(npdm, 0xC, 7, 1);
    SetLe(npdm, 0xE, 44, 1);
    SetLe(npdm, 0x1C, stack, 4);
    const auto shift = native ? 0x100 : 0;
    SetLe(npdm, 0x43C + shift, 8, 4);
    SetLe(npdm, 0x460 + shift, 0x30043F7, 4);
    SetLe(npdm, 0x464 + shift, (64U << 16) | 0x7FFF, 4);
    return npdm;
}

class CountingNupFile final : public FileSys::VectorVfsFile {
public:
    using VectorVfsFile::VectorVfsFile;

    std::size_t Read(u8* out, std::size_t length, std::size_t offset) const override {
        ++reads;
        return VectorVfsFile::Read(out, length, offset);
    }

    mutable std::size_t reads{};
};

// Applies `patch` to a valid archive, fixes up the TOC hash and opens the result.
template <typename Patch>
Loader::ResultStatus StatusAfterPatch(std::string nup, Patch&& patch) {
    const u64 toc = Le(nup, 0x08, 8);
    patch(nup, toc);
    const auto hash = Sha256(std::string_view{nup}.substr(toc, Le(nup, 0x10, 8)));
    std::copy(hash.begin(), hash.end(), nup.begin() + 0x18);
    const auto data = std::vector<u8>(nup.begin(), nup.end());
    return NupContainer{std::make_shared<FileSys::VectorVfsFile>(data, "bad.nup")}.GetStatus();
}

}

namespace {

struct HandPackage {
    u64 title_id;
    u8 kind;
    u32 version;
    std::string exefs;
    std::string romfs;
    std::map<std::string, std::string> files;
};

std::string BuildHandNup(const std::vector<HandPackage>& packages) {
    struct Dir {
        std::string name;
        std::vector<std::size_t> dirs;
        std::vector<std::size_t> files;
    };
    std::vector<Dir> all(packages.size());
    std::vector<std::pair<std::string, std::string>> files;
    std::vector<std::map<std::string, std::size_t>> paths(packages.size());
    for (std::size_t p = 0; p < packages.size(); ++p) {
        for (const auto& [path, content] : packages[p].files) {
            std::size_t dir = p;
            std::string prefix;
            std::size_t start = 0;
            for (std::size_t slash; (slash = path.find('/', start)) != std::string::npos;
                 start = slash + 1) {
                const auto name = path.substr(start, slash - start);
                prefix += (prefix.empty() ? "" : "/") + name;
                auto& known = paths[p][prefix];
                if (known == 0) {
                    all.push_back({name, {}, {}});
                    known = all.size() - 1;
                    all[dir].dirs.push_back(known);
                }
                dir = known;
            }
            files.emplace_back(path.substr(start), content);
            all[dir].files.push_back(files.size() - 1);
        }
    }

    std::string pool;
    std::vector<std::pair<u32, u32>> dir_names(all.size()), file_names(files.size());
    for (std::size_t i = 0; i < all.size(); ++i) {
        dir_names[i] = {static_cast<u32>(pool.size()), static_cast<u32>(all[i].name.size())};
        pool += all[i].name;
    }
    for (std::size_t i = 0; i < files.size(); ++i) {
        file_names[i] = {static_cast<u32>(pool.size()), static_cast<u32>(files[i].first.size())};
        pool += files[i].first;
    }
    std::vector<u32> children;
    std::vector<std::pair<u32, u32>> ranges(all.size());
    for (std::size_t i = 0; i < all.size(); ++i) {
        ranges[i].first = static_cast<u32>(children.size());
        for (const auto dir : all[i].dirs) {
            children.push_back(static_cast<u32>(dir));
        }
        for (const auto file : all[i].files) {
            children.push_back(static_cast<u32>(all.size() + file));
        }
        ranges[i].second = static_cast<u32>(children.size()) - ranges[i].first;
    }

    const u64 records = 0x30 + packages.size() * 0x40 + all.size() * 0x18 + files.size() * 0x50;
    const u64 pool_offset = records + children.size() * 4;
    std::string toc(pool_offset + pool.size(), '\0');
    const u64 blob = (0x80 + toc.size() + 0xF) & ~u64{0xF};
    std::string data;
    std::vector<u64> extents;
    for (const auto& file : files) {
        extents.push_back(file.second.empty() ? 0 : blob + data.size());
        data += file.second;
        data.resize((data.size() + 0xF) & ~std::size_t{0xF}, '\0');
    }

    toc.replace(0, 4, "TOC\x01");
    SetLe(toc, 0x04, packages.size(), 4);
    SetLe(toc, 0x08, all.size(), 8);
    SetLe(toc, 0x10, files.size(), 8);
    SetLe(toc, 0x18, pool_offset, 8);
    SetLe(toc, 0x20, pool.size(), 8);
    for (std::size_t p = 0; p < packages.size(); ++p) {
        const auto pointer = [&](const std::string& path) -> u64 {
            const auto it = paths[p].find(path);
            return path.empty() || it == paths[p].end() ? 0xFFFFFFFF : it->second;
        };
        const u64 at = 0x30 + p * 0x40;
        SetLe(toc, at, packages[p].title_id, 8);
        SetLe(toc, at + 0x08, p, 4);
        SetLe(toc, at + 0x0C, pointer(packages[p].exefs), 4);
        SetLe(toc, at + 0x10, pointer(packages[p].romfs), 4);
        SetLe(toc, at + 0x14, packages[p].version, 4);
        toc[at + 0x18] = static_cast<char>(packages[p].kind);
    }
    for (std::size_t i = 0; i < all.size(); ++i) {
        const u64 at = 0x30 + packages.size() * 0x40 + i * 0x18;
        SetLe(toc, at, dir_names[i].first, 4);
        SetLe(toc, at + 4, dir_names[i].second, 4);
        SetLe(toc, at + 8, ranges[i].first, 4);
        SetLe(toc, at + 12, ranges[i].second, 4);
    }
    for (std::size_t i = 0; i < files.size(); ++i) {
        const u64 at = 0x30 + packages.size() * 0x40 + all.size() * 0x18 + i * 0x50;
        const auto& content = files[i].second;
        SetLe(toc, at, file_names[i].first, 4);
        SetLe(toc, at + 4, file_names[i].second, 4);
        SetLe(toc, at + 0x08, content.size(), 8);
        SetLe(toc, at + 0x10, extents[i], 8);
        SetLe(toc, at + 0x18, content.size(), 8);
        const auto hash = Sha256(content);
        std::copy(hash.begin(), hash.end(), toc.begin() + static_cast<std::ptrdiff_t>(at + 0x20));
    }
    for (std::size_t i = 0; i < children.size(); ++i) {
        SetLe(toc, records + i * 4, children[i], 4);
    }
    toc.replace(pool_offset, pool.size(), pool);

    std::string out(blob, '\0');
    out.replace(0, 4, "NUP\x01");
    SetLe(out, 0x04, 0x80, 2);
    SetLe(out, 0x08, 0x80, 8);
    SetLe(out, 0x10, toc.size(), 8);
    const auto toc_hash = Sha256(toc);
    std::copy(toc_hash.begin(), toc_hash.end(), out.begin() + 0x18);
    SetLe(out, 0x38, blob, 8);
    SetLe(out, 0x40, blob + data.size(), 8);
    SetLe(out, 0x48, packages.size(), 4);
    out.replace(0x80, toc.size(), toc);
    return out + data;
}

} // namespace

TEST_CASE("NUP packs base, updates and add-ons and reads back through NupContainer", "[nup]") {
    TempDir t;
    const auto root = t.path / "Game";
    MakeDump(root);
    const auto archive = t.path / "Game.nup";
    FileSys::Nup::PackOptions options{.raw_threshold = 16 * 1024};
    std::string error;
    REQUIRE(FileSys::Nup::PackDump(root, archive, options, {}, nullptr, &error) ==
            FileSys::Nup::PackResult::Success);
    INFO(error);
    REQUIRE_FALSE(fs::exists(archive.string() + ".part"));

    FileSys::RealVfsFilesystem real;
    NupContainer nup{real.OpenFile(archive.string(), FileSys::OpenMode::Read)};
    REQUIRE(nup.GetStatus() == Loader::ResultStatus::Success);
    REQUIRE(nup.VerifyIntegrity({}) == Loader::ResultStatus::Success);

    const auto& packages = nup.GetPackages();
    REQUIRE(packages.size() == 4);
    REQUIRE(packages[0].kind == NupContainer::PackageKind::Base);
    REQUIRE(packages[0].title_id == TitleId);
    REQUIRE(packages[0].version == 0);
    REQUIRE(packages[0].display_version == "1.0.0");
    REQUIRE(packages[0].npdm.size() == 0x100);
    REQUIRE(packages[1].kind == NupContainer::PackageKind::Update);
    REQUIRE(packages[1].version == 65536);
    REQUIRE(packages[1].display_version == "1.1.0");
    REQUIRE(packages[1].title_id == TitleId);
    REQUIRE_FALSE(packages[1].standalone_update);
    REQUIRE(packages[2].kind == NupContainer::PackageKind::Update);
    REQUIRE(packages[2].version == 131072);
    REQUIRE(packages[2].romfs_dir == 0xFFFFFFFF);
    REQUIRE(packages[3].kind == NupContainer::PackageKind::Addon);
    REQUIRE(packages[3].title_id == 0x0400ABCD00011001ULL);
    REQUIRE(packages[3].exefs_dir == 0xFFFFFFFF);
    REQUIRE(nup.FindBestUpdatePackage() == std::size_t{2});

    REQUIRE(PackedTree(nup.GetExeFSDir(0)) == SourceTree(root / "Base/ExeFS"));
    REQUIRE(PackedTree(nup.GetRomFSDir(0)) == SourceTree(root / "Base/RomFS"));
    REQUIRE(PackedTree(nup.GetExeFSDir(1)) == SourceTree(root / "updates/65536/exefs"));
    REQUIRE(PackedTree(nup.GetRomFSDir(1)) == SourceTree(root / "updates/65536/romfs"));
    REQUIRE(PackedTree(nup.GetExeFSDir(2)) == SourceTree(root / "updates/131072/exefs"));
    REQUIRE(PackedTree(nup.GetRomFSDir(3)) == SourceTree(root / "dlc/0400ABCD00011001/0/romfs"));
    REQUIRE_FALSE(nup.GetRomFSDir(0)->GetFile(".listing"));

    const auto bytes = ReadAll(archive);
    const auto files = RawFiles(bytes);
    std::map<std::string, std::vector<RawFile>> by_name;
    for (const auto& file : files) {
        by_name[file.name].push_back(file);
        if (file.size != 0) {
            REQUIRE(file.extent_offset % 16 == 0);
        }
    }
    const auto shared = by_name.at("shared.bin");
    REQUIRE(shared.size() == 3);
    for (const auto& file : shared) {
        REQUIRE(file.sha256 == Sha256(std::string(5000, 's')));
        REQUIRE(file.codec == 1);
        REQUIRE(file.extent_offset == shared[0].extent_offset);
        REQUIRE(file.extent_size == shared[0].extent_size);
    }
    const auto& empty = by_name.at("empty").at(0);
    REQUIRE(empty.size == 0);
    REQUIRE(empty.extent_offset == 0);
    REQUIRE(empty.extent_size == 0);
    REQUIRE(empty.codec == 0);
    REQUIRE(empty.sha256 == Sha256(""));
    // Highly compressible, but above the raw threshold.
    const auto& big = by_name.at("big.bin").at(0);
    REQUIRE(big.codec == 0);
    REQUIRE(big.extent_size == 64 * 1024);
    REQUIRE(big.sha256 == Sha256(std::string(64 * 1024, 'b')));
    // Incompressible, so stored raw.
    const auto& random = by_name.at("random.bin").at(0);
    REQUIRE(random.codec == 0);
    REQUIRE(random.extent_size == 3000);
    REQUIRE_FALSE(by_name.contains(".listing"));
}

TEST_CASE("NUP reads zstd members above the memory cache through a temporary file", "[nup]") {
    TempDir t;
    const auto root = t.path / "Game";
    MakeDump(root);
    std::string large(300 * 1024, '\0');
    u32 x = 7;
    for (auto& c : large) {
        x = x * 1664525 + 1013904223;
        c = static_cast<char>('a' + (x >> 28));
    }
    Put(root / "Base/RomFS/large.bin", large);
    const auto archive = t.path / "Game.nup";
    FileSys::Nup::PackOptions options{.raw_threshold = 1024 * 1024};
    REQUIRE(FileSys::Nup::PackDump(root, archive, options) == FileSys::Nup::PackResult::Success);
    for (const auto& file : RawFiles(ReadAll(archive))) {
        if (file.name == "large.bin") {
            REQUIRE(file.codec == 1);
        }
    }

    const auto spill_dir = t.path / "spill";
    FileSys::RealVfsFilesystem real;
    {
        // Members above 32 KiB do not fit the 64 KiB cache budget and are spilled to disk.
        NupContainer nup{real.OpenFile(archive.string(), FileSys::OpenMode::Read), 64 * 1024,
                         spill_dir};
        REQUIRE(nup.GetStatus() == Loader::ResultStatus::Success);
        const auto file = nup.GetRomFSDir(0)->GetFile("large.bin");
        REQUIRE(file != nullptr);
        REQUIRE(file->GetSize() == large.size());

        std::string chunk(4096, '\0');
        for (size_t offset = 0; offset < large.size(); offset += chunk.size()) {
            const size_t count =
                file->Read(reinterpret_cast<u8*>(chunk.data()), chunk.size(), offset);
            REQUIRE(count == std::min(chunk.size(), large.size() - offset));
            REQUIRE(chunk.compare(0, count, large, offset, count) == 0);
        }
        for (const size_t offset : {size_t{0}, size_t{123456}, size_t{77}, large.size() - 5}) {
            const size_t count = file->Read(reinterpret_cast<u8*>(chunk.data()), 100, offset);
            REQUIRE(count == std::min<size_t>(100, large.size() - offset));
            REQUIRE(chunk.compare(0, count, large, offset, count) == 0);
        }
        REQUIRE(file->Read(reinterpret_cast<u8*>(chunk.data()), 10, large.size()) == 0);

#ifdef _WIN32
        REQUIRE(std::distance(fs::directory_iterator(spill_dir), fs::directory_iterator{}) > 0);
#else
        REQUIRE(std::distance(fs::directory_iterator(spill_dir), fs::directory_iterator{}) == 0);
#ifdef __linux__
        std::size_t unlinked_bytes = 0;
        std::error_code ec;
        const auto prefix = fs::canonical(spill_dir, ec).string();
        for (const auto& fd : fs::directory_iterator("/proc/self/fd", ec)) {
            const auto target = fs::read_symlink(fd.path(), ec).string();
            if (target.starts_with(prefix) && target.ends_with(" (deleted)")) {
                const auto size = fs::file_size(fd.path(), ec);
                unlinked_bytes += ec ? 0 : static_cast<std::size_t>(size);
            }
        }
        REQUIRE(unlinked_bytes == large.size());
#endif
#endif
        REQUIRE(PackedTree(nup.GetRomFSDir(0)) == SourceTree(root / "Base/RomFS"));
        REQUIRE(nup.VerifyIntegrity({}) == Loader::ResultStatus::Success);
    }
    REQUIRE(std::distance(fs::directory_iterator(spill_dir), fs::directory_iterator{}) == 0);
}

TEST_CASE("NUP codec 3 packs 64 KiB blocks and reads them at any offset", "[nup]") {
    TempDir t;
    const auto root = t.path / "Game";
    MakeDump(root);
    std::string text;
    u32 x = 11;
    while (text.size() < 5 * 65536 + 1234) {
        x = x * 1664525 + 1013904223;
        text += std::string(1 + (x >> 29), static_cast<char>('a' + ((x >> 24) & 7)));
    }
    std::string noise(3 * 65536 + 77, '\0');
    for (auto& c : noise) {
        x = x * 1664525 + 1013904223;
        c = static_cast<char>(x >> 24);
    }
    std::string mixed = text.substr(0, 2 * 65536) + noise.substr(0, 65536) + text.substr(0, 1000);
    Put(root / "Base/RomFS/text.bin", text);
    Put(root / "Base/RomFS/noise.bin", noise);
    Put(root / "Base/RomFS/mixed.bin", mixed);
    Put(root / "Base/RomFS/tiny.bin", std::string(100, 'z'));
    const auto archive = t.path / "Game.nup";
    FileSys::Nup::PackOptions options{.chunked = true, .chunk_min_size = 0};
    REQUIRE(FileSys::Nup::PackDump(root, archive, options) == FileSys::Nup::PackResult::Success);
    std::map<std::string, int> codecs;
    for (const auto& file : RawFiles(ReadAll(archive))) {
        codecs[file.name] = file.codec;
    }
    REQUIRE(codecs["text.bin"] == 3);
    REQUIRE(codecs["mixed.bin"] == 3);
    REQUIRE(codecs["noise.bin"] == 0);

    FileSys::RealVfsFilesystem real;
    NupContainer nup{real.OpenFile(archive.string(), FileSys::OpenMode::Read)};
    REQUIRE(nup.GetStatus() == Loader::ResultStatus::Success);
    REQUIRE(PackedTree(nup.GetRomFSDir(0)) == SourceTree(root / "Base/RomFS"));
    REQUIRE(nup.VerifyIntegrity({}) == Loader::ResultStatus::Success);

    const auto member = nup.GetRomFSDir(0)->GetFile("text.bin");
    REQUIRE(member != nullptr);
    REQUIRE(member->IsReadable());
    REQUIRE_FALSE(member->IsWritable());
    REQUIRE_FALSE(member->Resize(10));
    REQUIRE(member->Write(reinterpret_cast<const u8*>("x"), 1, 0) == 0);
    REQUIRE(member->GetContainingDirectory() == nullptr);
    REQUIRE(member->GetName() == "text.bin");
    REQUIRE(member->GetSize() == text.size());

    std::mt19937 rng{5};
    for (const auto& [name, content] : {std::pair{"text.bin", text}, std::pair{"mixed.bin", mixed}}) {
        const auto file = nup.GetRomFSDir(0)->GetFile(name);
        REQUIRE(file != nullptr);
        for (int i = 0; i < 300; ++i) {
            const size_t offset = rng() % (content.size() + 10);
            const size_t length = 1 + rng() % 150000;
            std::string got(length, '\0');
            const size_t count = file->Read(reinterpret_cast<u8*>(got.data()), length, offset);
            const size_t expected =
                offset >= content.size() ? 0 : std::min(length, content.size() - offset);
            REQUIRE(count == expected);
            REQUIRE(got.compare(0, count, content, offset, count) == 0);
        }
    }
    REQUIRE(member->Rename("renamed.bin"));
    REQUIRE(member->GetName() == "renamed.bin");
}

std::string CompressibleText(size_t size, u32 seed) {
    std::string text;
    u32 x = seed;
    while (text.size() < size) {
        x = x * 1664525 + 1013904223;
        text += std::string(1 + (x >> 29), static_cast<char>('a' + ((x >> 24) & 7)));
    }
    return text;
}

struct BrokenArchive {
    fs::path path;
    std::string text;
    std::string bytes;
    RawFile member;
    u64 record{};
};

BrokenArchive ChunkedArchiveWithText(const fs::path& dir) {
    const auto root = dir / "Game";
    MakeDump(root);
    BrokenArchive result;
    result.text = CompressibleText(4 * 65536 + 321, 9);
    Put(root / "Base/RomFS/text.bin", result.text);
    result.path = dir / "Game.nup";
    REQUIRE(FileSys::Nup::PackDump(root, result.path, {.chunked = true, .chunk_min_size = 0}) ==
            FileSys::Nup::PackResult::Success);
    result.bytes = ReadAll(result.path);
    const auto files = RawFiles(result.bytes);
    const u64 toc = Le(result.bytes, 0x08, 8);
    const u64 packages = Le(result.bytes, toc + 0x04, 4);
    const u64 dirs = Le(result.bytes, toc + 0x08, 8);
    for (size_t i = 0; i < files.size(); ++i) {
        if (files[i].name == "text.bin") {
            result.member = files[i];
            result.record = toc + 0x30 + packages * 0x40 + dirs * 0x18 + i * 0x50;
        }
    }
    REQUIRE(result.member.codec == 3);
    return result;
}

void SealToc(std::string& bytes) {
    const auto toc = bytes.substr(Le(bytes, 0x08, 8), Le(bytes, 0x10, 8));
    const auto hash = Sha256(toc);
    std::copy(hash.begin(), hash.end(), bytes.begin() + 0x18);
}

FileSys::VirtualFile OpenBrokenText(const BrokenArchive& archive, const std::string& bytes,
                                    std::unique_ptr<NupContainer>& keep,
                                    FileSys::RealVfsFilesystem& real) {
    const auto broken = archive.path.parent_path() / "broken.nup";
    {
        std::ofstream out{broken, std::ios::binary | std::ios::trunc};
        out.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
    }
    keep = std::make_unique<NupContainer>(real.OpenFile(broken.string(), FileSys::OpenMode::Read));
    if (keep->GetStatus() != Loader::ResultStatus::Success) {
        return nullptr;
    }
    return keep->GetRomFSDir(0)->GetFile("text.bin");
}

TEST_CASE("NUP codec 3 reader refuses broken block tables without reading out of bounds",
          "[nup]") {
    TempDir t;
    auto archive = ChunkedArchiveWithText(t.path);
    const u64 table = archive.member.extent_offset;
    const auto read_all = [](const FileSys::VirtualFile& file, size_t offset, size_t length) {
        std::string got(length, '\0');
        got.resize(file->Read(reinterpret_cast<u8*>(got.data()), length, offset));
        return got;
    };

    FileSys::RealVfsFilesystem real;
    std::unique_ptr<NupContainer> keep;
    {
        const auto intact = OpenBrokenText(archive, archive.bytes, keep, real);
        REQUIRE(intact != nullptr);
        REQUIRE(read_all(intact, 0, archive.text.size() + 100) == archive.text);
        REQUIRE(read_all(intact, archive.text.size(), 10).empty());
        REQUIRE(read_all(intact, archive.text.size() + 5, 10).empty());
        REQUIRE(read_all(intact, 65536 - 3, 6) == archive.text.substr(65536 - 3, 6));
    }

    struct Case {
        const char* name;
        std::function<void(std::string&)> patch;
    };
    const std::vector<Case> cases{
        {"size near 2^64 wraps the block count",
         [&](std::string& b) { SetLe(b, archive.record + 0x08, 0xFFFFFFFFFFFF0002ULL, 8); }},
        {"size larger than the table can describe",
         [&](std::string& b) { SetLe(b, archive.record + 0x08, archive.text.size() * 4, 8); }},
        {"zero-sized block", [&](std::string& b) { SetLe(b, table, 0, 4); }},
        {"block larger than any zstd frame of 64 KiB",
         [&](std::string& b) { SetLe(b, table, 0x7FFFFFFF, 4); }},
        {"raw block of the wrong length",
         [&](std::string& b) { SetLe(b, table, 0x80000000u | 100, 4); }},
        {"zero-sized block behind intact ones, sum kept",
         [&](std::string& b) {
             SetLe(b, table + 12, 0, 4);
             SetLe(b, table + 16, Le(b, table + 16, 4) + Le(archive.bytes, table + 12, 4), 4);
         }},
        {"oversized block behind intact ones",
         [&](std::string& b) { SetLe(b, table + 12, 0x7FFFFFFF, 4); }},
        {"raw block of the wrong length behind intact ones",
         [&](std::string& b) { SetLe(b, table + 12, 0x80000000u | 100, 4); }},
        {"last block longer than the extent holds",
         [&](std::string& b) { SetLe(b, table + 16, Le(b, table + 16, 4) + 1, 4); }},
        {"table sum differs from the extent",
         [&](std::string& b) { SetLe(b, table, Le(b, table, 4) + 1, 4); }},
        {"extent shorter than its table",
         [&](std::string& b) { SetLe(b, archive.record + 0x18, 8, 8); }},
    };
    for (const auto& c : cases) {
        DYNAMIC_SECTION(c.name) {
            auto bytes = archive.bytes;
            c.patch(bytes);
            SealToc(bytes);
            const auto file = OpenBrokenText(archive, bytes, keep, real);
            if (file != nullptr) {
                REQUIRE(read_all(file, 0, 4096).empty());
                REQUIRE(read_all(file, 200000, 4096).empty());
                REQUIRE(read_all(file, 0, archive.text.size()).empty());
            }
        }
    }

    SECTION("damaged compressed block keeps the intact blocks readable") {
        auto bytes = archive.bytes;
        const u64 first = Le(bytes, table, 4);
        const u64 table_bytes = 5 * 4;
        const u64 second_block = table + table_bytes + first;
        for (u64 i = 0; i < 8; ++i) {
            bytes[second_block + i] = static_cast<char>(0xA5 + i);
        }
        const auto file = OpenBrokenText(archive, bytes, keep, real);
        REQUIRE(file != nullptr);
        REQUIRE(read_all(file, 0, 65536) == archive.text.substr(0, 65536));
        REQUIRE(read_all(file, 65536, 100).empty());
        REQUIRE(read_all(file, 0, archive.text.size()).size() == 65536);
        REQUIRE(keep->VerifyIntegrity({}) != Loader::ResultStatus::Success);
        REQUIRE(read_all(file, 2 * 65536, 100) == archive.text.substr(2 * 65536, 100));
    }

    SECTION("a block cut off at the end of the archive") {
        auto bytes = archive.bytes;
        bytes.resize(bytes.size() - 40);
        const auto file = OpenBrokenText(archive, bytes, keep, real);
        if (file != nullptr) {
            REQUIRE(read_all(file, 0, archive.text.size()).size() < archive.text.size());
        }
    }
}

TEST_CASE("NUP chunks an existing archive without changing its content", "[nup]") {
    TempDir t;
    const auto root = t.path / "Game";
    MakeDump(root);
    const std::string text = CompressibleText(3 * 65536 + 99, 3);
    std::string noise(2 * 65536 + 5, '\0');
    u32 x = 17;
    for (auto& c : noise) {
        x = x * 1664525 + 1013904223;
        c = static_cast<char>(x >> 24);
    }
    Put(root / "Base/RomFS/a.bin", text);
    Put(root / "Base/RomFS/copy.bin", text);
    Put(root / "Base/RomFS/noise.bin", noise);
    Put(root / "Base/RomFS/empty.bin", "");
    Put(root / "Base/RomFS/small.bin", CompressibleText(3000, 5));
    const auto archive = t.path / "Game.nup";
    REQUIRE(FileSys::Nup::PackDump(root, archive) == FileSys::Nup::PackResult::Success);

    const auto find = [](const std::vector<RawFile>& files, std::string_view name) {
        for (const auto& file : files) {
            if (file.name == name) {
                return file;
            }
        }
        FAIL("member missing: " << name);
        return RawFile{};
    };
    const auto check = [&](const fs::path& chunked) {
        FileSys::RealVfsFilesystem real;
        NupContainer nup{real.OpenFile(chunked.string(), FileSys::OpenMode::Read)};
        REQUIRE(nup.GetStatus() == Loader::ResultStatus::Success);
        REQUIRE(PackedTree(nup.GetRomFSDir(0)) == SourceTree(root / "Base/RomFS"));
        REQUIRE(nup.VerifyIntegrity({}) == Loader::ResultStatus::Success);
        REQUIRE(FileSys::Nup::ReadNupMetadata(chunked).has_value());
    };

    const auto everything = t.path / "everything.nup";
    REQUIRE(FileSys::Nup::ChunkNup(archive, everything, {.chunk_min_size = 0}) ==
            FileSys::Nup::PackResult::Success);
    REQUIRE(FileSys::Nup::ChunkNup(archive, everything, {.chunk_min_size = 0}) ==
            FileSys::Nup::PackResult::InvalidSource);
    check(everything);
    auto files = RawFiles(ReadAll(everything));
    REQUIRE(find(files, "a.bin").codec == 3);
    REQUIRE(find(files, "small.bin").codec == 3);
    REQUIRE(find(files, "noise.bin").codec == 0);
    REQUIRE(find(files, "empty.bin").size == 0);
    REQUIRE(find(files, "empty.bin").extent_size == 0);
    REQUIRE(find(files, "copy.bin").extent_offset == find(files, "a.bin").extent_offset);
    REQUIRE(find(files, "a.bin").extent_size < text.size() / 2);

    const auto mixed = t.path / "mixed.nup";
    REQUIRE(FileSys::Nup::ChunkNup(archive, mixed, {.chunk_min_size = 4000}) ==
            FileSys::Nup::PackResult::Success);
    check(mixed);
    files = RawFiles(ReadAll(mixed));
    REQUIRE(find(files, "small.bin").codec == 1);
    REQUIRE(find(files, "a.bin").codec == 3);
    REQUIRE(find(files, "noise.bin").codec == 0);

    const auto untouched = t.path / "untouched.nup";
    REQUIRE(FileSys::Nup::ChunkNup(archive, untouched, {.chunk_min_size = 1 << 20}) ==
            FileSys::Nup::PackResult::Success);
    check(untouched);
    for (const auto& file : RawFiles(ReadAll(untouched))) {
        REQUIRE(file.codec != 3);
    }
}

TEST_CASE("NUP rejects a TOC whose counts or offsets wrap", "[nup]") {
    TempDir t;
    const auto root = t.path / "Game";
    MakeDump(root);
    const auto archive = t.path / "Game.nup";
    REQUIRE(FileSys::Nup::PackDump(root, archive) == FileSys::Nup::PackResult::Success);
    const auto nup = ReadAll(archive);
    const auto no_patch = [](std::string&, u64) {};
    REQUIRE(StatusAfterPatch(nup, no_patch) == Loader::ResultStatus::Success);

    // 2^61 directories wrap dir_count * 0x18 back to the real record size.
    REQUIRE(StatusAfterPatch(nup, [](std::string& buf, u64 toc) {
                SetLe(buf, toc + 0x08, Le(buf, toc + 0x08, 8) + (1ULL << 61), 8);
            }) == Loader::ResultStatus::ErrorNUPBadFormat);

    const auto first_dir = [](const std::string& buf, u64 toc) {
        return toc + 0x30 + Le(buf, toc + 0x04, 4) * 0x40;
    };
    // first_child + child_count wraps to a small value.
    REQUIRE(StatusAfterPatch(nup, [&](std::string& buf, u64 toc) {
                SetLe(buf, first_dir(buf, toc) + 0x08, 0xFFFFFFFF, 4);
                SetLe(buf, first_dir(buf, toc) + 0x0C, 2, 4);
            }) == Loader::ResultStatus::ErrorNUPBadFormat);
}

TEST_CASE("NUP rejects a directory that contains its own ancestor", "[nup]") {
    TempDir t;
    const auto root = t.path / "Game";
    MakeDump(root);
    const auto archive = t.path / "Game.nup";
    REQUIRE(FileSys::Nup::PackDump(root, archive) == FileSys::Nup::PackResult::Success);

    // Give the base RomFS directory the same children as the package root, which lists it.
    REQUIRE(StatusAfterPatch(ReadAll(archive), [](std::string& buf, u64 toc) {
                const u64 dirs = toc + 0x30 + Le(buf, toc + 0x04, 4) * 0x40;
                const u64 root_dir = Le(buf, toc + 0x30 + 0x08, 4);
                const u64 romfs_dir = Le(buf, toc + 0x30 + 0x10, 4);
                const u64 root_record = dirs + root_dir * 0x18;
                const u64 romfs_record = dirs + romfs_dir * 0x18;
                SetLe(buf, romfs_record + 0x08, Le(buf, root_record + 0x08, 4), 4);
                SetLe(buf, romfs_record + 0x0C, Le(buf, root_record + 0x0C, 4), 4);
            }) == Loader::ResultStatus::ErrorNUPBadFormat);
}

TEST_CASE("NUP rejects a directory listed by more than one parent", "[nup]") {
    TempDir t;
    const auto root = t.path / "Game";
    MakeDump(root);
    const auto archive = t.path / "Game.nup";
    REQUIRE(FileSys::Nup::PackDump(root, archive) == FileSys::Nup::PackResult::Success);

    // Point the base ExeFS directory at the RomFS directory's children. No cycle, but a chain of
    // such shared directories would make BuildDirTree expand exponentially.
    REQUIRE(StatusAfterPatch(ReadAll(archive), [](std::string& buf, u64 toc) {
                const u64 dirs = toc + 0x30 + Le(buf, toc + 0x04, 4) * 0x40;
                const u64 exefs_dir = Le(buf, toc + 0x30 + 0x0C, 4);
                const u64 romfs_dir = Le(buf, toc + 0x30 + 0x10, 4);
                const u64 exefs_record = dirs + exefs_dir * 0x18;
                const u64 romfs_record = dirs + romfs_dir * 0x18;
                SetLe(buf, exefs_record + 0x08, Le(buf, romfs_record + 0x08, 4), 4);
                SetLe(buf, exefs_record + 0x0C, Le(buf, romfs_record + 0x0C, 4), 4);
            }) == Loader::ResultStatus::ErrorNUPBadFormat);
}

namespace {

u64 DirRecordNamed(const std::string& buf, u64 toc, std::string_view name) {
    const u64 dirs = toc + 0x30 + Le(buf, toc + 0x04, 4) * 0x40;
    const u64 pool = toc + Le(buf, toc + 0x18, 8);
    for (u64 i = 0; i < Le(buf, toc + 0x08, 8); ++i) {
        const u64 record = dirs + i * 0x18;
        if (buf.substr(pool + Le(buf, record, 4), Le(buf, record + 0x04, 4)) == name) {
            return record;
        }
    }
    FAIL("no directory named " << name);
    return 0;
}

}

TEST_CASE("NUP rejects nested directories that share children", "[nup]") {
    TempDir t;
    const auto root = t.path / "Game";
    MakeDump(root);
    const auto archive = t.path / "Game.nup";
    REQUIRE(FileSys::Nup::PackDump(root, archive) == FileSys::Nup::PackResult::Success);

    REQUIRE(StatusAfterPatch(ReadAll(archive), [](std::string& buf, u64 toc) {
                const u64 copy = DirRecordNamed(buf, toc, "copy");
                const u64 system = DirRecordNamed(buf, toc, "System");
                SetLe(buf, copy + 0x08, Le(buf, system + 0x08, 4), 4);
                SetLe(buf, copy + 0x0C, Le(buf, system + 0x0C, 4), 4);
            }) == Loader::ResultStatus::ErrorNUPBadFormat);
}

TEST_CASE("NUP accepts unreachable directories that share children", "[nup]") {
    TempDir t;
    const auto root = t.path / "Game";
    MakeDump(root);
    const auto archive = t.path / "Game.nup";
    REQUIRE(FileSys::Nup::PackDump(root, archive) == FileSys::Nup::PackResult::Success);

    REQUIRE(StatusAfterPatch(ReadAll(archive), [](std::string& buf, u64 toc) {
                const u64 dirs = toc + 0x30 + Le(buf, toc + 0x04, 4) * 0x40;
                const u64 root_dir = Le(buf, toc + 0x30 + 0x08, 4);
                const u64 exefs_dir = Le(buf, toc + 0x30 + 0x0C, 4);
                const u64 romfs_dir = Le(buf, toc + 0x30 + 0x10, 4);
                const u64 root_record = dirs + root_dir * 0x18;
                const u64 romfs_record = dirs + romfs_dir * 0x18;
                SetLe(buf, toc + 0x30 + 0x08, exefs_dir, 4);
                SetLe(buf, root_record + 0x08, Le(buf, romfs_record + 0x08, 4), 4);
                SetLe(buf, root_record + 0x0C, Le(buf, romfs_record + 0x0C, 4), 4);
            }) == Loader::ResultStatus::Success);
}

TEST_CASE("NUP marks updates standalone when the dump has no base", "[nup]") {
    TempDir t;
    const auto root = t.path / "Game";
    Put(root / "updates/65536/exefs/main", "main");
    Put(root / "updates/65536/exefs/main.npdm", Npdm(TitleId));
    Put(root / "updates/65536/romfs/file", "rom");
    const auto archive = t.path / "Game.nup";
    REQUIRE(FileSys::Nup::PackDump(root, archive) == FileSys::Nup::PackResult::Success);

    FileSys::RealVfsFilesystem real;
    NupContainer nup{real.OpenFile(archive.string(), FileSys::OpenMode::Read)};
    REQUIRE(nup.GetStatus() == Loader::ResultStatus::Success);
    REQUIRE(nup.GetPackages().size() == 1);
    REQUIRE(nup.GetPackages()[0].kind == NupContainer::PackageKind::Update);
    REQUIRE(nup.GetPackages()[0].standalone_update);
    Loader::AppLoader_NUP loader{real.OpenFile(archive.string(), FileSys::OpenMode::Read)};
    const auto embedded = loader.ReadEmbeddedPatches();
    REQUIRE(embedded.size() == 1);
    REQUIRE(embedded[0].type == FileSys::PatchType::Update);
    REQUIRE(embedded[0].numeric_version == 65536);
    REQUIRE(nup.GetPackages()[0].title_id == TitleId);
    REQUIRE(Read(nup.GetRomFSDir(0)->GetFile("file")) == "rom");
}

TEST_CASE("NUP packs a bare exefs/romfs dump as one base", "[nup]") {
    TempDir t;
    const auto root = t.path / "Game";
    Put(root / "ExeFS/main", "main");
    Put(root / "ExeFS/main.npdm", Npdm(TitleId));
    Put(root / "RomFS/file", "rom");
    Put(root / "notes.txt", "extra");
    const auto archive = t.path / "Game.nup";
    REQUIRE(FileSys::Nup::PackDump(root, archive) == FileSys::Nup::PackResult::Success);

    FileSys::RealVfsFilesystem real;
    NupContainer nup{real.OpenFile(archive.string(), FileSys::OpenMode::Read)};
    REQUIRE(nup.GetStatus() == Loader::ResultStatus::Success);
    REQUIRE(nup.GetPackages().size() == 1);
    REQUIRE(nup.GetPackages()[0].kind == NupContainer::PackageKind::Base);
    REQUIRE_FALSE(nup.GetPackages()[0].standalone_update);
    REQUIRE(Read(nup.GetExeFSDir(0)->GetFile("main")) == "main");
    REQUIRE(Read(nup.GetRomFSDir(0)->GetFile("file")) == "rom");
    const auto files = RawFiles(ReadAll(archive));
    REQUIRE(std::ranges::count(files, std::string{"notes.txt"}, &RawFile::name) == 1);
}

TEST_CASE("NUP low storage resumes and deletes the packed sources", "[nup]") {
    TempDir t;
    const auto root = t.path / "Game";
    MakeDump(root);
    const auto copy = t.path / "copy" / "Game";
    fs::create_directories(copy);
    fs::copy(root, copy, fs::copy_options::recursive);
    const auto archive = t.path / "Game.nup";

    std::atomic_bool cancel = false;
    bool cancelled = false;
    FileSys::Nup::PackOptions options{.delete_sources = true, .chunk_bytes = 1};
    auto result = FileSys::Nup::PackDump(
        root, archive, options,
        [&](const auto& p) {
            if (p.files_done >= 4 && !cancelled) {
                cancel = true;
                cancelled = true;
            }
        },
        &cancel);
    REQUIRE(result == FileSys::Nup::PackResult::Cancelled);
    REQUIRE(FileSys::Nup::HasResumableJournal(archive));
    REQUIRE_FALSE(fs::exists(root / "Base/ExeFS/main"));
    REQUIRE_FALSE(fs::exists(root / "Base/ExeFS/main.npdm"));

    cancel = false;
    std::string error;
    REQUIRE(FileSys::Nup::PackDump(root, archive, options, {}, &cancel, &error) ==
            FileSys::Nup::PackResult::Success);
    INFO(error);
    REQUIRE_FALSE(fs::exists(archive.string() + ".journal"));
    REQUIRE_FALSE(fs::exists(archive.string() + ".part"));
    REQUIRE_FALSE(fs::exists(root / "Base/ExeFS"));
    REQUIRE_FALSE(fs::exists(root / "updates"));
    REQUIRE_FALSE(fs::exists(root / "dlc"));
    // The listing is not packed, so it is left behind with the folders holding it.
    REQUIRE(ReadAll(root / "Base/RomFS/.listing") == "listing");
    REQUIRE_FALSE(fs::exists(root / "Base/RomFS/shared.bin"));

    FileSys::RealVfsFilesystem real;
    NupContainer nup{real.OpenFile(archive.string(), FileSys::OpenMode::Read)};
    REQUIRE(nup.GetStatus() == Loader::ResultStatus::Success);
    REQUIRE(nup.VerifyIntegrity({}) == Loader::ResultStatus::Success);
    REQUIRE(nup.GetPackages().size() == 4);
    const auto npdm = Npdm(TitleId);
    REQUIRE(nup.GetPackages()[0].npdm == std::vector<u8>(npdm.begin(), npdm.end()));
    REQUIRE(PackedTree(nup.GetRomFSDir(0)) == SourceTree(copy / "Base/RomFS"));
    REQUIRE(PackedTree(nup.GetRomFSDir(1)) == SourceTree(copy / "updates/65536/romfs"));

    // The resumed archive matches one packed in a single pass.
    const auto again = t.path / "again.nup";
    REQUIRE(FileSys::Nup::PackDump(copy, again) == FileSys::Nup::PackResult::Success);
    REQUIRE(ReadAll(archive) == ReadAll(again));
}

TEST_CASE("NUP rejects overwrite and a dump without NPDM", "[nup]") {
    TempDir t;
    const auto root = t.path / "Game";
    Put(root / "exefs/main", "main");
    Put(root / "romfs/a", "rom");
    const auto archive = t.path / "out.nup";
    Put(archive, "existing");
    REQUIRE(FileSys::Nup::PackDump(root, archive) == FileSys::Nup::PackResult::IoError);
    REQUIRE(ReadAll(archive) == "existing");
    fs::remove(archive);
    REQUIRE(FileSys::Nup::PackDump(root, archive) == FileSys::Nup::PackResult::InvalidSource);
    REQUIRE_FALSE(fs::exists(archive.string() + ".part"));
}

// Archives are meant to be byte-identical on every platform. A change to this hash means
// packing a dump no longer reproduces archives made by earlier builds (for example after a zstd
// update), so make it deliberately.
TEST_CASE("NUP output is reproducible", "[nup]") {
    TempDir t;
    const auto root = t.path / "Game";
    MakeDump(root);
    // Large and compressible, so it covers what used to be zstd's multithreaded path.
    Put(root / "Base/RomFS/large.bin", [] {
        std::string data(20 * 1024 * 1024, '\0');
        u32 x = 1;
        for (auto& c : data) {
            x = x * 1664525 + 1013904223;
            c = static_cast<char>('a' + (x >> 28));
        }
        return data;
    }());
    const auto archive = t.path / "Game.nup";
    REQUIRE(FileSys::Nup::PackDump(root, archive) == FileSys::Nup::PackResult::Success);

    std::string hex;
    for (const u8 b : Sha256(ReadAll(archive))) {
        hex += fmt::format("{:02x}", b);
    }
    // The mixed-case Base/RomFS directory supplies base version 1.0.0 on every platform.
    REQUIRE(hex == "718231e0974ca04c7be7bd6ed4334015b777c6e5f1ed51de23f899f81ee004ab");
}

TEST_CASE("NUP writes metadata overrides to the base and the newest update", "[nup]") {
    TempDir t;
    const auto root = t.path / "Game";
    MakeDump(root);
    const auto probed = FileSys::Nup::ProbeMetadata(root);
    REQUIRE(probed.title_name.empty());
    REQUIRE(probed.icon.empty());
    // The version comes from the RomFS resource size table of the newest update that has one.
    REQUIRE(probed.display_version == "1.1.0");
    REQUIRE(probed.version_source == "update 65536");

    FileSys::Nup::PackOptions options;
    options.metadata.title_name = "Custom Name";
    options.metadata.icon = {0xFF, 0xD8, 0xFF, 0xD9};
    options.metadata.display_version = "9.8.7";
    const auto archive = t.path / "Game.nup";
    REQUIRE(FileSys::Nup::PackDump(root, archive, options) == FileSys::Nup::PackResult::Success);

    FileSys::RealVfsFilesystem real;
    NupContainer nup{real.OpenFile(archive.string(), FileSys::OpenMode::Read)};
    REQUIRE(nup.GetStatus() == Loader::ResultStatus::Success);
    const auto& packages = nup.GetPackages();
    REQUIRE(packages.size() == 4);
    REQUIRE(packages[0].title_name == "Custom Name");
    REQUIRE(packages[0].icon == options.metadata.icon);
    REQUIRE(packages[0].display_version == "9.8.7");
    REQUIRE(packages[2].version == 131072);
    REQUIRE(packages[2].display_version == "9.8.7");
    REQUIRE(packages[1].display_version == "1.1.0");
}

TEST_CASE("NUP probes the version from the game data list tag", "[nup]") {
    TempDir t;
    const auto root = t.path / "Game";
    Put(root / "base/exefs/main", "main");
    Put(root / "base/exefs/main.npdm", Npdm(TitleId));
    Put(root / "base/romfs/GameData/GameDataList.Product.100.byml.zs", "x");
    Put(root / "base/romfs/System/Resource/ResourceSizeTable.Product.rsizetable.zs", "x");
    Put(root / "updates/458752/exefs/main", "main");
    Put(root / "updates/458752/exefs/main.npdm", Npdm(TitleId));
    Put(root / "updates/458752/romfs/GameData/GameDataList.Product.320.byml.zs", "x");
    Put(root / "updates/458752/romfs/GameData/GameDataList.Product.320.revision.txt", "1");

    auto probed = FileSys::Nup::ProbeMetadata(root);
    REQUIRE(probed.display_version == "3.2.0");
    REQUIRE(probed.version_source == "update 458752");

    fs::remove_all(root / "updates");
    probed = FileSys::Nup::ProbeMetadata(root);
    REQUIRE(probed.display_version == "1.0.0");
    REQUIRE(probed.version_source == "base");
}

TEST_CASE("NUP exposes only the newest DLC RomFS for the running application", "[nup]") {
    TempDir t;
    const auto root = t.path / "Game";
    MakeDump(root);
    Put(root / "dlc/0400ABCD00011001/65536/romfs/addon.bin", "new addon");
    Put(root / "dlc/0400ABCD00011002/0/romfs/second.bin", "second addon");
    Put(root / "dlc/0400ABCD00021001/0/romfs/foreign.bin", "other game");
    const auto archive = t.path / "Game.nup";
    REQUIRE(FileSys::Nup::PackDump(root, archive, {}, {}, nullptr, nullptr) ==
            FileSys::Nup::PackResult::Success);
    FileSys::RealVfsFilesystem real;
    std::vector<std::pair<u64, FileSys::VirtualDir>> addons;
    {
        NupContainer nup{real.OpenFile(archive.string(), FileSys::OpenMode::Read)};
        REQUIRE(nup.GetStatus() == Loader::ResultStatus::Success);
        const auto indices = nup.FindAddonPackages(TitleId);
        REQUIRE(indices.size() == 2);
        REQUIRE(nup.GetPackages()[indices[0]].title_id == TitleId + 0x1001);
        REQUIRE(nup.GetPackages()[indices[0]].version == 65536);
        REQUIRE(nup.FindAddonPackages(0x0400ABCD00030000ULL).empty());
        addons = nup.GetAddonRomFS(TitleId);
        REQUIRE(nup.GetAddonRomFS(0x0400ABCD00030000ULL).empty());
    }
    // Published RomFS files must retain their backing container after loader teardown.
    REQUIRE(addons.size() == 2);
    REQUIRE(addons[0].first == TitleId + 0x1001);
    REQUIRE(Read(addons[0].second->GetFile("addon.bin")) == "new addon");
    REQUIRE(addons[1].first == TitleId + 0x1002);
    REQUIRE(Read(addons[1].second->GetFile("second.bin")) == "second addon");
}

TEST_CASE("NUP packs add-ons from nested dump layouts and their newest patch", "[nup]") {
    TempDir t;
    const auto root = t.path / "Game";
    MakeDump(root);
    fs::remove_all(root / "dlc");
    Put(root / "dlc/0400ABCD00011001/0/base/program/0/romfs/a.bin", "base program");
    Put(root / "dlc/0400ABCD00011002/0/Base/RomFS/b.bin", "base");
    Put(root / "dlc/0400ABCD00011003/0/program/0/romfs/c.bin", "program");
    Put(root / "dlc/0400ABCD00011003/0/updates/1/program/0/romfs/c.bin", "low patch");
    // The newest patch replaces the add-on's base; a patch without content does not count.
    Put(root / "dlc/0400ABCD00011004/65536/base/program/0/romfs/d.bin", "unpatched");
    Put(root / "dlc/0400ABCD00011004/65536/updates/65536/program/0/romfs/d.bin", "patch 1");
    Put(root / "dlc/0400ABCD00011004/65536/updates/131072/program/0/romfs/d.bin", "patch 2");
    Put(root / "dlc/0400ABCD00011004/65536/updates/196608/program/0/meta/x.cnmt", "no content");
    Put(root / "dlc/0400ABCD00011004/65536/updates/notes/program/0/romfs/d.bin", "not a patch");
    Put(root / "dlc/0400ABCD00011005/0/meta/x.cnmt", "no content");
    Put(root / "dlc/0400ABCD00011006/unversioned/romfs/e.bin", "unversioned");
    Put(root / "dlc/0400ABCD00011007", "a file, not a title folder");
    const auto archive = t.path / "Game.nup";
    REQUIRE(FileSys::Nup::PackDump(root, archive) == FileSys::Nup::PackResult::Success);
    FileSys::RealVfsFilesystem real;
    NupContainer nup{real.OpenFile(archive.string(), FileSys::OpenMode::Read)};
    REQUIRE(nup.GetStatus() == Loader::ResultStatus::Success);
    const auto indices = nup.FindAddonPackages(TitleId);
    REQUIRE(indices.size() == 5);
    const auto addon = [&](std::size_t i) { return PackedTree(nup.GetRomFSDir(indices[i])); };
    using Tree = std::map<std::string, std::string>;
    REQUIRE(addon(0) == Tree{{"a.bin", "base program"}});
    REQUIRE(addon(1) == Tree{{"b.bin", "base"}});
    REQUIRE(addon(2) == Tree{{"c.bin", "low patch"}});
    REQUIRE(addon(3) == Tree{{"d.bin", "patch 2"}});
    REQUIRE(nup.GetPackages()[indices[3]].title_id == TitleId + 0x1004);
    REQUIRE(nup.GetPackages()[indices[3]].version == 65536);
    REQUIRE(addon(4) == Tree{{"e.bin", "unversioned"}});
    REQUIRE(nup.GetPackages()[indices[4]].version == 0);
}

TEST_CASE("NUP preserves edition control metadata and legacy DLC ownership", "[nup]") {
    TempDir t;
    const auto root = t.path / "Game";
    MakeDump(root);
    fs::rename(root / "dlc/0400ABCD00011001", root / "dlc/0100ABCD00011001");
    FileSys::NACP control;
    control.raw.save_data_owner_id = 0x0100ABCD00010000ULL;
    control.raw.dlc_base_title_id = 0x0100ABCD00011000ULL;
    control.raw.initial_program_index = 1;
    control.raw.accessible_program_index_flags = 3;
    const auto bytes = control.GetRawBytes();
    Put(root / "Base/control.nacp",
        std::string_view{reinterpret_cast<const char*>(bytes.data()), bytes.size()});
    const auto archive = t.path / "Game.nup";
    FileSys::Nup::PackOptions options;
    options.metadata.title_name = "Native Edition Override";
    options.metadata.display_version = "9.8.7";
    REQUIRE(FileSys::Nup::PackDump(root, archive, options) == FileSys::Nup::PackResult::Success);
    FileSys::RealVfsFilesystem real;
    Loader::AppLoader_NUP loader{real.OpenFile(archive.string(), FileSys::OpenMode::Read)};
    FileSys::NACP restored;
    REQUIRE(loader.ReadControlData(restored) == Loader::ResultStatus::Success);
    REQUIRE(restored.GetRawBytes() == bytes);
    std::string title, version;
    REQUIRE(loader.ReadTitle(title) == Loader::ResultStatus::Success);
    REQUIRE(title == "Native Edition Override");
    REQUIRE(loader.ReadDisplayVersion(version) == Loader::ResultStatus::Success);
    REQUIRE(version == "9.8.7");
    const auto embedded = loader.ReadEmbeddedPatches();
    REQUIRE(std::count_if(embedded.begin(), embedded.end(), [](const auto& patch) {
                return patch.type == FileSys::PatchType::DLC &&
                       patch.title_id == 0x0100ABCD00011001ULL;
            }) == 1);
    REQUIRE(restored.GetDLCBaseTitleId() == 0x0100ABCD00011000ULL);
    REQUIRE(restored.GetTitleId() == 0x0100ABCD00010000ULL);
    NupContainer nup{real.OpenFile(archive.string(), FileSys::OpenMode::Read)};
    const auto addons = nup.GetAddonRomFS(0x0100ABCD00010000ULL);
    REQUIRE(addons.size() == 1);
    REQUIRE(addons[0].first == 0x0100ABCD00011001ULL);
    REQUIRE(Read(addons[0].second->GetFile("addon.bin")) == "addon data");
    // Without the legacy DLC base, the 0100 add-on still belongs to the 0400 edition program.
    const auto edition_addons = nup.GetAddonRomFS(TitleId);
    REQUIRE(edition_addons.size() == 1);
    REQUIRE(edition_addons[0].first == TitleId + 0x1001);
    REQUIRE(StatusAfterPatch(ReadAll(archive), [](std::string& bytes_, u64 toc) {
                const u64 meta = Le(bytes_, toc + 0x30 + 0x20, 8);
                REQUIRE(Le(bytes_, meta, 2) == 1); // The first TLV is the NPDM.
                SetLe(bytes_, meta, 2, 2); // A short NPDM cannot be accepted as a raw NACP.
            }) == Loader::ResultStatus::ErrorNUPBadFormat);
}

TEST_CASE("NUP titles a Switch 1 subprogram from its update control metadata", "[nup]") {
    constexpr u64 Switch1 = 0x0100ABCD00010001ULL;
    TempDir t;
    const auto root = t.path / "Game";
    const auto put_title = [](const fs::path& path, std::string_view name) {
        FileSys::NACP control;
        std::copy(name.begin(), name.end(),
                  control.raw.language_entries.language_entries[0].application_name.begin());
        const auto bytes = control.GetRawBytes();
        Put(path, std::string_view{reinterpret_cast<const char*>(bytes.data()), bytes.size()});
    };
    Put(root / "base/exefs/main", "base main");
    Put(root / "base/exefs/main.npdm", Npdm(Switch1));
    Put(root / "base/romfs/base.bin", "base data");
    put_title(root / "base/control/control.nacp", "Base title");
    Put(root / "updates/65536/exefs/main", "update main");
    Put(root / "updates/65536/exefs/main.npdm", Npdm(Switch1));
    Put(root / "updates/65536/romfs/update.bin", "update data");
    put_title(root / "updates/65536/control/control.nacp", "Update title");
    const auto archive = t.path / "Game.nup";
    REQUIRE(FileSys::Nup::PackDump(root, archive) == FileSys::Nup::PackResult::Success);
    FileSys::RealVfsFilesystem real;
    Loader::AppLoader_NUP loader{real.OpenFile(archive.string(), FileSys::OpenMode::Read)};
    std::string title;
    REQUIRE(loader.ReadTitle(title) == Loader::ResultStatus::Success);
    CHECK(title == "Update title");
}

TEST_CASE("NUP packs the preferred edition program with its family DLC", "[nup]") {
    TempDir t;
    const auto root = t.path / "Game";
    MakeDump(root); // A legacy base and updates must not override the edition program.
    constexpr u64 legacy_id = 0x0100ABCD00010000ULL;
    constexpr u64 native_id = TitleId + 1;
    const auto programs = root / "upgrade/65536/program";
    Put(programs / "0/exefs/main", "legacy program 0");
    Put(programs / "0/exefs/main.npdm", Npdm(legacy_id));
    Put(programs / "0/romfs/legacy.bin", "legacy data");
    Put(programs / "1/exefs/main", "native program 1");
    Put(programs / "1/exefs/main.npdm", NativeNpdm(native_id));
    Put(programs / "1/romfs/Empty", "");
    fs::rename(root / "dlc/0400ABCD00011001", root / "dlc/0100ABCD00011001");

    FileSys::NACP legacy;
    const std::string legacy_name = "Legacy game";
    std::copy(legacy_name.begin(), legacy_name.end(),
              legacy.raw.language_entries.language_entries[0].application_name.begin());
    const auto legacy_bytes = legacy.GetRawBytes();
    Put(programs / "1/control/control.nacp",
        std::string_view{reinterpret_cast<const char*>(legacy_bytes.data()), legacy_bytes.size()});
    FileSys::NACP edition;
    const std::string name = "Native edition";
    std::copy(name.begin(), name.end(),
              edition.raw.language_entries.language_entries[0].application_name.begin());
    const std::string version = "2.3.4";
    std::copy(version.begin(), version.end(), edition.raw.version_string.begin());
    edition.raw.save_data_owner_id = legacy_id;
    edition.raw.dlc_base_title_id = legacy_id + 0x1000;
    edition.raw.program_index = 1;
    edition.raw.initial_program_index = 1;
    edition.raw.acd_index = 1;
    edition.raw.apparent_platform = FileSys::ApparentPlatform::Ounce;
    const auto edition_bytes = edition.GetRawBytes();
    Put(programs / "1/control/Acd_1/control.nacp",
        std::string_view{reinterpret_cast<const char*>(edition_bytes.data()), edition_bytes.size()});

    REQUIRE(FileSys::Nup::IsLooseDump(root));
    REQUIRE(FileSys::Nup::DumpRootFromMain(programs / "1/exefs/main") == root);
    REQUIRE(FileSys::Nup::DumpRootFromMain(programs / "1/exefs") == root);
    REQUIRE(FileSys::Nup::DumpRootFromMain(programs / "0/exefs/main") == root);
    const auto metadata = FileSys::Nup::ProbeMetadata(root);
    REQUIRE(metadata.title_name == name);
    REQUIRE(metadata.display_version == version);
    REQUIRE(metadata.version_source == "program 1");

    const auto archive = t.path / "Edition.nup";
    REQUIRE(FileSys::Nup::PackDump(root, archive) == FileSys::Nup::PackResult::Success);
    FileSys::RealVfsFilesystem real;
    NupContainer nup{real.OpenFile(archive.string(), FileSys::OpenMode::Read)};
    REQUIRE(nup.GetStatus() == Loader::ResultStatus::Success);
    REQUIRE(nup.VerifyIntegrity({}) == Loader::ResultStatus::Success);
    REQUIRE(nup.GetPackages().size() == 3);
    REQUIRE(nup.GetPackages()[0].kind == NupContainer::PackageKind::Base);
    REQUIRE(nup.GetPackages()[0].title_id == native_id);
    REQUIRE(nup.FindBasePackage() == std::size_t{0});
    REQUIRE_FALSE(nup.FindBestUpdatePackage());
    REQUIRE(Read(nup.GetExeFSDir(0)->GetFile("main")) == "native program 1");
    REQUIRE(PackedTree(nup.GetRomFSDir(0)) == SourceTree(programs / "1/romfs"));
    // Program 0 rides along as a further base package under its program-index title ID, not
    // the legacy ID of its NPDM.
    REQUIRE(nup.GetPackages()[1].kind == NupContainer::PackageKind::Base);
    REQUIRE(nup.GetPackages()[1].title_id == TitleId);
    const auto siblings = nup.GetSiblingProgramRomFS();
    REQUIRE(siblings.size() == 1);
    REQUIRE(siblings[0].first == TitleId);
    REQUIRE(Read(siblings[0].second->GetFile("legacy.bin")) == "legacy data");
    REQUIRE(nup.GetPackages()[2].kind == NupContainer::PackageKind::Addon);
    REQUIRE(nup.GetPackages()[2].title_id == legacy_id + 0x1001);
    REQUIRE(Read(nup.GetRomFSDir(2)->GetFile("addon.bin")) == "addon data");
    Loader::AppLoader_NUP loader{real.OpenFile(archive.string(), FileSys::OpenMode::Read)};
    FileSys::NACP restored;
    REQUIRE(loader.ReadControlData(restored) == Loader::ResultStatus::Success);
    REQUIRE(restored.GetRawBytes() == edition_bytes);
}

TEST_CASE("NUP writer boots consolidated program1 and retains the Switch 1 update ExeFS",
          "[nup]") {
    constexpr u64 Switch1 = 0x010015100B514000ULL;
    constexpr u64 Edition = 0x040015100B514001ULL;
    constexpr std::string_view LegacyName = "Wonder (Switch 1)";
    constexpr std::string_view EditionName = "Super Mario Bros. Wonder - Nintendo Switch 2 Edition";
    TempDir t;
    const auto root = t.path / "Wonder";
    const auto put_title = [](const fs::path& path, std::string_view name) {
        FileSys::NACP control;
        std::copy(name.begin(), name.end(),
                  control.raw.language_entries.language_entries[0].application_name.begin());
        const auto bytes = control.GetRawBytes();
        Put(path, std::string_view{reinterpret_cast<const char*>(bytes.data()), bytes.size()});
    };
    Put(root / "base/exefs/main", "Switch 1 base main");
    Put(root / "base/exefs/main.npdm", Npdm(Switch1));
    Put(root / "base/romfs/base.bin", "base data");
    put_title(root / "base/control/control.nacp", LegacyName);

    fs::path update = root / "updates/327680";
    fs::path prefix = "program1";
    SECTION("direct update") {}
    SECTION("direct upgrade") {
        update = root / "upgrade/327680";
    }
    SECTION("wrapped upgrade") {
        update = root / "upgrade/327680";
        prefix = "program/program1";
    }
    Put(update / "exefs/main", "Switch 1 update main");
    Put(update / "exefs/main.npdm", NativeNpdm(Switch1));
    Put(update / "romfs/update.bin", "Switch 1 update data");
    put_title(update / "control/control.nacp", "Legacy update");
    Put(update / prefix / "exefs/main", "Switch 2 edition main");
    Put(update / prefix / "exefs/main.npdm", NativeNpdm(Edition));
    Put(update / prefix / "romfs/System/RegionLangMask.txt", "edition romfs");
    put_title(update / prefix / "control/Acd_1/control.nacp", EditionName);

    const auto probed = FileSys::Nup::ProbeMetadata(root);
    CHECK(probed.title_name == EditionName);

    const auto archive = t.path / "Wonder.nup";
    REQUIRE(FileSys::Nup::PackDump(root, archive) == FileSys::Nup::PackResult::Success);
    FileSys::RealVfsFilesystem real;
    NupContainer nup{real.OpenFile(archive.string(), FileSys::OpenMode::Read)};
    REQUIRE(nup.GetStatus() == Loader::ResultStatus::Success);
    const auto base = nup.FindBasePackage();
    const auto selected_update = nup.FindEnabledUpdatePackage();
    REQUIRE(base);
    REQUIRE(selected_update);
    CHECK(nup.GetPackages()[*base].title_id == Switch1);
    CHECK(nup.GetPackages()[*selected_update].title_id == Edition);

    const auto edition = Loader::SelectNupBootProgram(nup, std::nullopt);
    REQUIRE(edition.exefs);
    CHECK(Read(edition.exefs->GetFile("main")) == "Switch 2 edition main");
    REQUIRE(edition.edition_romfs);
    CHECK(edition.edition_romfs->GetFileRelative("System/RegionLangMask.txt"));
    REQUIRE(nup.GetLegacyExeFSDir(*selected_update));
    CHECK(Read(nup.GetLegacyExeFSDir(*selected_update)->GetFile("main")) ==
          "Switch 1 update main");

    const auto switch1 = Loader::SelectNupBootProgram(nup, 0);
    REQUIRE(switch1.exefs);
    CHECK(Read(switch1.exefs->GetFile("main")) == "Switch 1 update main");
    CHECK(switch1.switch1_program);
    CHECK_FALSE(switch1.base_romfs_only);
    CHECK(switch1.edition_romfs == nullptr);
    Loader::AppLoader_NUP edition_loader{real.OpenFile(archive.string(), FileSys::OpenMode::Read)};
    u64 program_id{};
    REQUIRE(edition_loader.ReadProgramId(program_id) == Loader::ResultStatus::Success);
    CHECK(program_id == Edition);
    std::string title;
    REQUIRE(edition_loader.ReadTitle(title) == Loader::ResultStatus::Success);
    CHECK(title == EditionName);

    Loader::AppLoader_NUP loader{real.OpenFile(archive.string(), FileSys::OpenMode::Read), 0};
    REQUIRE(loader.ReadProgramId(program_id) == Loader::ResultStatus::Success);
    CHECK(program_id == Switch1);
    FileSys::NACP legacy_control;
    REQUIRE(loader.ReadControlData(legacy_control) == Loader::ResultStatus::Success);
    CHECK(legacy_control.GetApplicationName() == "Legacy update");
    REQUIRE(loader.ReadTitle(title) == Loader::ResultStatus::Success);
    CHECK(title == "Legacy update");
    REQUIRE_FALSE(nup.GetPackages()[*base].nacp.empty());
    const FileSys::NACP base_control{
        std::make_shared<FileSys::VectorVfsFile>(nup.GetPackages()[*base].nacp, "control.nacp")};
    CHECK(base_control.GetApplicationName() == LegacyName);
    FileSys::VirtualFile romfs;
    REQUIRE(loader.ReadRomFS(romfs) == Loader::ResultStatus::Success);
    const auto tree = FileSys::ExtractRomFS(romfs);
    REQUIRE(tree);
    CHECK(tree->GetFile("base.bin"));
    CHECK(tree->GetFile("update.bin"));
    CHECK_FALSE(tree->GetFileRelative("System/RegionLangMask.txt"));
}

TEST_CASE("A wrapped upgrade keeps its executable and layered data beside a separate legacy update",
          "[nup][edition-parity]") {
    TempDir t;
    constexpr u64 edition = TitleId + 1;
    const auto legacy = FileSys::WithPlatformOf(TitleId, 0x0100000000000000ULL);
    const auto root = t.path / "Game";
    Put(root / "base/exefs/main", "base");
    Put(root / "base/exefs/main.npdm", BootNpdm(legacy, false));
    Put(root / "base/romfs/base", "base");
    const auto upgrade = root / "upgrade/65536/program/program1";
    Put(upgrade / "exefs/main", "native");
    Put(upgrade / "exefs/main.npdm", BootNpdm(edition, true));
    Put(upgrade / "romfs/shared", "native");
    std::string version;
    SECTION("equal version numbers") {
        version = "65536";
    }
    SECTION("a newer legacy update") {
        version = "131072";
    }
    const auto update = root / "updates" / version;
    Put(update / "exefs/main", "legacy");
    Put(update / "exefs/main.npdm", BootNpdm(legacy, false));
    Put(update / "romfs/shared", "legacy");
    Put(update / "romfs/update", "update");

    const auto archive = t.path / "Parity.nup";
    REQUIRE(FileSys::Nup::PackDump(root, archive) == FileSys::Nup::PackResult::Success);
    FileSys::RealVfsFilesystem real;
    auto file = real.OpenFile(archive.string(), FileSys::OpenMode::Read);
    for (auto index : {std::optional<std::size_t>{}, std::optional<std::size_t>{0}}) {
        Loader::AppLoader_NUP loader{file, index};
        u64 id{};
        REQUIRE(loader.ReadProgramId(id) == Loader::ResultStatus::Success);
        CHECK(id == (index ? legacy : edition));
        FileSys::VirtualFile image;
        REQUIRE(loader.ReadRomFS(image) == Loader::ResultStatus::Success);
        const auto dir = FileSys::ExtractRomFS(image);
        REQUIRE(dir);
        CHECK(dir->GetFile("base"));
        CHECK(dir->GetFile("update"));
        REQUIRE(dir->GetFile("shared"));
        CHECK(Read(dir->GetFile("shared")) == (index ? "legacy" : "native"));
    }
    const auto extracted = t.path / "unpacked";
    REQUIRE(FileSys::Nup::ExtractNup(archive, extracted) == FileSys::Nup::PackResult::Success);
    CHECK(fs::exists(extracted / "upgrade/65536/program/program1/exefs/main"));
    CHECK(fs::exists(extracted / "updates" / version / "exefs/main"));
}

TEST_CASE("NUP falls back from incomplete edition programs", "[nup]") {
    TempDir t;
    const auto root = t.path / "Game";
    MakeDump(root);
    const auto programs = root / "upgrade/65536/program";
    Put(programs / "1/exefs/main", "incomplete native program"); // Missing NPDM.
    Put(programs / "0/exefs/main", "fallback program 0");
    Put(programs / "0/exefs/main.npdm", Npdm(TitleId));
    Put(programs / "0/romfs/GameData/GameDataList.Product.340.byml.zs", "x");
    bool expect_program_zero = true;
    SECTION("program 0 remains usable") {}
    SECTION("legacy layouts remain available when both variants are incomplete") {
        fs::remove(programs / "0/exefs/main.npdm");
        expect_program_zero = false;
    }
    REQUIRE(FileSys::Nup::IsLooseDump(root));
    const auto archive = t.path / "Fallback.nup";
    REQUIRE(FileSys::Nup::PackDump(root, archive) == FileSys::Nup::PackResult::Success);
    FileSys::RealVfsFilesystem real;
    NupContainer nup{real.OpenFile(archive.string(), FileSys::OpenMode::Read)};
    REQUIRE(nup.GetStatus() == Loader::ResultStatus::Success);
    if (expect_program_zero) {
        REQUIRE(nup.GetPackages().size() == 2);
        REQUIRE(Read(nup.GetExeFSDir(0)->GetFile("main")) == "fallback program 0");
        const auto metadata = FileSys::Nup::ProbeMetadata(root);
        REQUIRE(metadata.display_version == "3.4.0");
        REQUIRE(metadata.version_source == "program 0");
    } else {
        REQUIRE(nup.GetPackages().size() == 4);
        const auto update = nup.FindBestUpdatePackage();
        REQUIRE(update);
        REQUIRE(Read(nup.GetExeFSDir(*update)->GetFile("main")) == "update 2 main");
        REQUIRE(FileSys::Nup::DumpRootFromMain(root / "Base/ExeFS/main") == root);
    }
}

TEST_CASE("NUP writer does not promote an incomplete consolidated program1 ExeFS", "[nup]") {
    constexpr u64 Switch1 = 0x010015100B514000ULL;
    TempDir t;
    const auto root = t.path / "Wonder";
    Put(root / "base/exefs/main", "Switch 1 base main");
    Put(root / "base/exefs/main.npdm", Npdm(Switch1));
    Put(root / "base/romfs/base.bin", "base data");

    const auto update = root / "updates/327680";
    Put(update / "exefs/main", "Switch 1 update main");
    Put(update / "exefs/main.npdm", NativeNpdm(Switch1));
    Put(update / "romfs/update.bin", "Switch 1 update data");
    Put(update / "program1/exefs/main", "incomplete edition main");
    Put(update / "program1/romfs/System/RegionLangMask.txt", "orphan edition romfs");

    const auto archive = t.path / "Wonder-incomplete.nup";
    REQUIRE(FileSys::Nup::PackDump(root, archive) == FileSys::Nup::PackResult::Success);
    FileSys::RealVfsFilesystem real;
    NupContainer nup{real.OpenFile(archive.string(), FileSys::OpenMode::Read)};
    REQUIRE(nup.GetStatus() == Loader::ResultStatus::Success);
    const auto update_index = nup.FindEnabledUpdatePackage();
    REQUIRE(update_index);
    CHECK(nup.GetPackages()[*update_index].title_id == Switch1);
    REQUIRE(nup.GetExeFSDir(*update_index));
    CHECK(Read(nup.GetExeFSDir(*update_index)->GetFile("main")) == "Switch 1 update main");
    CHECK(nup.GetEditionRomFSDir(*update_index) == nullptr);
    CHECK(nup.GetLegacyExeFSDir(*update_index) == nullptr);
}

TEST_CASE("NUP boots program1 from a standalone legacy update", "[nup][nup-program1]") {
    TempDir t;
    constexpr u64 legacy_id = 0x0100ABCD00010000ULL;
    constexpr u64 edition_id = TitleId + 1;
    const auto root = t.path / "Game";
    const auto update = root / "updates/65536";
    const auto program = update / "program1";
    Put(update / "exefs/main", "legacy executable");
    Put(update / "exefs/main.npdm", Npdm(legacy_id));
    Put(update / "romfs/shared", "legacy data");
    Put(update / "romfs/legacy", "legacy-only data");
    Put(program / "romfs/shared", "edition data");

    bool boot_edition = true;
    SECTION("Matching native program") {
        Put(program / "exefs/main", "edition executable");
        Put(program / "exefs/main.npdm", NativeNpdm(edition_id));
    }
    SECTION("Missing executable") {
        boot_edition = false;
        Put(program / "exefs/main.npdm", NativeNpdm(edition_id));
    }
    SECTION("Unrelated title") {
        boot_edition = false;
        Put(program / "exefs/main", "other executable");
        Put(program / "exefs/main.npdm", NativeNpdm(edition_id + 0x2000));
    }
    SECTION("Non-native metadata") {
        boot_edition = false;
        Put(program / "exefs/main", "other executable");
        auto npdm = NativeNpdm(edition_id);
        npdm.replace(0x300, 4, "ACID");
        Put(program / "exefs/main.npdm", npdm);
    }

    FileSys::NACP control;
    control.raw.dlc_base_title_id = legacy_id + 0x1000;
    const auto bytes = control.GetRawBytes();
    Put(program / "control/Acd_1/control.nacp",
        std::string_view{reinterpret_cast<const char*>(bytes.data()), bytes.size()});
    Put(root / "dlc/0100ABCD00011001/0/romfs/addon", "addon data");

    const auto archive = t.path / "Game.nup";
    REQUIRE(FileSys::Nup::PackDump(root, archive) == FileSys::Nup::PackResult::Success);
    FileSys::RealVfsFilesystem real;
    const auto file = real.OpenFile(archive.string(), FileSys::OpenMode::Read);
    NupContainer nup{file};
    REQUIRE_FALSE(nup.FindBasePackage());
    REQUIRE(nup.FindBestUpdatePackage() == std::size_t{0});
    REQUIRE(nup.GetPackages()[0].title_id == legacy_id);

    Loader::AppLoader_NUP loader{file};
    u64 program_id{};
    REQUIRE(loader.ReadProgramId(program_id) == Loader::ResultStatus::Success);
    REQUIRE(program_id == (boot_edition ? edition_id : legacy_id));
    if (boot_edition) {
        FileSys::ProgramMetadata metadata;
        REQUIRE(loader.ReadProgramMetadata(metadata) == Loader::ResultStatus::Success);
        REQUIRE(metadata.IsSwitch2());
        REQUIRE(metadata.GetTitleID() == edition_id);
        FileSys::NACP restored;
        REQUIRE(loader.ReadControlData(restored) == Loader::ResultStatus::Success);
        REQUIRE(restored.GetDLCBaseTitleId() == legacy_id + 0x1000);
        Loader::AppLoader_NUP legacy_loader{file, 0};
        REQUIRE(legacy_loader.ReadProgramId(program_id) == Loader::ResultStatus::Success);
        CHECK(program_id == legacy_id);
        FileSys::VirtualFile legacy_romfs;
        REQUIRE(legacy_loader.ReadRomFS(legacy_romfs) == Loader::ResultStatus::Success);
        REQUIRE(Read(FileSys::ExtractRomFS(legacy_romfs)->GetFile("shared")) == "legacy data");
    }

    FileSys::VirtualFile romfs;
    REQUIRE(loader.ReadRomFS(romfs) == Loader::ResultStatus::Success);
    const auto image = FileSys::ExtractRomFS(romfs);
    REQUIRE(image);
    REQUIRE(Read(image->GetFile("legacy")) == "legacy-only data");
    REQUIRE(Read(image->GetFile("shared")) == (boot_edition ? "edition data" : "legacy data"));
    const auto patches = loader.ReadEmbeddedPatches();
    REQUIRE(std::ranges::any_of(patches, [](const auto& patch) {
        return patch.type == FileSys::PatchType::DLC && patch.title_id == legacy_id + 0x1001;
    }));
    REQUIRE(std::ranges::any_of(patches, [](const auto& patch) {
        return patch.type == FileSys::PatchType::Edition && patch.title_id == edition_id;
    }) == boot_edition);
}

TEST_CASE("NUP UI metadata belongs to each container and never invents a base update", "[nup]") {
    TempDir t;
    FileSys::RealVfsFilesystem real;
    const auto root = t.path / "Game";
    MakeDump(root);
    const auto full = t.path / "full.nup";
    REQUIRE(FileSys::Nup::PackDump(root, full, {}, {}, nullptr, nullptr) ==
            FileSys::Nup::PackResult::Success);
    Loader::AppLoader_NUP full_loader{real.OpenFile(full.string(), FileSys::OpenMode::Read)};
    const auto raw = ReadAll(full);
    auto counted =
        std::make_shared<CountingNupFile>(std::vector<u8>(raw.begin(), raw.end()), "counted.nup");
    Loader::AppLoader_NUP counted_loader{counted};
    counted->reads = 0;
    const auto counted_patches = counted_loader.ReadEmbeddedPatches();
    REQUIRE(counted->reads == 0);
    const auto patches = full_loader.ReadEmbeddedPatches();
    REQUIRE(counted_patches.size() == patches.size());
    REQUIRE(std::count_if(patches.begin(), patches.end(), [](const auto& patch) {
                return patch.type == FileSys::PatchType::Update &&
                       patch.numeric_version == 131072 &&
                       patch.source == FileSys::PatchSource::Embedded;
            }) == 1);
    fs::remove_all(root / "updates");
    fs::remove_all(root / "dlc");
    const auto base = t.path / "base.nup";
    REQUIRE(FileSys::Nup::PackDump(root, base, {}, {}, nullptr, nullptr) ==
            FileSys::Nup::PackResult::Success);
    Loader::AppLoader_NUP base_loader{real.OpenFile(base.string(), FileSys::OpenMode::Read)};
    REQUIRE(base_loader.ReadEmbeddedPatches().empty());
    REQUIRE(full_loader.ReadEmbeddedPatches().size() == patches.size());
}

TEST_CASE("NUP DLC metadata ignores an unusable newest package", "[nup]") {
    TempDir t;
    const auto root = t.path / "Game";
    MakeDump(root);
    Put(root / "dlc/0400ABCD00011001/65536/romfs/new.bin", "new");
    const auto archive = t.path / "Game.nup";
    REQUIRE(FileSys::Nup::PackDump(root, archive) == FileSys::Nup::PackResult::Success);
    auto raw = ReadAll(archive);
    const auto toc = Le(raw, 0x08, 8);
    for (u64 i = 0; i < Le(raw, toc + 4, 4); ++i) {
        const auto record = toc + 0x30 + i * 0x40;
        if (Le(raw, record, 8) == TitleId + 0x1001 && Le(raw, record + 0x14, 4) == 65536) {
            SetLe(raw, record + 0x10, 0xFFFFFFFF, 4);
        }
    }
    const auto hash = Sha256(std::string_view{raw}.substr(toc, Le(raw, 0x10, 8)));
    std::copy(hash.begin(), hash.end(), raw.begin() + 0x18);
    NupContainer nup{std::make_shared<FileSys::VectorVfsFile>(
        std::vector<u8>(raw.begin(), raw.end()), "metadata.nup")};
    REQUIRE(nup.GetStatus() == Loader::ResultStatus::Success);
    const auto selected = nup.FindAddonPackages(TitleId);
    REQUIRE(selected.size() == 1);
    REQUIRE(nup.GetPackages()[selected[0]].version == 0);
}

TEST_CASE("NUP embedded patch merging deduplicates DLC identities", "[nup]") {
    Core::System system;
    FileSys::ContentProviderUnion provider{};
    FileSys::PatchManager pm{TitleId, system.GetFileSystemController(), provider};
    const FileSys::Patch addon{.enabled = true,
                               .name = "DLC",
                               .version = "1",
                               .type = FileSys::PatchType::DLC,
                               .program_id = TitleId,
                               .title_id = TitleId + 0x1001,
                               .source = FileSys::PatchSource::Embedded};
    const FileSys::Patch update{.enabled = true,
                                .name = "Update",
                                .version = "2.0.0",
                                .type = FileSys::PatchType::Update,
                                .program_id = TitleId,
                                .title_id = TitleId,
                                .source = FileSys::PatchSource::Embedded,
                                .numeric_version = 131072};
    const auto patches = pm.GetPatches(nullptr, {addon, addon, update, update});
    REQUIRE(std::count_if(patches.begin(), patches.end(), [](const auto& patch) {
                return patch.type == FileSys::PatchType::Update;
            }) == 1);
    const auto dlc = std::find_if(patches.begin(), patches.end(), [](const auto& patch) {
        return patch.type == FileSys::PatchType::DLC;
    });
    REQUIRE(dlc != patches.end());
    REQUIRE(dlc->version == "1");
    REQUIRE(dlc->enabled);
    REQUIRE(dlc->source == FileSys::PatchSource::Embedded);
}

TEST_CASE("NUP metadata merges installed and embedded content without duplicate IDs", "[nup]") {
    std::vector<FileSys::Patch> patches;
    std::vector<FileSys::ContentProviderEntry> installed{
        {.title_id = TitleId + 0x1001, .type = FileSys::ContentRecordType::Data}};
    REQUIRE_FALSE(FileSys::PatchManager::AppendEmbeddedPatches(patches, installed, {}));
    REQUIRE(installed.size() == 1);
    const FileSys::Patch addon{.enabled = true,
                               .name = "DLC",
                               .version = "1",
                               .type = FileSys::PatchType::DLC,
                               .program_id = TitleId,
                               .title_id = TitleId + 0x1001,
                               .source = FileSys::PatchSource::Embedded};
    REQUIRE(FileSys::PatchManager::AppendEmbeddedPatches(patches, installed, {addon}));
    REQUIRE(installed.size() == 1);
    REQUIRE(installed[0].title_id == addon.title_id);
    const FileSys::Patch update{.enabled = true,
                                .name = "Update",
                                .version = "1.0.0",
                                .type = FileSys::PatchType::Update,
                                .program_id = TitleId,
                                .title_id = TitleId,
                                .source = FileSys::PatchSource::Embedded,
                                .numeric_version = 65536};
    patches.push_back(update);
    REQUIRE_FALSE(FileSys::PatchManager::AppendEmbeddedPatches(patches, installed, {update}));
    REQUIRE(patches.size() == 1);
    REQUIRE(patches[0].source == FileSys::PatchSource::Embedded);
}

TEST_CASE("NUP extracts every package and repacks to the same archive", "[nup]") {
    TempDir t;
    const auto root = t.path / "Game";
    MakeDump(root);
    const auto archive = t.path / "Game.nup";
    REQUIRE(FileSys::Nup::PackDump(root, archive) == FileSys::Nup::PackResult::Success);

    // The repacked archive records its folder name, so extract into one of the same name.
    const auto output = t.path / "out" / "Game";
    REQUIRE(FileSys::Nup::DefaultExtractPath(archive) == root);
    FileSys::Nup::PackProgress last{};
    std::string error;
    REQUIRE(FileSys::Nup::ExtractNup(archive, output,
                                     [&](const FileSys::Nup::PackProgress& p) { last = p; },
                                     nullptr, &error) == FileSys::Nup::PackResult::Success);
    INFO(error);
    REQUIRE(last.files_done == last.files_total);
    REQUIRE(last.bytes_done == last.bytes_total);
    REQUIRE(last.files_total > 0);

    auto expected_base = SourceTree(root / "Base");
    std::map<std::string, std::string> lower_base;
    for (auto& [path, data] : expected_base) {
        auto lowered = path;
        lowered.replace(0, 5, path.starts_with("ExeFS") ? "exefs" : "romfs");
        lower_base[lowered] = data;
    }
    REQUIRE(SourceTree(output / "base") == lower_base);
    REQUIRE(SourceTree(output / "updates/65536") == SourceTree(root / "updates/65536"));
    REQUIRE(SourceTree(output / "updates/131072") == SourceTree(root / "updates/131072"));
    REQUIRE(SourceTree(output / "dlc/0400ABCD00011001/0") ==
            SourceTree(root / "dlc/0400ABCD00011001/0"));
    REQUIRE(fs::file_size(output / "base/romfs/empty") == 0);

    const auto repacked = t.path / "out" / "Game.nup";
    REQUIRE(FileSys::Nup::PackDump(output, repacked) == FileSys::Nup::PackResult::Success);
    REQUIRE(ReadAll(repacked) == ReadAll(archive));
}

TEST_CASE("NUP extracts a multi-program archive into program folders and repacks it", "[nup]") {
    TempDir t;
    const auto root = t.path / "Game";
    MakeDump(root); // A legacy base and updates must not override the edition program.
    constexpr u64 legacy_id = 0x0100ABCD00010000ULL;
    constexpr u64 native_id = TitleId + 1;
    const auto programs = root / "upgrade/65536/program";
    Put(programs / "0/exefs/main", "legacy program 0");
    Put(programs / "0/exefs/main.npdm", Npdm(legacy_id));
    Put(programs / "0/romfs/legacy.bin", "legacy data");
    Put(programs / "1/exefs/main", "native program 1");
    Put(programs / "1/exefs/main.npdm", NativeNpdm(native_id));
    Put(programs / "1/romfs/Empty", "");
    fs::rename(root / "dlc/0400ABCD00011001", root / "dlc/0100ABCD00011001");

    FileSys::NACP legacy;
    const std::string legacy_name = "Legacy game";
    std::copy(legacy_name.begin(), legacy_name.end(),
              legacy.raw.language_entries.language_entries[0].application_name.begin());
    const auto legacy_bytes = legacy.GetRawBytes();
    Put(programs / "1/control/control.nacp",
        std::string_view{reinterpret_cast<const char*>(legacy_bytes.data()), legacy_bytes.size()});
    FileSys::NACP edition;
    const std::string name = "Native edition";
    std::copy(name.begin(), name.end(),
              edition.raw.language_entries.language_entries[0].application_name.begin());
    const std::string version = "2.3.4";
    std::copy(version.begin(), version.end(), edition.raw.version_string.begin());
    edition.raw.save_data_owner_id = legacy_id;
    edition.raw.dlc_base_title_id = legacy_id + 0x1000;
    edition.raw.program_index = 1;
    edition.raw.initial_program_index = 1;
    edition.raw.acd_index = 1;
    edition.raw.apparent_platform = FileSys::ApparentPlatform::Ounce;
    const auto edition_bytes = edition.GetRawBytes();
    Put(programs / "1/control/Acd_1/control.nacp",
        std::string_view{reinterpret_cast<const char*>(edition_bytes.data()), edition_bytes.size()});

    const auto archive = t.path / "Game.nup";
    REQUIRE(FileSys::Nup::PackDump(root, archive) == FileSys::Nup::PackResult::Success);

    // The repacked archive records its folder name, so extract into one of the same name.
    const auto output = t.path / "out" / "Game";
    std::string error;
    const auto extracted = FileSys::Nup::ExtractNup(archive, output, {}, nullptr, &error);
    INFO(error);
    REQUIRE(extracted == FileSys::Nup::PackResult::Success);

    // Each program lands under its index; there is no single "base".
    REQUIRE_FALSE(fs::exists(output / "base"));
    REQUIRE(ReadAll(output / "program/1/exefs/main") == "native program 1");
    REQUIRE(ReadAll(output / "program/0/exefs/main") == "legacy program 0");
    REQUIRE(ReadAll(output / "program/0/romfs/legacy.bin") == "legacy data");
    REQUIRE(SourceTree(output / "dlc/0100ABCD00011001/0") ==
            SourceTree(root / "dlc/0100ABCD00011001/0"));

    // The extracted folder packs to the same packages again.
    const auto repacked = t.path / "out" / "Game.nup";
    REQUIRE(FileSys::Nup::PackDump(output, repacked) == FileSys::Nup::PackResult::Success);
    FileSys::RealVfsFilesystem real;
    NupContainer first{real.OpenFile(archive.string(), FileSys::OpenMode::Read)};
    NupContainer second{real.OpenFile(repacked.string(), FileSys::OpenMode::Read)};
    REQUIRE(second.GetStatus() == Loader::ResultStatus::Success);
    REQUIRE(second.GetPackages().size() == first.GetPackages().size());
    for (size_t i = 0; i < first.GetPackages().size(); ++i) {
        INFO("package " << i);
        REQUIRE(second.GetPackages()[i].kind == first.GetPackages()[i].kind);
        REQUIRE(second.GetPackages()[i].title_id == first.GetPackages()[i].title_id);
        REQUIRE(second.GetPackages()[i].version == first.GetPackages()[i].version);
        REQUIRE(PackedTree(second.GetExeFSDir(i)) == PackedTree(first.GetExeFSDir(i)));
        REQUIRE(PackedTree(second.GetRomFSDir(i)) == PackedTree(first.GetRomFSDir(i)));
    }
    REQUIRE(ReadAll(repacked) == ReadAll(archive));
}

TEST_CASE("NUP round trip preserves an empty metadata record", "[nup][nup_empty_metadata]") {
    TempDir t;
    const auto root = t.path / "Game";
    MakeDump(root);
    const std::string record{"\xFE\x7F\x00\x00\x00\x00\x00\x00", 8};
    Put(root / "Base/.nupmeta", record);

    const auto archive = t.path / "Game.nup";
    REQUIRE(FileSys::Nup::PackDump(root, archive) == FileSys::Nup::PackResult::Success);
    const auto output = t.path / "extracted" / "Game";
    REQUIRE(FileSys::Nup::ExtractNup(archive, output) == FileSys::Nup::PackResult::Success);
    CHECK(ReadAll(output / "base/.nupmeta").find(record) != std::string::npos);

    const auto repacked = t.path / "repacked.nup";
    REQUIRE(FileSys::Nup::PackDump(output, repacked) == FileSys::Nup::PackResult::Success);
    CHECK(ReadAll(repacked) == ReadAll(archive));
}

TEST_CASE("NUP repacking an extracted archive keeps its metadata", "[nup]") {
    TempDir t;
    const auto root = t.path / "Game";
    MakeDump(root);
    FileSys::Nup::PackOptions options;
    options.metadata.title_name = "Renamed";
    options.metadata.icon = {0xFF, 0xD8, 0xFF, 0xD9};
    options.metadata.display_version = "9.9.9";
    const auto archive = t.path / "Game.nup";
    REQUIRE(FileSys::Nup::PackDump(root, archive, options) == FileSys::Nup::PackResult::Success);
    const auto output = t.path / "out" / "Game";
    REQUIRE(FileSys::Nup::ExtractNup(archive, output) == FileSys::Nup::PackResult::Success);
    REQUIRE(fs::is_regular_file(output / "base/.nupmeta"));
    // A base of version 0 needs no version record.
    REQUIRE(ReadAll(output / "base/.nupmeta").find(std::string("\x00\xFF\x00\x00\x04", 5)) ==
            std::string::npos);

    // The name, icon and version are not files of the dump; they come back from .nupmeta.
    const auto repacked = t.path / "out" / "Game.nup";
    REQUIRE(FileSys::Nup::PackDump(output, repacked) == FileSys::Nup::PackResult::Success);
    REQUIRE(ReadAll(repacked) == ReadAll(archive));

    // An explicit override still wins, and what the dump supplies itself is not replaced.
    Put(output / "base/exefs/main.npdm", Npdm(TitleId) + "changed");
    FileSys::Nup::PackOptions again;
    again.metadata.title_name = "Again";
    const auto third = t.path / "Third.nup";
    REQUIRE(FileSys::Nup::PackDump(output, third, again) == FileSys::Nup::PackResult::Success);
    const auto metadata = FileSys::Nup::ReadNupMetadata(third);
    REQUIRE(metadata);
    REQUIRE(metadata->title_name == "Again");
    REQUIRE(metadata->icon == options.metadata.icon);
    REQUIRE(metadata->display_version == "9.9.9");
    FileSys::RealVfsFilesystem real;
    NupContainer nup{real.OpenFile(third.string(), FileSys::OpenMode::Read)};
    REQUIRE(nup.GetStatus() == Loader::ResultStatus::Success);
    const auto& npdm = nup.GetPackages()[*nup.FindBasePackage()].npdm;
    REQUIRE(std::string(npdm.begin(), npdm.end()) == Npdm(TitleId) + "changed");
    for (std::size_t i = 0; i < nup.GetPackages().size(); ++i) {
        REQUIRE(nup.GetPackages()[i].source_dump == "Game");
    }
    REQUIRE(ReadAll(third).find(".nupmeta") == std::string::npos);

    // The pack dialog shows the stored values, not only what the dump's own files give.
    const auto probed = FileSys::Nup::ProbeMetadata(output);
    REQUIRE(probed.title_name == "Renamed");
    REQUIRE(probed.icon == options.metadata.icon);
    REQUIRE(probed.display_version == "9.9.9");

    // A .nupmeta whose record runs past the end of the file is refused when packing; probing
    // falls back to the dump's own files.
    Put(output / "base/.nupmeta", std::string("\x05\x00\x00\x00\x09\x00\x00\x00short", 13));
    REQUIRE(FileSys::Nup::PackDump(output, t.path / "Bad.nup") ==
            FileSys::Nup::PackResult::InvalidSource);
    REQUIRE(FileSys::Nup::ProbeMetadata(output).title_name != "Renamed");
}

TEST_CASE("NUP repacking keeps a base package's version", "[nup]") {
    TempDir t;
    const auto root = t.path / "Game";
    MakeDump(root);
    // Archives of other packers give the base a version (here 1.0.0); .nupmeta carries it.
    const std::string version_record("\x00\xFF\x00\x00\x04\x00\x00\x00\x04\x03\x02\x01", 12);
    // Three-byte records; types 3, 4 and 5 are the icon, display version and title name.
    const auto record = [](char type, const std::string& text) {
        return type + std::string("\x00\x00\x00\x03\x00\x00\x00", 7) + text;
    };
    Put(root / "Base/.nupmeta",
        record(3, "ico") + record(4, "1.0") + record(5, "Abc") + version_record);
    Put(root / "updates/131072/.nupmeta", record(4, "2.0") + version_record);
    // The newest update's stored display version is shown, not the base's.
    REQUIRE(FileSys::Nup::ProbeMetadata(root).display_version == "2.0");
    REQUIRE(FileSys::Nup::ProbeMetadata(root).version_source == "update 131072");
    const auto archive = t.path / "Game.nup";
    REQUIRE(FileSys::Nup::PackDump(root, archive) == FileSys::Nup::PackResult::Success);
    REQUIRE(ReadAll(archive).find(version_record) == std::string::npos);

    const auto output = t.path / "out" / "Game";
    REQUIRE(FileSys::Nup::ExtractNup(archive, output) == FileSys::Nup::PackResult::Success);
    REQUIRE(ReadAll(output / "base/.nupmeta").ends_with(version_record));
    REQUIRE(ReadAll(output / "updates/131072/.nupmeta").find(version_record.substr(0, 8)) ==
            std::string::npos);
    const auto repacked = t.path / "out" / "Game.nup";
    REQUIRE(FileSys::Nup::PackDump(output, repacked) == FileSys::Nup::PackResult::Success);
    REQUIRE(ReadAll(repacked) == ReadAll(archive));

    FileSys::RealVfsFilesystem real;
    NupContainer nup{real.OpenFile(repacked.string(), FileSys::OpenMode::Read)};
    REQUIRE(nup.GetStatus() == Loader::ResultStatus::Success);
    // Only a base takes its version from .nupmeta; an update's is its folder name.
    std::vector<u32> versions;
    for (const auto& package : nup.GetPackages()) {
        versions.push_back(package.version);
    }
    REQUIRE(versions == std::vector<u32>{0x01020304, 65536, 131072, 0});

    // Low-storage packing leaves no .nupmeta behind, so the emptied package folders go away.
    REQUIRE(FileSys::Nup::PackDump(output, t.path / "Low.nup", {.delete_sources = true}) ==
            FileSys::Nup::PackResult::Success);
    REQUIRE_FALSE(fs::exists(output / "base"));
    REQUIRE_FALSE(fs::exists(output / "updates"));
}

TEST_CASE("NUP keeps an empty RomFS folder of a program whose data is in its add-ons", "[nup]") {
    TempDir t;
    const auto root = t.path / "Game";
    Put(root / "base/exefs/main", "edition main");
    Put(root / "base/exefs/main.npdm", Npdm(TitleId));
    fs::create_directories(root / "base/romfs");
    Put(root / "dlc/0400ABCD00011001/0/romfs/data.bin", "game data");
    const auto archive = t.path / "Game.nup";
    REQUIRE(FileSys::Nup::PackDump(root, archive) == FileSys::Nup::PackResult::Success);
    FileSys::RealVfsFilesystem real;
    {
        NupContainer nup{real.OpenFile(archive.string(), FileSys::OpenMode::Read)};
        REQUIRE(nup.GetStatus() == Loader::ResultStatus::Success);
        REQUIRE(nup.GetRomFSDir(*nup.FindBasePackage()) != nullptr);
    }
    Loader::AppLoader_NUP loader{real.OpenFile(archive.string(), FileSys::OpenMode::Read)};
    FileSys::VirtualFile romfs;
    REQUIRE(loader.ReadRomFS(romfs) == Loader::ResultStatus::Success);
    const auto output = t.path / "out" / "Game";
    REQUIRE(FileSys::Nup::ExtractNup(archive, output) == FileSys::Nup::PackResult::Success);
    REQUIRE(fs::is_directory(output / "base/romfs"));
    const auto repacked = t.path / "out" / "Game.nup";
    REQUIRE(FileSys::Nup::PackDump(output, repacked) == FileSys::Nup::PackResult::Success);
    REQUIRE(ReadAll(repacked) == ReadAll(archive));
}

TEST_CASE("NUP extraction refuses a used folder and cleans up after damage", "[nup]") {
    TempDir t;
    const auto root = t.path / "Game";
    MakeDump(root);
    const auto archive = t.path / "Game.nup";
    REQUIRE(FileSys::Nup::PackDump(root, archive) == FileSys::Nup::PackResult::Success);

    const auto used = t.path / "used";
    Put(used / "keep.txt", "mine");
    REQUIRE(FileSys::Nup::ExtractNup(archive, used) == FileSys::Nup::PackResult::InvalidSource);
    REQUIRE(ReadAll(used / "keep.txt") == "mine");
    REQUIRE(std::distance(fs::directory_iterator(used), fs::directory_iterator{}) == 1);

    // Damage one stored file; the TOC hash only covers the TOC, so the archive still opens.
    auto bytes = ReadAll(archive);
    const auto files = RawFiles(bytes);
    const auto random =
        std::ranges::find(files, std::string{"random.bin"}, &RawFile::name);
    REQUIRE(random != files.end());
    bytes[random->extent_offset + 10] ^= 0x55;
    const auto damaged = t.path / "damaged.nup";
    Put(damaged, bytes);

    const auto output = t.path / "damaged";
    std::string error;
    REQUIRE(FileSys::Nup::ExtractNup(damaged, output, {}, nullptr, &error) ==
            FileSys::Nup::PackResult::InvalidSource);
    REQUIRE(error.find("random.bin") != std::string::npos);
    REQUIRE_FALSE(fs::exists(output));

    // An empty folder that existed before stays, emptied again.
    fs::create_directories(output);
    REQUIRE(FileSys::Nup::ExtractNup(damaged, output) == FileSys::Nup::PackResult::InvalidSource);
    REQUIRE(fs::is_directory(output));
    REQUIRE(fs::is_empty(output));

    std::atomic_bool cancel{true};
    REQUIRE(FileSys::Nup::ExtractNup(archive, t.path / "cancelled", {}, &cancel) ==
            FileSys::Nup::PackResult::Cancelled);
    REQUIRE_FALSE(fs::exists(t.path / "cancelled"));
}

TEST_CASE("NUP extraction rejects names that leave the target folder", "[nup]") {
    TempDir t;
    const auto root = t.path / "Game";
    MakeDump(root);
    const auto archive = t.path / "Game.nup";
    REQUIRE(FileSys::Nup::PackDump(root, archive) == FileSys::Nup::PackResult::Success);

    for (const std::string_view bad : {"..", ".", "a/b", "a\\b"}) {
        auto bytes = ReadAll(archive);
        const u64 toc = Le(bytes, 0x08, 8);
        const u64 packages = Le(bytes, toc + 0x04, 4);
        const u64 dirs = Le(bytes, toc + 0x08, 8);
        const u64 file_count = Le(bytes, toc + 0x10, 8);
        const u64 pool = toc + Le(bytes, toc + 0x18, 8);
        u64 pos = toc + 0x30 + packages * 0x40 + dirs * 0x18;
        bool patched = false;
        for (u64 i = 0; i < file_count; ++i, pos += 0x50) {
            if (bytes.substr(pool + Le(bytes, pos, 4), Le(bytes, pos + 4, 4)) == "alpha") {
                // Point the name at fresh bytes: "alpha" is shared by no other node.
                bytes.replace(pool + Le(bytes, pos, 4), bad.size(), bad);
                SetLe(bytes, pos + 4, bad.size(), 4);
                patched = true;
            }
        }
        REQUIRE(patched);
        const auto hash = Sha256(std::string_view{bytes}.substr(toc, Le(bytes, 0x10, 8)));
        std::copy(hash.begin(), hash.end(), bytes.begin() + 0x18);
        const auto evil = t.path / "evil.nup";
        Put(evil, bytes);

        const auto output = t.path / "nest" / "out";
        std::string error;
        INFO(bad);
        REQUIRE(FileSys::Nup::ExtractNup(evil, output, {}, nullptr, &error) ==
                FileSys::Nup::PackResult::InvalidSource);
        REQUIRE(error.find("unsafe name") != std::string::npos);
        REQUIRE_FALSE(fs::exists(output));
    }
}

TEST_CASE("NUP metadata edits match packing with the same overrides", "[nup]") {
    TempDir t;
    const auto root = t.path / "Game";
    MakeDump(root);
    FileSys::Nup::Metadata metadata;
    metadata.title_name = "Edited Name";
    metadata.icon = {0xFF, 0xD8, 0x01, 0x02, 0xFF, 0xD9};
    metadata.display_version = "4.5.6";

    const auto expected = t.path / "expected" / "Game.nup";
    fs::create_directories(expected.parent_path());
    REQUIRE(FileSys::Nup::PackDump(root, expected, {.metadata = metadata}) ==
            FileSys::Nup::PackResult::Success);

    const auto archive = t.path / "Game.nup";
    REQUIRE(FileSys::Nup::PackDump(root, archive) == FileSys::Nup::PackResult::Success);
    const auto original = ReadAll(archive);

    // Nothing to change leaves the file alone.
    REQUIRE(FileSys::Nup::EditNupMetadata(archive, {}) == FileSys::Nup::PackResult::Success);
    REQUIRE(ReadAll(archive) == original);

    std::string error;
    REQUIRE(FileSys::Nup::EditNupMetadata(archive, metadata, {}, nullptr, &error) ==
            FileSys::Nup::PackResult::Success);
    INFO(error);
    REQUIRE_FALSE(fs::exists(archive.string() + ".part"));
    REQUIRE(ReadAll(archive) == ReadAll(expected));

    const auto read = FileSys::Nup::ReadNupMetadata(archive);
    REQUIRE(read);
    REQUIRE(read->title_name == "Edited Name");
    REQUIRE(read->icon == metadata.icon);
    REQUIRE(read->display_version == "4.5.6");

    // A second edit replaces the metadata again instead of piling it up.
    FileSys::Nup::Metadata rename;
    rename.title_name = "Other";
    REQUIRE(FileSys::Nup::EditNupMetadata(archive, rename) == FileSys::Nup::PackResult::Success);
    REQUIRE(fs::file_size(archive) == fs::file_size(expected) - 6);
    REQUIRE(FileSys::Nup::ReadNupMetadata(archive)->title_name == "Other");
    FileSys::RealVfsFilesystem real;
    NupContainer nup{real.OpenFile(archive.string(), FileSys::OpenMode::Read)};
    REQUIRE(nup.VerifyIntegrity({}) == Loader::ResultStatus::Success);
    bool visited = false;
    REQUIRE_FALSE(nup.ForEachMember(nup.GetPackages().size(),
                                    [&](const auto&, const auto&, const auto&, const auto&) {
                                        visited = true;
                                        return true;
                                    }));
    REQUIRE_FALSE(visited);
    // A visitor that stops early ends the walk with false.
    REQUIRE_FALSE(nup.ForEachMember(0, [](const auto&, const auto&, const auto&, const auto&) {
        return false;
    }));
    REQUIRE(nup.ForEachMember(0, [](const auto&, const auto&, const auto&, const auto&) {
        return true;
    }));

    REQUIRE_FALSE(FileSys::Nup::ReadNupMetadata(root / "Base/ExeFS/main"));
    std::atomic_bool cancel{true};
    // A reflinked copy has nothing left to cancel, so either outcome must leave a valid file.
    const auto result = FileSys::Nup::EditNupMetadata(archive, metadata, {}, &cancel);
    REQUIRE((result == FileSys::Nup::PackResult::Cancelled ||
             result == FileSys::Nup::PackResult::Success));
    REQUIRE_FALSE(fs::exists(archive.string() + ".part"));
    REQUIRE(FileSys::Nup::ReadNupMetadata(archive));
}

TEST_CASE("NUP updates and DLC can be switched off in the Add-Ons tab", "[nup]") {
    TempDir t;
    const auto root = t.path / "Game";
    MakeDump(root);
    const auto archive = t.path / "Game.nup";
    REQUIRE(FileSys::Nup::PackDump(root, archive) == FileSys::Nup::PackResult::Success);
    FileSys::RealVfsFilesystem real;
    auto& disabled = Settings::values.disabled_addons[TitleId];
    const auto saved = disabled;
    struct Restore {
        std::vector<std::string>& target;
        std::vector<std::string> value;
        ~Restore() {
            target = value;
        }
    } restore{disabled, saved};

    // Booted update, the update row the loader reports as enabled, and its display version.
    const auto state = [&] {
        NupContainer nup{real.OpenFile(archive.string(), FileSys::OpenMode::Read)};
        const auto update = nup.FindEnabledUpdatePackage();
        Loader::AppLoader_NUP loader{real.OpenFile(archive.string(), FileSys::OpenMode::Read)};
        u32 enabled_update = 0;
        int update_rows = 0;
        bool dlc_enabled = false;
        for (const auto& patch : loader.ReadEmbeddedPatches()) {
            if (patch.type == FileSys::PatchType::Update) {
                ++update_rows;
                if (patch.enabled) {
                    REQUIRE(enabled_update == 0);
                    enabled_update = patch.numeric_version;
                }
            } else if (patch.type == FileSys::PatchType::DLC) {
                dlc_enabled = patch.enabled;
            }
        }
        REQUIRE(update_rows == 2);
        const u32 booted = update ? nup.GetPackages()[*update].version : 0;
        REQUIRE(booted == enabled_update);
        return std::pair{booted, dlc_enabled};
    };

    disabled.clear();
    REQUIRE(state() == std::pair{131072u, true});
    disabled = {"Update@131072"};
    REQUIRE(state() == std::pair{65536u, true});
    disabled = {"Update@131072", "Update@65536", "DLC"};
    REQUIRE(state() == std::pair{0u, false});

    // The merged DLC row follows the setting even when all DLC is embedded.
    Core::System system;
    FileSys::ContentProviderUnion provider{};
    FileSys::PatchManager pm{TitleId, system.GetFileSystemController(), provider};
    Loader::AppLoader_NUP loader{real.OpenFile(archive.string(), FileSys::OpenMode::Read)};
    const auto patches = pm.GetPatches(nullptr, loader.ReadEmbeddedPatches());
    const auto dlc = std::find_if(patches.begin(), patches.end(), [](const auto& patch) {
        return patch.type == FileSys::PatchType::DLC;
    });
    REQUIRE(dlc != patches.end());
    REQUIRE_FALSE(dlc->enabled);
}

TEST_CASE("NUP reports Switch 2 Editions", "[nup]") {
    TempDir t;
    FileSys::RealVfsFilesystem real;
    const auto editions = [&](const fs::path& archive) {
        Loader::AppLoader_NUP loader{real.OpenFile(archive.string(), FileSys::OpenMode::Read)};
        std::vector<std::string> out;
        for (const auto& patch : loader.ReadEmbeddedPatches()) {
            if (patch.name == "Switch 2 Edition") {
                out.push_back(patch.type == FileSys::PatchType::Edition ? "info" : "update");
            }
        }
        return out;
    };

    // Kirby and Wonder: only the edition program (index 1) is in the archive.
    const auto program = t.path / "Program";
    Put(program / "ExeFS/main", "main");
    Put(program / "ExeFS/main.npdm", Npdm(TitleId + 1));
    Put(program / "RomFS/file", "rom");
    REQUIRE(FileSys::Nup::PackDump(program, t.path / "program.nup") ==
            FileSys::Nup::PackResult::Success);
    REQUIRE(editions(t.path / "program.nup") == std::vector<std::string>{"info"});

    // Super Mario Galaxy 2: the Switch 2 build is the update of a Switch 1 base.
    constexpr u64 NxTitleId = 0x0100ABCD00010000ULL;
    const auto split = t.path / "Split";
    Put(split / "Base/ExeFS/main", "nx main");
    Put(split / "Base/ExeFS/main.npdm", Npdm(NxTitleId));
    Put(split / "Base/RomFS/file", "rom");
    Put(split / "updates/65536/exefs/main", "ounce main");
    Put(split / "updates/65536/exefs/main.npdm", Npdm(TitleId));
    REQUIRE(FileSys::Nup::PackDump(split, t.path / "split.nup") ==
            FileSys::Nup::PackResult::Success);
    REQUIRE(editions(t.path / "split.nup") == std::vector<std::string>{"update"});

    // A plain Switch 2 game is neither.
    const auto plain = t.path / "Plain";
    MakeDump(plain);
    REQUIRE(FileSys::Nup::PackDump(plain, t.path / "plain.nup") ==
            FileSys::Nup::PackResult::Success);
    REQUIRE(editions(t.path / "plain.nup").empty());
}

TEST_CASE("NUP serves a Switch 2 Edition program1 RomFS and its nested upgrade pack",
          "[nup]") {
    constexpr u64 Edition = 0x040015100B514001ULL;
    constexpr u64 UpgradePack = 0x010015100B515001ULL;
    TempDir t;
    FileSys::RealVfsFilesystem real;

    SECTION("PackDump flattens the upgrade pack and records its RomFS") {
        const auto root = t.path / "Wonder";
        Put(root / "base/exefs/main", "nx main");
        Put(root / "base/exefs/main.npdm", Npdm(Edition));
        Put(root / "base/romfs/base.bin", "base");
        const auto pack = root / "dlc/010015100B515001/0";
        Put(pack / "base/program/0/romfs/old.bin", "old");
        Put(pack / "updates/131072/program/0/romfs/System/HeapSize/Ounce.byml", "heap");
        const auto archive = t.path / "Wonder.nup";
        REQUIRE(FileSys::Nup::PackDump(root, archive) == FileSys::Nup::PackResult::Success);

        NupContainer nup{real.OpenFile(archive.string(), FileSys::OpenMode::Read)};
        REQUIRE(nup.GetStatus() == Loader::ResultStatus::Success);
        const auto addons = nup.GetAddonRomFS(Edition);
        REQUIRE(addons.size() == 1);
        CHECK(addons.front().first == 0x040015100B515001ULL);
        CHECK(addons.front().second->GetFileRelative("System/HeapSize/Ounce.byml"));
    }

    SECTION("a NupStudio archive keeps program1 and the nested upgrade pack") {
        const auto archive = t.path / "Wonder.nup";
        {
            std::ofstream(archive, std::ios::binary) << BuildHandNup({
                {Edition,
                 0,
                 0,
                 "exefs",
                 "romfs",
                 {{"exefs/main", "nx main"},
                  {"exefs/main.npdm", Npdm(Edition)},
                  {"romfs/System/AddressTable", "nx"},
                  {"romfs/base.bin", "base"}}},
                {Edition,
                 1,
                 327680,
                 "program1/exefs",
                 "romfs",
                 {{"exefs/main", "legacy update"},
                  {"exefs/main.npdm", BootNpdm(0x010015100B514000ULL, false)},
                  {"romfs/System/AddressTable", "nx update"},
                  {"romfs/update.bin", "update"},
                  {"program1/exefs/main", "native main"},
                  {"program1/exefs/main.npdm", Npdm(Edition)},
                  {"program1/romfs/System/RegionLangMask.txt", "mask"}}},
                {UpgradePack,
                 2,
                 0,
                 "",
                 "",
                 {{"base/program/0/romfs/old.bin", "old"},
                  {"updates/65536/program/0/romfs/stale.bin", "stale"},
                  {"updates/131072/program/0/romfs/System/HeapSize/Ounce.byml", "heap"},
                  {"updates/notes/program/0/romfs/ignored.bin", "not a version"}}},
            });
        }
        NupContainer nup{real.OpenFile(archive.string(), FileSys::OpenMode::Read)};
        REQUIRE(nup.GetStatus() == Loader::ResultStatus::Success);

        const auto addons = nup.GetAddonRomFS(Edition);
        REQUIRE(addons.size() == 1);
        const auto& addon = addons.front().second;
        CHECK(addon->GetFileRelative("System/HeapSize/Ounce.byml"));
        CHECK_FALSE(addon->GetFile("old.bin"));
        CHECK_FALSE(addon->GetFile("stale.bin"));
        CHECK_FALSE(addon->GetFile("ignored.bin"));

        const auto own = nup.GetEditionRomFSDir(1);
        REQUIRE(own);
        CHECK(own->GetFileRelative("System/RegionLangMask.txt"));
        CHECK_FALSE(own->GetFileRelative("System/AddressTable"));
        CHECK(nup.GetEditionRomFSDir(0) == nullptr);
        CHECK(nup.GetEditionRomFSDir(2) == nullptr);
        CHECK(nup.GetEditionRomFSDir(3) == nullptr);

        Loader::AppLoader_NUP loader{real.OpenFile(archive.string(), FileSys::OpenMode::Read)};
        FileSys::VirtualFile romfs;
        REQUIRE(loader.ReadRomFS(romfs) == Loader::ResultStatus::Success);
        const auto tree = FileSys::ExtractRomFS(romfs);
        REQUIRE(tree);
        CHECK(tree->GetFileRelative("System/RegionLangMask.txt"));
        CHECK_FALSE(tree->GetFileRelative("System/AddressTable"));
        CHECK_FALSE(tree->GetFile("base.bin"));
    }

    SECTION("an add-on falls back to its base program and a plain program keeps merged data") {
        const auto archive = t.path / "Plain.nup";
        {
            std::ofstream(archive, std::ios::binary) << BuildHandNup({
                {Edition, 0, 0, "exefs", "romfs",
                 {{"exefs/main", "main"},
                  {"exefs/main.npdm", Npdm(Edition)},
                  {"romfs/base.bin", "base"}}},
                {Edition, 1, 65536, "exefs", "romfs",
                 {{"exefs/main", "update main"},
                  {"exefs/main.npdm", Npdm(Edition)},
                  {"romfs/update.bin", "update"},
                  {"program1/romfs/unused.bin", "not booted"}}},
                {UpgradePack, 2, 0, "", "", {{"base/program/0/romfs/old.bin", "old"}}},
            });
        }
        NupContainer nup{real.OpenFile(archive.string(), FileSys::OpenMode::Read)};
        REQUIRE(nup.GetStatus() == Loader::ResultStatus::Success);
        const auto addons = nup.GetAddonRomFS(Edition);
        REQUIRE(addons.size() == 1);
        CHECK(addons.front().second->GetFile("old.bin"));
        CHECK(nup.GetEditionRomFSDir(1) == nullptr);

        Loader::AppLoader_NUP loader{real.OpenFile(archive.string(), FileSys::OpenMode::Read)};
        FileSys::VirtualFile romfs;
        REQUIRE(loader.ReadRomFS(romfs) == Loader::ResultStatus::Success);
        const auto tree = FileSys::ExtractRomFS(romfs);
        REQUIRE(tree);
        CHECK(tree->GetFile("base.bin"));
        CHECK(tree->GetFile("update.bin"));
    }
}
TEST_CASE("NUP edition next to its Switch 1 base package reads that base as program 0", "[nup]") {
    constexpr u64 Switch1 = 0x01007EF00011E000ULL;
    constexpr u64 Edition = 0x04007EF00011E001ULL;
    const HandPackage switch1_base{Switch1, 0, 0, "exefs", "romfs",
                                   {{"exefs/main", "nx main"},
                                    {"exefs/main.npdm", Npdm(Switch1)},
                                    {"romfs/System/Version.txt", "1.9.0"}}};
    TempDir t;
    FileSys::RealVfsFilesystem real;
    const auto open = [&](const std::vector<HandPackage>& packages) {
        const auto archive = t.path / "Edition.nup";
        std::ofstream(archive, std::ios::binary) << BuildHandNup(packages);
        return std::make_unique<NupContainer>(real.OpenFile(archive.string(), FileSys::OpenMode::Read));
    };

    SECTION("the edition reads the Switch 1 data under its own program 0") {
        const auto nup = open({switch1_base,
                               {Edition, 0, 0, "exefs", "romfs",
                                {{"exefs/main", "native main"},
                                 {"exefs/main.npdm", NativeNpdm(Edition)},
                                 {"romfs/System/RegionLangMask.txt", "mask"}}}});
        REQUIRE(nup->GetStatus() == Loader::ResultStatus::Success);
        const auto boot = Loader::SelectNupBootProgram(*nup, std::nullopt);
        REQUIRE(boot.exefs);
        CHECK(Read(boot.exefs->GetFile("main")) == "native main");
        const auto siblings = nup->GetSiblingProgramRomFS(boot.base_index);
        REQUIRE(siblings.size() == 1);
        CHECK(siblings[0].first == 0x04007EF00011E000ULL);
        CHECK(Read(siblings[0].second->GetFileRelative("System/Version.txt")) == "1.9.0");
    }

    SECTION("another platform's package never stands in for the running program") {
        const auto nup = open({switch1_base,
                               {0x04007EF00011E000ULL, 0, 0, "", "romfs",
                                {{"romfs/other.bin", "other platform"}}}});
        REQUIRE(nup->GetStatus() == Loader::ResultStatus::Success);
        CHECK(nup->GetSiblingProgramRomFS(std::size_t{0}).empty());
    }
}
TEST_CASE("NUP ExecuteProgram into index 0 boots the Switch 1 program of an edition", "[nup]") {
    constexpr u64 Edition = 0x040015100B514001ULL;
    constexpr u64 Switch1 = 0x010015100B514000ULL;
    TempDir t;
    FileSys::RealVfsFilesystem real;
    const auto build = [&](bool legacy_exefs, bool edition_romfs = true) {
        std::map<std::string, std::string> update{
            {"romfs/System/AddressTable", "nx update"},
            {"romfs/update.bin", "update"},
            {"program1/exefs/main", "native main"},
            {"program1/exefs/main.npdm", Npdm(Edition)}};
        if (edition_romfs) {
            update["program1/romfs/System/RegionLangMask.txt"] = "mask";
        }
        if (legacy_exefs) {
            update["exefs/main"] = "nx update main";
            update["exefs/main.npdm"] = NativeNpdm(Switch1);
        }
        const auto archive = t.path / (legacy_exefs ? "Legacy.nup" : "NoLegacy.nup");
        std::ofstream(archive, std::ios::binary) << BuildHandNup({
            {Edition, 0, 0, "exefs", "romfs",
             {{"exefs/main", "nx main"},
              {"exefs/main.npdm", Npdm(Switch1)},
              {"romfs/System/AddressTable", "nx"},
              {"romfs/base.bin", "base"}}},
            {Edition, 1, 327680, "program1/exefs", "romfs", update},
        });
        return archive;
    };
    const auto romfs_of = [](Loader::AppLoader_NUP& loader) {
        FileSys::VirtualFile romfs;
        REQUIRE(loader.ReadRomFS(romfs) == Loader::ResultStatus::Success);
        auto tree = FileSys::ExtractRomFS(romfs);
        REQUIRE(tree);
        return tree;
    };

    SECTION("the update's legacy ExeFS with the merged data") {
        const auto archive = build(true);
        NupContainer nup{real.OpenFile(archive.string(), FileSys::OpenMode::Read)};
        REQUIRE(nup.GetStatus() == Loader::ResultStatus::Success);
        CHECK(nup.GetLegacyExeFSDir(0) == nullptr);
        REQUIRE(nup.GetLegacyExeFSDir(1));

        for (const auto index : {std::optional<std::size_t>{}, std::optional<std::size_t>{1}}) {
            const auto edition = Loader::SelectNupBootProgram(nup, index);
            REQUIRE(edition.exefs);
            CHECK(Read(edition.exefs->GetFile("main")) == "native main");
            CHECK(edition.edition_romfs);
            CHECK_FALSE(edition.switch1_program);
        }
        const auto switch1 = Loader::SelectNupBootProgram(nup, 0);
        REQUIRE(switch1.exefs);
        CHECK(Read(switch1.exefs->GetFile("main")) == "nx update main");
        CHECK(switch1.switch1_program);
        CHECK_FALSE(switch1.base_romfs_only);
        CHECK(switch1.edition_romfs == nullptr);

        Loader::AppLoader_NUP loader{real.OpenFile(archive.string(), FileSys::OpenMode::Read), 0};
        u64 program_id{};
        REQUIRE(loader.ReadProgramId(program_id) == Loader::ResultStatus::Success);
        CHECK(program_id == Switch1);
        const auto tree = romfs_of(loader);
        CHECK(tree->GetFile("base.bin"));
        CHECK(tree->GetFile("update.bin"));
        CHECK(tree->GetFileRelative("System/AddressTable"));
        CHECK_FALSE(tree->GetFileRelative("System/RegionLangMask.txt"));
    }

    SECTION("without it the base program runs with the base data only") {
        const auto archive = build(false);
        NupContainer nup{real.OpenFile(archive.string(), FileSys::OpenMode::Read)};
        REQUIRE(nup.GetStatus() == Loader::ResultStatus::Success);
        CHECK(nup.GetLegacyExeFSDir(1) == nullptr);
        const auto switch1 = Loader::SelectNupBootProgram(nup, 0);
        REQUIRE(switch1.exefs);
        CHECK(Read(switch1.exefs->GetFile("main")) == "nx main");
        CHECK(switch1.switch1_program);
        CHECK(switch1.base_romfs_only);

        Loader::AppLoader_NUP loader{real.OpenFile(archive.string(), FileSys::OpenMode::Read), 0};
        u64 program_id{};
        REQUIRE(loader.ReadProgramId(program_id) == Loader::ResultStatus::Success);
        CHECK(program_id == 0x040015100B514000ULL);
        const auto tree = romfs_of(loader);
        CHECK(tree->GetFile("base.bin"));
        CHECK_FALSE(tree->GetFile("update.bin"));
    }

    SECTION("edition data overlays base and update when there is no adjacent legacy ExeFS") {
        auto archive = build(false);
        Loader::AppLoader_NUP loader{real.OpenFile(archive.string(), FileSys::OpenMode::Read)};
        const auto tree = romfs_of(loader);
        CHECK(tree->GetFileRelative("System/RegionLangMask.txt"));
        CHECK(tree->GetFile("update.bin"));
        CHECK(tree->GetFile("base.bin"));
    }

    SECTION("each numbered base boots with its own metadata and RomFS") {
        const auto archive = t.path / "Numbered.nup";
        std::ofstream(archive, std::ios::binary) << BuildHandNup({
            {Edition,
             0,
             0,
             "exefs",
             "romfs",
             {{"exefs/main", "one"},
              {"exefs/main.npdm", BootNpdm(Edition, true)},
              {"romfs/one", "one"}}},
            {Edition + 1,
             0,
             0,
             "exefs",
             "romfs",
             {{"exefs/main", "two"},
              {"exefs/main.npdm", BootNpdm(Edition + 1, true)},
              {"romfs/two", "two"}}},
        });
        auto file = real.OpenFile(archive.string(), FileSys::OpenMode::Read);
        Loader::AppLoader_NUP loader{file, 2};
        u64 id{};
        REQUIRE(loader.ReadProgramId(id) == Loader::ResultStatus::Success);
        CHECK(id == Edition + 1);
        const auto tree = romfs_of(loader);
        CHECK(tree->GetFile("two"));
        CHECK_FALSE(tree->GetFile("one"));
        for (const std::size_t absent : {0, 3}) {
            Loader::AppLoader_NUP missing{file, absent};
            CHECK(missing.ReadProgramId(id) != Loader::ResultStatus::Success);
        }
    }

    SECTION("program index zero still selects the legacy ExeFS without an edition RomFS") {
        const auto archive = build(true, false);
        NupContainer nup{real.OpenFile(archive.string(), FileSys::OpenMode::Read)};
        REQUIRE(nup.GetStatus() == Loader::ResultStatus::Success);
        CHECK(nup.IsEditionProgram(1));
        CHECK(nup.GetEditionRomFSDir(1) == nullptr);
        const auto edition = Loader::SelectNupBootProgram(nup, std::nullopt);
        CHECK(edition.edition_program);
        REQUIRE(edition.exefs);
        CHECK(Read(edition.exefs->GetFile("main")) == "native main");

        const auto switch1 = Loader::SelectNupBootProgram(nup, 0);
        REQUIRE(switch1.exefs);
        CHECK(Read(switch1.exefs->GetFile("main")) == "nx update main");
        CHECK(switch1.switch1_program);
        CHECK_FALSE(switch1.base_romfs_only);
    }

    SECTION("program index zero falls back to the base ExeFS without an edition RomFS") {
        const auto archive = build(false, false);
        NupContainer nup{real.OpenFile(archive.string(), FileSys::OpenMode::Read)};
        REQUIRE(nup.GetStatus() == Loader::ResultStatus::Success);
        CHECK(nup.IsEditionProgram(1));
        CHECK(nup.GetEditionRomFSDir(1) == nullptr);

        const auto switch1 = Loader::SelectNupBootProgram(nup, 0);
        REQUIRE(switch1.exefs);
        CHECK(Read(switch1.exefs->GetFile("main")) == "nx main");
        CHECK(switch1.switch1_program);
        CHECK(switch1.base_romfs_only);

        Loader::AppLoader_NUP loader{real.OpenFile(archive.string(), FileSys::OpenMode::Read), 0};
        FileSys::VirtualFile romfs;
        REQUIRE(loader.ReadRomFS(romfs) == Loader::ResultStatus::Success);
        const auto tree = FileSys::ExtractRomFS(romfs);
        REQUIRE(tree);
        CHECK(tree->GetFile("base.bin"));
        CHECK_FALSE(tree->GetFile("update.bin"));
    }

    SECTION("a program that is not an edition ignores the switch") {
        const auto archive = t.path / "Plain.nup";
        std::ofstream(archive, std::ios::binary) << BuildHandNup({
            {Switch1, 0, 0, "exefs", "romfs",
             {{"exefs/main", "main"}, {"exefs/main.npdm", Npdm(Switch1)}, {"romfs/a", "a"}}},
        });
        NupContainer nup{real.OpenFile(archive.string(), FileSys::OpenMode::Read)};
        const auto boot = Loader::SelectNupBootProgram(nup, 0);
        REQUIRE(boot.exefs);
        CHECK(Read(boot.exefs->GetFile("main")) == "main");
        CHECK_FALSE(boot.switch1_program);
    }
}

namespace {
// Reports a fixed file type and RomFS result, for the RomFS dump source selection.
class FixedRomFSLoader final : public Loader::AppLoader {
public:
    FixedRomFSLoader(Loader::FileType type_, Loader::ResultStatus status_)
        : AppLoader{nullptr}, type{type_}, status{status_} {}

    Loader::FileType GetFileType() const override {
        return type;
    }
    LoadResult Load(Kernel::KProcess&, Core::System&) override {
        return {Loader::ResultStatus::ErrorNotImplemented, {}};
    }
    Loader::ResultStatus ReadRomFS(FileSys::VirtualFile& out_file) override {
        out_file = std::make_shared<FileSys::VectorVfsFile>(std::vector<u8>{1}, "romfs");
        return status;
    }

private:
    Loader::FileType type;
    Loader::ResultStatus status;
};

FileSys::VirtualFile ControlNca(u64 id, std::string_view version,
                                std::string nacp_name = "control.nacp") {
    FileSys::NACP nacp;
    nacp.raw.user_account_switch_lock = true;
    std::copy(version.begin(), version.end(), nacp.raw.version_string.begin());
    auto directory =
        std::make_shared<FileSys::VectorVfsDirectory>(std::vector<FileSys::VirtualFile>{
            std::make_shared<FileSys::VectorVfsFile>(nacp.GetRawBytes(), std::move(nacp_name))});
    const auto romfs = FileSys::CreateRomFS(directory)->ReadAllBytes();

    FileSys::NcaHeader header{};
    header.magic = FileSys::NcaHeader::MagicDecrypted;
    header.content_type = FileSys::NcaHeader::ContentType::Control;
    header.program_id = id;
    header.sdk_addon_version = 0x000C0000;
    header.fs_info[0].start_sector = 6;
    header.fs_info[0].end_sector = 6 + static_cast<u32>((0x1000 + romfs.size() + 0x1FF) / 0x200);
    FileSys::NcaFsHeader fs{};
    fs.version = 2;
    fs.fs_type = FileSys::NcaFsHeader::FsType::RomFs;
    fs.hash_type = FileSys::NcaFsHeader::HashType::HierarchicalSha256Hash;
    fs.encryption_type = FileSys::NcaFsHeader::EncryptionType::None;
    auto& sha = fs.hash_data.hierarchical_sha256_data;
    sha.hash_block_size = 0x1000;
    sha.hash_layer_count = 2;
    sha.hash_layer_region[0].size = 0x20;
    sha.hash_layer_region[1].offset = 0x1000;
    sha.hash_layer_region[1].size = romfs.size();
    std::vector<u8> nca(std::size_t{header.fs_info[0].end_sector} * 0x200);
    std::memcpy(nca.data(), &header, sizeof(header));
    std::memcpy(nca.data() + sizeof(header), &fs, sizeof(fs));
    std::memcpy(nca.data() + 0x1C00, romfs.data(), romfs.size());
    return std::make_shared<FileSys::VectorVfsFile>(std::move(nca), "control.nca");
}
} // namespace

TEST_CASE("NUP RomFS dumps come from the loader with the enabled update merged", "[nup]") {
    TempDir t;
    const auto root = t.path / "Game";
    Put(root / "Base/ExeFS/main", "base main");
    Put(root / "Base/ExeFS/main.npdm", Npdm(TitleId));
    Put(root / "Base/RomFS/base-only", "base");
    Put(root / "Base/RomFS/data/shared", "old");
    Put(root / "updates/65536/exefs/main", "update main");
    Put(root / "updates/65536/exefs/main.npdm", Npdm(TitleId));
    Put(root / "updates/65536/romfs/data/shared", "new");
    Put(root / "updates/65536/romfs/update-only", "update");
    const auto archive = t.path / "Game.nup";
    REQUIRE(FileSys::Nup::PackDump(root, archive) == FileSys::Nup::PackResult::Success);
    FileSys::RealVfsFilesystem real;
    Loader::AppLoader_NUP loader{real.OpenFile(archive.string(), FileSys::OpenMode::Read)};

    const auto romfs = Loader::ReadUninstalledRomFS(loader);
    REQUIRE(romfs);
    const auto image = FileSys::ExtractRomFS(*romfs);
    REQUIRE(image);
    CHECK(PackedTree(image) == std::map<std::string, std::string>{{"base-only", "base"},
                                                                  {"data/shared", "new"},
                                                                  {"update-only", "update"}});
}

TEST_CASE("RomFS dumps of other files keep the installed content", "[nup]") {
    for (const auto type : {Loader::FileType::NSP, Loader::FileType::XCI, Loader::FileType::NCA,
                            Loader::FileType::NX}) {
        FixedRomFSLoader loader{type, Loader::ResultStatus::Success};
        CHECK_FALSE(Loader::ReadUninstalledRomFS(loader).has_value());
    }
    FixedRomFSLoader broken{Loader::FileType::NUP, Loader::ResultStatus::ErrorNoRomFS};
    const auto romfs = Loader::ReadUninstalledRomFS(broken);
    REQUIRE(romfs.has_value());
    CHECK(*romfs == nullptr);
}

TEST_CASE("NUP boots the program that matches its base", "[nup][boot-inputs]") {
    TempDir t;
    const auto root = t.path / "Game";
    constexpr u64 edition_program = TitleId + 1;
    const u64 legacy_program = FileSys::WithPlatformOf(TitleId, 0x0100000000000000ULL);
    bool base_switch2 = true;
    bool update_switch2 = false;
    bool base_exefs = true;

    SECTION("a legacy update does not replace the native base program") {}
    SECTION("a native update supersedes a legacy base") {
        base_switch2 = false;
        update_switch2 = true;
    }
    SECTION("a native update boots over a base packed without an executable") {
        base_exefs = false;
        update_switch2 = true;
    }

    const auto write_exefs = [](const fs::path& path, u64 program_id, bool switch2) {
        Put(path / "main", "main");
        Put(path / "main.npdm", BootNpdm(program_id, switch2));
    };
    if (base_exefs) {
        write_exefs(root / "base/exefs", base_switch2 ? edition_program : legacy_program,
                    base_switch2);
    } else {
        fs::create_directories(root / "base/exefs");
    }
    Put(root / "base/romfs/base.bin", "base");
    write_exefs(root / "updates/65536/exefs", update_switch2 ? edition_program : legacy_program,
                update_switch2);
    Put(root / "updates/65536/romfs/update.bin", "update");
    const auto archive = t.path / "Game.nup";
    REQUIRE(FileSys::Nup::PackDump(root, archive) == FileSys::Nup::PackResult::Success);

    FileSys::RealVfsFilesystem vfs;
    Loader::AppLoader_NUP loader{vfs.OpenFile(archive.string(), FileSys::OpenMode::Read)};
    FileSys::ProgramMetadata metadata;
    REQUIRE(loader.ReadProgramMetadata(metadata) == Loader::ResultStatus::Success);
    CHECK(metadata.IsSwitch2());
    CHECK(metadata.GetTitleID() == edition_program);
    u64 program_id{};
    REQUIRE(loader.ReadProgramId(program_id) == Loader::ResultStatus::Success);
    CHECK(program_id == edition_program);
    for (const std::size_t index : {0, 1, 2}) {
        CAPTURE(index, base_switch2, base_exefs);
        Loader::AppLoader_NUP selected{vfs.OpenFile(archive.string(), FileSys::OpenMode::Read),
                                       index};
        if (index == 2 || (!base_exefs && index == 0)) {
            CHECK(selected.ReadProgramId(program_id) != Loader::ResultStatus::Success);
            continue;
        }
        REQUIRE(selected.ReadProgramMetadata(metadata) == Loader::ResultStatus::Success);
        CHECK(metadata.GetTitleID() == (index == 1 ? edition_program : legacy_program));
        REQUIRE(selected.ReadProgramId(program_id) == Loader::ResultStatus::Success);
        CHECK(program_id == metadata.GetTitleID());
    }
}

TEST_CASE("PackDump preserves control metadata owned by an update", "[nup][nup-update-control]") {
    TempDir tmp;
    const auto root = tmp.path / "Game";
    const auto update = root / "updates/65536";
    Put(root / "base/exefs/main", "base main");
    Put(root / "base/exefs/main.npdm", Npdm(TitleId));
    Put(root / "base/romfs/shared.bin", "base");
    Put(update / "romfs/shared.bin", "update");

    FileSys::NACP source;
    source.raw.save_data_owner_id = TitleId;
    source.raw.supported_languages = FileSys::SupportedLanguage::AmericanEnglish;
    const auto base = source.GetRawBytes();
    Put(root / "base/control.nacp", {reinterpret_cast<const char*>(base.data()), base.size()});

    source.raw.save_data_owner_id = TitleId + 1;
    source.raw.supported_languages = FileSys::SupportedLanguage::Japanese;
    const auto patched = source.GetRawBytes();
    const std::string_view patched_bytes{reinterpret_cast<const char*>(patched.data()),
                                         patched.size()};
    const std::vector<u8>* expected = &patched;
    SECTION("Executable update has its own control") {
        Put(update / "exefs/main", "update main");
        Put(update / "exefs/main.npdm", Npdm(TitleId));
        Put(update / "exefs/control.nacp", patched_bytes);
    }
    SECTION("RomFS-only update has its own control") {
        Put(update / "control.nacp", patched_bytes);
    }
    SECTION("An ancestor's control does not belong to the update") {
        Put(update / "exefs/main", "update main");
        Put(update / "exefs/main.npdm", Npdm(TitleId));
        Put(root / "updates/control.nacp", patched_bytes);
        expected = &base;
    }

    const auto archive = tmp.path / "Game.nup";
    REQUIRE(FileSys::Nup::PackDump(root, archive) == FileSys::Nup::PackResult::Success);
    FileSys::RealVfsFilesystem vfs;
    const auto file = vfs.OpenFile(archive.string(), FileSys::OpenMode::Read);
    Loader::AppLoader_NUP loader{file};
    FileSys::NACP control;
    REQUIRE(loader.ReadControlData(control) == Loader::ResultStatus::Success);
    CHECK(control.GetRawBytes() == *expected);

    NupContainer parsed{file};
    REQUIRE(parsed.GetStatus() == Loader::ResultStatus::Success);
    REQUIRE(parsed.GetPackages().size() == 2);
    CHECK(parsed.GetPackages()[0].nacp == base);
    if (expected == &base) {
        CHECK(parsed.GetPackages()[1].nacp.empty());
    } else {
        CHECK(parsed.GetPackages()[1].nacp == patched);
    }
}

TEST_CASE("Home Menu selects native NUP programs and preserves registered content",
          "[home-menu][nup]") {
    TempDir t;
    constexpr u64 legacy_id = 0x0100ABCD00010000ULL;
    constexpr u64 edition_id = TitleId + 1;
    constexpr u64 system_id = 0x0400000000001000ULL;
    const auto root = t.path / "Game";
    const auto archive = t.path / "Game.nup";
    bool native = true;
    SECTION("Switch 2 edition") {
        Put(root / "exefs/main.npdm", BootNpdm(edition_id, true));
    }
    SECTION("Switch 1 dump") {
        native = false;
        Put(root / "exefs/main.npdm", BootNpdm(legacy_id, false));
    }
    Put(root / "exefs/main", "main");
    Put(root / "romfs/file", "romfs");
    FileSys::NACP control;
    control.raw.save_data_owner_id = legacy_id;
    const auto bytes = control.GetRawBytes();
    Put(root / "control/Acd_1/control.nacp",
        std::string_view{reinterpret_cast<const char*>(bytes.data()), bytes.size()});
    Put(root / "control/Acd_1/icon_AmericanEnglish.dat", "native icon");
    REQUIRE(FileSys::Nup::PackDump(root, archive) == FileSys::Nup::PackResult::Success);

    Core::System system;
    FileSys::ManualContentProvider manual;
    FileSys::ManualContentProvider installed;
    FileSys::ManualContentProvider sd;
    auto& content = system.GetContentProviderUnion();
    content.SetSlot(FileSys::ContentProviderUnionSlot::FrontendManual, &manual);
    content.SetSlot(FileSys::ContentProviderUnionSlot::UserNAND, &installed);
    content.SetSlot(FileSys::ContentProviderUnionSlot::SDMC, &sd);
    const auto registered = std::make_shared<FileSys::VectorVfsFile>();
    installed.AddEntry(FileSys::TitleType::Application, FileSys::ContentRecordType::Program,
                       0, registered);
    installed.AddEntry(FileSys::TitleType::Application, FileSys::ContentRecordType::Program,
                       legacy_id, registered);
    installed.AddEntry(FileSys::TitleType::SystemProgram, FileSys::ContentRecordType::Program,
                       system_id, registered);
    manual.AddEntry(FileSys::TitleType::Application, FileSys::ContentRecordType::Program,
                    system_id, registered);
    manual.AddEntry(FileSys::TitleType::Application, FileSys::ContentRecordType::Program,
                    0x0100000000001000ULL, registered);
    CHECK(manual.HasEntry(system_id, FileSys::ContentRecordType::Program));
    CHECK(manual.HasEntry(0x0100000000001000ULL, FileSys::ContentRecordType::Program));
    installed.AddEntry(FileSys::TitleType::Application, FileSys::ContentRecordType::Program,
                       legacy_id + 1, registered);
    installed.AddEntry(FileSys::TitleType::Update, FileSys::ContentRecordType::Program,
                       FileSys::GetUpdateTitleID(legacy_id), registered);
    installed.AddEntry(FileSys::TitleType::Application, FileSys::ContentRecordType::Control,
                       TitleId, registered);
    sd.AddEntry(FileSys::TitleType::Application, FileSys::ContentRecordType::Program,
                legacy_id, registered);

    FileSys::RealVfsFilesystem vfs;
    const auto file = vfs.OpenFile(archive.string(), FileSys::OpenMode::Read);
    REQUIRE(file);
    const auto loader = Loader::GetLoader(system, file);
    REQUIRE(loader);
    const auto zero_root = t.path / "ZeroId";
    Put(zero_root / "main", "main");
    Put(zero_root / "main.npdm", BootNpdm(0, true));
    const auto zero_file = vfs.OpenFile((zero_root / "main").string(), FileSys::OpenMode::Read);
    REQUIRE(zero_file);
    const auto zero_loader = Loader::GetLoader(system, zero_file);
    REQUIRE(zero_loader);
    u64 zero_id = 1;
    REQUIRE(zero_loader->ReadProgramId(zero_id) == Loader::ResultStatus::Success);
    REQUIRE(zero_id == 0);
    FileSys::ProgramMetadata zero_metadata;
    REQUIRE(zero_loader->ReadProgramMetadata(zero_metadata) == Loader::ResultStatus::Success);
    REQUIRE(zero_metadata.IsSwitch2());
    manual.RegisterApplicationFile(*zero_loader, zero_file);
    CHECK_FALSE(manual.GetApplicationFile(0));

    manual.RegisterApplicationFile(*loader, file);
    CHECK(content.ListApplicationIds() ==
          (native ? std::vector<u64>{legacy_id, edition_id} : std::vector<u64>{legacy_id}));
    CHECK(content.GetApplicationProgram(legacy_id).slot == FileSys::ContentProviderUnionSlot::UserNAND);
    CHECK(content.GetApplicationProgram(legacy_id).file == registered);
    CHECK_FALSE(content.HasEntry(edition_id, FileSys::ContentRecordType::Program));

    const auto selection = content.GetApplicationProgram(edition_id);
    CHECK(selection.loader_backed == native);
    if (!native) {
        CHECK_FALSE(selection.file);
        return;
    }

    CHECK(selection.slot == FileSys::ContentProviderUnionSlot::FrontendManual);
    REQUIRE(selection.file == file);
    auto selected = Loader::GetLoader(system, selection.file, edition_id);
    REQUIRE(selected);
    CHECK(selected->GetFileType() == Loader::FileType::NUP);
    FileSys::ProgramMetadata metadata;
    REQUIRE(selected->ReadProgramMetadata(metadata) == Loader::ResultStatus::Success);
    CHECK(metadata.IsSwitch2());
    CHECK(metadata.GetTitleID() == edition_id);
    const auto menu_control = FileSys::PatchManager::GetApplicationControlMetadata(system, edition_id);
    REQUIRE(menu_control.first);
    CHECK(menu_control.first->GetTitleId() == legacy_id);
    REQUIRE(menu_control.second);
    CHECK(Read(menu_control.second) == "native icon");

    sd.AddEntry(FileSys::TitleType::Application, FileSys::ContentRecordType::Program,
                edition_id, registered);
    const auto installed_selection = content.GetApplicationProgram(edition_id);
    CHECK_FALSE(installed_selection.loader_backed);
    CHECK(installed_selection.slot == FileSys::ContentProviderUnionSlot::SDMC);
    CHECK(installed_selection.file == registered);

    FileSys::ManualContentProvider previous;
    manual.SwapEntries(previous);
    CHECK_FALSE(manual.GetApplicationFile(edition_id));
    manual.SwapEntries(previous);
    CHECK(manual.GetApplicationFile(edition_id) == file);
    manual.ClearAllEntries();
    CHECK(content.ListApplicationIds() == std::vector<u64>{legacy_id});
    sd.AddEntry(FileSys::TitleType::Application, FileSys::ContentRecordType::Meta,
                edition_id, registered);
    CHECK((content.ListApplicationIds() == std::vector<u64>{legacy_id, edition_id}));
}

TEST_CASE("Home Menu uses every byte of each icon request title ID", "[home-menu]") {
    constexpr std::array<u64, 2> ids{0x0400D4201C6EA000ULL, 0x01007EF00011E000ULL};
    const auto bytes = std::span{reinterpret_cast<const u8*>(ids.data()), sizeof(ids)};
    CHECK((Service::NS::DecodeApplicationIds(bytes) == std::vector<u64>{ids[0], ids[1]}));
}

namespace {

std::vector<u8> NoisyJpeg(int width, int height, int quality) {
    std::vector<u8> pixels(width * height * 3);
    std::mt19937 random{165};
    for (auto& pixel : pixels) {
        pixel = static_cast<u8>(random());
    }
    std::vector<u8> jpeg;
    REQUIRE(stbi_write_jpg_to_func(
        [](void* context, void* data, int size) {
            auto* out = static_cast<std::vector<u8>*>(context);
            out->insert(out->end(), static_cast<u8*>(data), static_cast<u8*>(data) + size);
        },
        &jpeg, width, height, 3, pixels.data(), quality));
    return jpeg;
}

std::pair<int, int> DecodedJpegDimensions(std::span<const u8> jpeg) {
    REQUIRE(jpeg.size() >= 4);
    CHECK(jpeg[0] == 0xFF);
    CHECK(jpeg[1] == 0xD8);
    CHECK(jpeg[jpeg.size() - 2] == 0xFF);
    CHECK(jpeg[jpeg.size() - 1] == 0xD9);
    int width = 0, height = 0, channels = 0;
    auto* pixels = stbi_load_from_memory(jpeg.data(), static_cast<int>(jpeg.size()), &width,
                                         &height, &channels, STBI_rgb);
    REQUIRE(pixels != nullptr);
    stbi_image_free(pixels);
    return {width, height};
}

}

TEST_CASE("Home Menu re-encodes application icons that overflow the icon area", "[home-menu]") {
    constexpr std::size_t switch1_icon_area = 102400;
    const auto icon = NoisyJpeg(1024, 1024, 90);
    REQUIRE(icon.size() > switch1_icon_area);

    auto fitting = icon;
    Service::NS::FitControlIcon(fitting, icon.size(), 0);
    CHECK(fitting == icon);

    auto overflowing = icon;
    Service::NS::FitControlIcon(overflowing, switch1_icon_area, 0);
    CHECK(overflowing.size() <= switch1_icon_area);
    CHECK(DecodedJpegDimensions(overflowing) == std::pair{256, 256});

    auto profile = icon;
    Service::NS::FitControlIcon(profile, icon.size(), 1);
    CHECK(DecodedJpegDimensions(profile) == std::pair{174, 174});

    const auto target_size = NoisyJpeg(256, 256, 100);
    REQUIRE(target_size.size() > switch1_icon_area);
    auto same_dimensions = target_size;
    Service::NS::FitControlIcon(same_dimensions, switch1_icon_area, 0);
    CHECK(same_dimensions.size() <= switch1_icon_area);
    CHECK(DecodedJpegDimensions(same_dimensions) == std::pair{256, 256});

    const auto profile_size = NoisyJpeg(174, 174, 100);
    auto fitting_profile = profile_size;
    Service::NS::FitControlIcon(fitting_profile, profile_size.size(), 1);
    CHECK(fitting_profile == profile_size);
    auto overflowing_profile = profile_size;
    Service::NS::FitControlIcon(overflowing_profile, profile_size.size() - 1, 1);
    CHECK(overflowing_profile.size() < profile_size.size());
    CHECK(DecodedJpegDimensions(overflowing_profile) == std::pair{174, 174});
    auto narrow_profile = NoisyJpeg(174, 100, 90);
    Service::NS::FitControlIcon(narrow_profile, narrow_profile.size(), 1);
    CHECK(DecodedJpegDimensions(narrow_profile) == std::pair{174, 174});

    auto unfittable = icon;
    Service::NS::FitControlIcon(unfittable, 100, 0);
    CHECK(unfittable.empty());

    const std::vector<u8> garbage(64, 0x5A);
    auto fitting_garbage = garbage;
    Service::NS::FitControlIcon(fitting_garbage, garbage.size(), 1);
    CHECK(fitting_garbage == garbage);
    auto overflowing_garbage = garbage;
    Service::NS::FitControlIcon(overflowing_garbage, garbage.size() - 1, 0);
    CHECK(overflowing_garbage.empty());
}

TEST_CASE("Home button hands a separately launched game back to the Home Menu", "[home-menu]") {
    using Service::AM::SystemButtonType;
    Core::System system;
    Service::AM::WindowSystem window{system};
    CHECK_FALSE(system.RequestHomeMenuReturn());
    window.OnSystemButtonPress(SystemButtonType::HomeButtonShortPressing);

    int returns = 0;
    system.RegisterHomeMenuReturnCallback([&returns] { ++returns; });
    window.OnSystemButtonPress(SystemButtonType::HomeButtonLongPressing);
    window.OnSystemButtonPress(SystemButtonType::CaptureButtonShortPressing);
    CHECK(returns == 0);
    window.OnSystemButtonPress(SystemButtonType::HomeButtonShortPressing);
    CHECK(returns == 1);
    CHECK(system.RequestHomeMenuReturn());
    CHECK(returns == 2);
}

TEST_CASE("Home Menu launch ownership survives child and same-title relaunch", "[home-menu][nup]") {
    using namespace Service::AM;
    ScopedSystemTestContext environment;
    TempDir t;
    using Common::FS::EdenPath;
    const auto cache_dir = t.path / "cache";
    const auto missing_cache = t.path / "missing-cache";
    REQUIRE(fs::create_directory(cache_dir));
    const auto previous_cache =
        Common::FS::ExchangeEdenPathMapping(EdenPath::CacheDir, missing_cache);
    SCOPE_EXIT { Common::FS::ExchangeEdenPathMapping(EdenPath::CacheDir, previous_cache); };
    {
        const auto missing_mapping =
            Common::FS::ExchangeEdenPathMapping(EdenPath::CacheDir, cache_dir);
        SCOPE_EXIT { Common::FS::ExchangeEdenPathMapping(EdenPath::CacheDir, missing_mapping); };
        CHECK(Common::FS::GetEdenPath(EdenPath::CacheDir) == cache_dir);
    }
    CHECK(Common::FS::GetEdenPath(EdenPath::CacheDir) == missing_cache);
    CHECK_FALSE(fs::exists(missing_cache));
    Common::FS::SetEdenPath(EdenPath::CacheDir, cache_dir);
    CHECK(Core::LaunchTimestampCache::GetLaunchCount(TitleId) == 0);

    const bool previous_switch2 = Settings::CurrentProgramIsSwitch2();
    const u64 previous_counter = Common::g_wall_clock.GetGuestCNTFRQ();
    Settings::SetCurrentProgramIsSwitch2(true);
    Common::g_wall_clock.SetGuestCNTFRQ(Common::WallClock::Switch2CNTFRQ);
    SCOPE_EXIT {
        Settings::SetCurrentProgramIsSwitch2(previous_switch2);
        Common::g_wall_clock.SetGuestCNTFRQ(previous_counter);
    };
    constexpr u64 qlaunch_id = 0x0400000000001000ULL;
    constexpr u64 child_id = 0x0400000000001003ULL;
    constexpr u64 legacy_id = 0x0100ABCD00018000ULL;
    constexpr u64 addon_id = TitleId + 0x1001;
    const auto nso = RunnableNso();
    const auto write_program = [&](const fs::path& path, u64 id, bool native, u32 stack = 0x4000) {
        const auto npdm = RunnableNpdm(id, native, stack);
        Put(path / "exefs/main.npdm", npdm);
        Put(path / "exefs/main", nso);
        Put(path / "romfs/file", "romfs");
    };
    const auto write_control = [](const fs::path& path, bool locked, u64 dlc,
                                  std::string_view version) {
        FileSys::NACP control;
        control.raw.user_account_switch_lock = locked;
        control.raw.dlc_base_title_id = dlc;
        std::copy(version.begin(), version.end(), control.raw.version_string.begin());
        const auto bytes = control.GetRawBytes();
        Put(path, std::string_view{reinterpret_cast<const char*>(bytes.data()), bytes.size()});
    };
    const auto game = t.path / "Game";
    const auto archive = t.path / "Game.nup";
    write_program(game / "base", TitleId, true);
    write_program(game / "updates/65536", TitleId, true);
    write_control(game / "base/control/Acd_1/control.nacp", true, TitleId + 0x1000, "1.0.0");
    write_control(game / "updates/65536/control/Acd_1/control.nacp", true, TitleId + 0x1000,
                  "2.0.0");
    Put(game / "base/control/Acd_1/icon_AmericanEnglish.dat", "nup-icon");
    Put(game / "dlc/0400ABCD00011001/0/romfs/addon", "addon");
    REQUIRE(FileSys::Nup::PackDump(game, archive) == FileSys::Nup::PackResult::Success);
    write_program(t.path / "Home", qlaunch_id, true);
    write_program(t.path / "Child", child_id, true);
    write_program(t.path / "Legacy", legacy_id, false);
    constexpr u64 failed_id = TitleId + 0x4000;
    write_program(t.path / "Failed", failed_id, true, 0xFFFFF000);
    constexpr u64 loose_id = TitleId + 0x2001;
    write_program(t.path / "Loose", loose_id, true);
    write_control(t.path / "Loose/control/Acd_1/control.nacp", false, 0, "3.0.0");
    Put(t.path / "Loose/control/Acd_1/icon_AmericanEnglish.dat", "loose-icon");

    FileSys::RealVfsFilesystem vfs;
    Core::System system;
    system.Initialize();
    auto& kernel = system.Kernel();
    Kernel::KThread bootstrap{kernel};
    REQUIRE(Kernel::KThread::InitializeDummyThread(system, &bootstrap, nullptr).IsSuccess());
    kernel.SetCurrentEmuThread(&bootstrap);
    kernel.Initialize();
    SCOPE_EXIT {
        system.CoreTiming().ClearPendingEvents();
        kernel.Shutdown();
        kernel.SetCurrentEmuThread(nullptr);
        kernel.UnregisterKernelObject(&bootstrap);
    };
    FileSys::ManualContentProvider manual;
    FileSys::ManualContentProvider installed;
    system.RegisterContentProvider(FileSys::ContentProviderUnionSlot::FrontendManual, &manual);
    system.RegisterContentProvider(FileSys::ContentProviderUnionSlot::UserNAND, &installed);
    const auto open = [&](const fs::path& path) {
        return vfs.OpenFile(path.string(), FileSys::OpenMode::Read);
    };
    const auto create = [&](const FileSys::VirtualFile& file, u64 id,
                            std::optional<FileSys::ContentProviderUnionSlot> slot = std::nullopt) {
        std::vector<u8> raw;
        std::unique_ptr<Loader::AppLoader> loader;
        Loader::ResultStatus result{};
        return CreateApplicationProcess(raw, loader, result, system, file, id, 0, slot);
    };

    const auto finish_guest_threads = [&](Service::Process& process) {
        if (!process.IsInitialized()) {
            return;
        }
        std::list<Kernel::KScopedAutoObject<Kernel::KThread>> threads;
        {
            auto& owner = *process.GetHandle();
            Kernel::KScopedLightLock lock{owner.GetListLock()};
            for (auto& thread : owner.GetThreadList()) {
                if (thread.GetState() != Kernel::ThreadState::Terminated) {
                    threads.emplace_back(kernel, &thread);
                }
            }
        }
        for (auto& thread : threads) {
            thread->SetState(kernel, Kernel::ThreadState::Terminated);
            thread->DoWorkerTaskImpl(kernel);
            process.GetHandle()->DecrementRunningThreadCount(kernel);
        }
    };

    const FrontendAppletParameters home_params{.program_id = qlaunch_id, .applet_id = AppletId::QLaunch,
                                              .applet_type = AppletType::LibraryApplet};
    CHECK_FALSE(home_params.IsGameLaunch());
    const FrontendAppletParameters game_params{.applet_type = AppletType::Application};
    CHECK(game_params.IsGameLaunch());
    constexpr u64 switch1_qlaunch_id = u64(AppletProgramId::QLaunch);
    const FrontendAppletParameters switch1_home_params{.program_id = switch1_qlaunch_id,
                                                       .applet_id = AppletId::QLaunch,
                                                       .applet_type = AppletType::LibraryApplet};
    const FrontendAppletParameters switch1_starter_params{.program_id = switch1_qlaunch_id,
                                                          .applet_id = AppletId::Starter,
                                                          .applet_type = AppletType::LibraryApplet};
    CHECK(switch1_home_params.IsSwitch1HomeMenu());
    CHECK_FALSE(home_params.IsSwitch1HomeMenu());
    CHECK_FALSE(switch1_starter_params.IsSwitch1HomeMenu());
    CHECK_FALSE(game_params.IsSwitch1HomeMenu());

    {
        WindowSystem direct_window{system};
        system.RegisterExitCallback([] {});
        auto direct_process = create(open(t.path / "Legacy/exefs/main"), legacy_id);
        REQUIRE(direct_process);
        auto direct = std::make_shared<Applet>(system, std::move(direct_process), true);
        direct->applet_id = AppletId::Application;
        auto* const handle = direct->process->GetHandle();
        const auto pid = handle->GetProcessId();
        const auto entry = GetInteger(handle->GetEntryPoint());
        direct_window.TrackApplet(direct, true);
        REQUIRE(direct->process->Run());

        Core::Memory::CheatProcessMetadata metadata{};
        metadata.process_id = pid;
        metadata.main_nso_extents = {.base = entry, .size = sizeof(u32)};
        Core::Memory::StandardVmCallbacks tick_consumer{system, metadata};
        u32 instruction{};
        tick_consumer.MemoryReadUnsafe(entry, &instruction, sizeof(instruction));
        REQUIRE(instruction == 0x14000000);

        finish_guest_threads(*direct->process);
        std::weak_ptr<Applet> retained = direct;
        direct.reset();
        direct_window.Update();
        REQUIRE(direct_window.GetMainApplet() == nullptr);
        REQUIRE_FALSE(retained.expired());
        REQUIRE(kernel.ApplicationProcess() == handle);
        REQUIRE(kernel.GetProcessByProcessId(pid).GetPointerUnsafe() == handle);
        instruction = 0;
        tick_consumer.MemoryReadUnsafe(entry, &instruction, sizeof(instruction));
        CHECK(instruction == 0x14000000);
    }
    kernel.SetApplicationProcess(nullptr);
    system.RegisterExitCallback({});

    for (const bool with_overlay : {false, true}) {
        for (const bool returns_to_home_menu : {false, true}) {
            for (const bool exits_at_startup : {false, true}) {
                CAPTURE(with_overlay, returns_to_home_menu, exits_at_startup);
                WindowSystem lifecycle_window{system};
                int exits = 0;
                system.RegisterExitCallback({});
                system.RegisterHomeMenuReturnCallback(nullptr);
                std::shared_ptr<Applet> overlay;
                std::shared_ptr<Applet> game_applet;
                SCOPE_EXIT {
                    for (const auto& applet : {overlay, game_applet}) {
                        if (applet) {
                            finish_guest_threads(*applet->process);
                        }
                    }
                    kernel.SetApplicationProcess(nullptr);
                };
                if (with_overlay) {
                    auto overlay_process = create(open(t.path / "Child/exefs/main"), child_id);
                    REQUIRE(overlay_process);
                    REQUIRE(overlay_process->Run());
                    overlay = std::make_shared<Applet>(system, std::move(overlay_process), false);
                    overlay->applet_id = AppletId::OverlayDisplay;
                    lifecycle_window.TrackApplet(overlay, false);
                }
                auto game_process = create(open(t.path / "Legacy/exefs/main"), legacy_id);
                REQUIRE(game_process);
                game_applet = std::make_shared<Applet>(system, std::move(game_process), true);
                game_applet->applet_id = AppletId::Application;
                lifecycle_window.TrackApplet(game_applet, true);
                system.StartFrontendSession(
                    {
                        .exit = [&exits] { ++exits; },
                        .home_menu_return = returns_to_home_menu
                                                ? Core::System::HomeMenuReturnCallback{[] {}}
                                                : nullptr,
                    },
                    [&] {
                        REQUIRE(game_applet->process->Run());
                        if (exits_at_startup) {
                            finish_guest_threads(*game_applet->process);
                        }
                        lifecycle_window.Update();
                    });
                if (!exits_at_startup) {
                    CHECK(exits == 0);
                    finish_guest_threads(*game_applet->process);
                    lifecycle_window.Update();
                }
                CHECK(exits == (with_overlay && !returns_to_home_menu ? 0 : 1));
                CHECK(lifecycle_window.GetOverlayDisplayApplet() == overlay);
            }
        }
    }
    system.RegisterExitCallback({});
    system.RegisterHomeMenuReturnCallback({});

    const auto mixed_game_path = t.path / "Loose/exefs" / archive.filename();
    REQUIRE(fs::copy_file(archive, mixed_game_path));
    const auto host_file = Core::GetGameFileFromPath(system.GetFilesystem(), mixed_game_path.string());
    REQUIRE(host_file);
    CHECK(Loader::IdentifyFile(host_file) == Loader::FileType::NUP);
    auto loader = Loader::GetLoader(system, host_file);
    REQUIRE(loader);
    manual.RegisterApplicationFile(*loader, host_file);
    const auto source = system.GetContentProviderUnion().GetApplicationProgram(TitleId);
    REQUIRE(source.file == host_file);
    CHECK(source.loader_backed);

    const auto loose = open(t.path / "Home/exefs/main");
    REQUIRE(loose);
    auto loose_loader = Loader::GetLoader(system, loose);
    REQUIRE(loose_loader);
    REQUIRE(loose_loader->GetFileType() == Loader::FileType::DeconstructedRomDirectory);
    FileSys::ProgramMetadata metadata;
    REQUIRE(loose_loader->ReadProgramMetadata(metadata) == Loader::ResultStatus::Success);
    CHECK(metadata.IsSwitch2());
    auto home_process = create(loose, qlaunch_id);
    REQUIRE(home_process);
    REQUIRE(home_process->Run());
    auto home_applet = std::make_shared<Applet>(system, std::move(home_process), false);
    const auto& home = home_applet->process;
    SCOPE_EXIT { finish_guest_threads(*home); };
    {
        WindowSystem overlay_window{system};
        auto pending_process = create(open(t.path / "Loose/exefs/main"), loose_id);
        REQUIRE(pending_process);
        auto pending_overlay_case = std::make_shared<Applet>(system, std::move(pending_process), true);
        pending_overlay_case->applet_id = AppletId::Application;
        pending_overlay_case->owned_by_application_creator = true;
        home_applet->applet_id = AppletId::OverlayDisplay;
        kernel.SetApplicationProcess(pending_overlay_case->process->GetHandle());
        overlay_window.TrackApplet(home_applet, false);
        REQUIRE(kernel.ApplicationProcess() == pending_overlay_case->process->GetHandle());

        overlay_window.TrackApplet(pending_overlay_case, true, true);
        REQUIRE(kernel.ApplicationProcess() == pending_overlay_case->process->GetHandle());
        REQUIRE(overlay_window.CancelPendingApplication(*pending_overlay_case));
        CHECK_FALSE(pending_overlay_case->process->IsInitialized());
        CHECK(kernel.ApplicationProcess() == home_applet->process->GetHandle());
        CHECK(overlay_window.GetOverlayDisplayApplet() == home_applet);
    }
    home_applet->applet_id = AppletId::QLaunch;
    home_applet->program_id = qlaunch_id;
    WindowSystem window{system};
    window.TrackApplet(home_applet, false);

    std::optional<std::jthread> ipc_server_thread;
    Service::ServerManager ipc_server{system};
    ipc_server_thread.emplace(
        kernel.RunOnHostCoreProcess("home-menu-test", [&] { ipc_server.LoopProcess(); }));

    const auto positive_loose = open(t.path / "Loose/exefs/main");
    auto positive_loader = Loader::GetLoader(system, positive_loose);
    REQUIRE(positive_loader);
    manual.RegisterApplicationFile(*positive_loader, positive_loose);
    CHECK(system.GetContentProviderUnion().GetApplicationProgram(loose_id).file == positive_loose);

    {
        auto& owner = *home->GetHandle();
        Kernel::KThread client{kernel};
        Kernel::KAutoObject::Create(&client);
        REQUIRE(Kernel::KThread::InitializeDummyThread(system, &client, &owner).IsSuccess());
        kernel.SetCurrentEmuThread(&client);
        SCOPE_EXIT {
            kernel.SetCurrentEmuThread(&bootstrap);
            owner.UnregisterThread(kernel, &client);
            owner.Close(kernel);
            kernel.UnregisterKernelObject(&client);
        };
        Kernel::KProcessAddress heap{};
        REQUIRE(owner.GetPageTable().SetHeapSize(&heap, 0x200000).IsSuccess());
        Kernel::Handle transfer{};
        REQUIRE(Kernel::Svc::CreateTransferMemory64(system, &transfer, GetInteger(heap), 0x1000,
                                                   Kernel::Svc::MemoryPermission::ReadWrite)
                    .IsSuccess());
        SCOPE_EXIT { owner.GetHandleTable().Remove(kernel, transfer); };

        std::array<u64, 3> ids{TitleId, loose_id, child_id};
        auto& memory = owner.GetMemory();
        const auto ids_addr = heap + 0x1000;
        memory.WriteBlock(ids_addr, ids.data(), sizeof(ids));

        auto manager = std::make_shared<Service::SessionRequestManager>(kernel, ipc_server);
        std::array<u32_le, IPC::COMMAND_BUFFER_LENGTH> words{};
        IPC::CommandHeader header{};
        header.type.Assign(IPC::CommandType::Request);
        header.enable_handle_descriptor.Assign(1);
        header.num_buf_a_descriptors.Assign(1);
        header.data_size.Assign(6);
        IPC::HandleDescriptorHeader handles{};
        handles.num_handles_to_copy.Assign(1);
        IPC::BufferDescriptorABW buffer{};
        buffer.address_bits_0_31 = static_cast<u32>(GetInteger(ids_addr));
        buffer.address_bits_32_35.Assign(static_cast<u32>(GetInteger(ids_addr) >> 32) & 0xF);
        buffer.address_bits_36_38.Assign(static_cast<u32>(GetInteger(ids_addr) >> 36) & 0x7);
        buffer.size_bits_0_31 = sizeof(ids);
        std::memcpy(words.data(), &header, sizeof(header));
        std::memcpy(words.data() + 2, &handles, sizeof(handles));
        words[3] = transfer;
        std::memcpy(words.data() + 4, &buffer, sizeof(buffer));
        words[8] = Common::MakeMagic('S', 'F', 'C', 'I');
        words[10] = 10;
        Service::HLERequestContext request{kernel, memory, nullptr, &client};
        request.SetSessionRequestManager(manager);
        REQUIRE(request.PopulateFromIncomingCommandBuffer(words.data()).IsSuccess());
        manager->ConvertToDomain();
        Service::NS::IReadOnlyApplicationControlDataInterface control_data{system};
        control_data.InvokeRequest(request);

        std::array<u64, 4> sizes{};
        memory.ReadBlock(heap, sizes.data(), sizeof(sizes));
        CHECK((sizes == std::array<u64, 4>{3, 8, 10, 0}));
        std::array<char, 18> icons{};
        memory.ReadBlock(heap + sizeof(sizes), icons.data(), icons.size());
        CHECK(std::string_view(icons.data(), icons.size()) == "nup-iconloose-icon");

        const auto loose_icon_path = t.path / "Loose/control/Acd_1/icon_AmericanEnglish.dat";
        const auto large_icon = NoisyJpeg(256, 256, 100);
        constexpr std::size_t switch1_icon_area = 102400;
        REQUIRE(large_icon.size() > switch1_icon_area);
        Put(loose_icon_path, std::string_view{reinterpret_cast<const char*>(large_icon.data()),
                                              large_icon.size()});
        SCOPE_EXIT { Put(loose_icon_path, "loose-icon"); };
        const auto reply_addr = heap + 0x10000;
        constexpr std::size_t nacp_size = sizeof(FileSys::RawNACP);
        constexpr std::size_t reply_size = nacp_size + switch1_icon_area;
        const auto control_reply = [&](u32 command, u8 flag1) {
            std::vector<u8> poison(reply_size, 0xCC);
            memory.WriteBlock(reply_addr, poison.data(), poison.size());
            std::array<u32_le, IPC::COMMAND_BUFFER_LENGTH> request_words{};
            IPC::CommandHeader control_header{};
            control_header.type.Assign(IPC::CommandType::Request);
            control_header.num_buf_b_descriptors.Assign(1);
            control_header.data_size.Assign(16);
            IPC::BufferDescriptorABW out{};
            out.address_bits_0_31 = static_cast<u32>(GetInteger(reply_addr));
            out.address_bits_32_35.Assign(static_cast<u32>(GetInteger(reply_addr) >> 32) & 0xF);
            out.address_bits_36_38.Assign(static_cast<u32>(GetInteger(reply_addr) >> 36) & 0x7);
            out.size_bits_0_31 = static_cast<u32>(reply_size);
            std::memcpy(request_words.data(), &control_header, sizeof(control_header));
            std::memcpy(request_words.data() + 2, &out, sizeof(out));
            request_words[8] = Common::MakeMagic('S', 'F', 'C', 'I');
            request_words[10] = command;
            request_words[12] = u32{flag1} << 8;
            std::memcpy(request_words.data() + 14, &loose_id, sizeof(loose_id));
            auto control_manager =
                std::make_shared<Service::SessionRequestManager>(kernel, ipc_server);
            Service::HLERequestContext control_request{kernel, memory, nullptr, &client};
            control_request.SetSessionRequestManager(control_manager);
            REQUIRE(control_request.PopulateFromIncomingCommandBuffer(request_words.data())
                        .IsSuccess());
            control_data.InvokeRequest(control_request);
            const auto* reply_words = control_request.CommandBuffer();
            REQUIRE(reply_words[6] == ResultSuccess.raw);
            const u64 reported = command == 5 ? reply_words[9] : reply_words[10];
            if (command == 5) {
                CHECK(reply_words[8] == flag1);
            } else {
                CHECK(reply_words[8] == 0x10001);
                CHECK(reply_words[9] == (flag1 == 1 ? 0x10001u : 0u));
            }
            REQUIRE(reported > nacp_size);
            REQUIRE(reported <= reply_size);
            std::vector<u8> reply(reply_size);
            memory.ReadBlock(reply_addr, reply.data(), reply.size());
            return DecodedJpegDimensions(std::span{reply}.subspan(nacp_size, reported - nacp_size));
        };
        for (const u32 command : {5u, 19u, 23u}) {
            CAPTURE(command);
            CHECK(control_reply(command, 0) == std::pair{256, 256});
            CHECK(control_reply(command, 1) == std::pair{174, 174});
        }
    }

    const auto call_accessor = [&](Service::ServiceFrameworkBase& accessor, u32 command,
                                   std::string* display = nullptr, u64 first_arg = 0,
                                   u64 second_arg = 0,
                                   std::shared_ptr<IApplicationAccessor>* created = nullptr) {
        Kernel::KThread client{kernel};
        Kernel::KAutoObject::Create(&client);
        auto& owner = *home->GetHandle();
        REQUIRE(Kernel::KThread::InitializeDummyThread(system, &client, &owner).IsSuccess());
        SCOPE_EXIT {
            owner.UnregisterThread(kernel, &client);
            owner.Close(kernel);
            kernel.UnregisterKernelObject(&client);
        };
        auto manager = std::make_shared<Service::SessionRequestManager>(kernel, ipc_server);
        std::array<u32_le, IPC::COMMAND_BUFFER_LENGTH> words{};
        IPC::CommandHeader header{};
        header.type.Assign(IPC::CommandType::Request);
        header.data_size.Assign(10);
        std::memcpy(words.data(), &header, sizeof(header));
        words[4] = Common::MakeMagic('S', 'F', 'C', 'I');
        words[6] = command;
        std::memcpy(words.data() + 8, &first_arg, sizeof(first_arg));
        std::memcpy(words.data() + 10, &second_arg, sizeof(second_arg));
        auto* caller = &client;
        if (created) {
            for (auto& thread : owner.GetThreadList()) {
                if (thread.IsUserThread()) {
                    caller = &thread;
                    break;
                }
            }
            REQUIRE(caller != &client);
        }
        Service::HLERequestContext request{kernel, owner.GetMemory(), nullptr, caller};
        request.SetSessionRequestManager(manager);
        REQUIRE(request.PopulateFromIncomingCommandBuffer(words.data()).IsSuccess());
        if (created) {
            manager->ConvertToDomain();
        }
        accessor.InvokeRequest(request);
        if (created && request.CommandBuffer()[6] == ResultSuccess.raw) {
            REQUIRE(request.WriteToOutgoingCommandBuffer().IsSuccess());
            REQUIRE(manager->DomainHandlerCount() == 2);
            *created = request.GetDomainHandler<IApplicationAccessor>(1);
            REQUIRE(*created);
        }
        if (display && request.CommandBuffer()[6] == ResultSuccess.raw) {
            const auto* value = reinterpret_cast<const char*>(request.CommandBuffer() + 8);
            *display = std::string(value);
        }
        return u32(request.CommandBuffer()[6]);
    };

    const auto add_installed_control = [&](u64 id, std::string_view version) {
        installed.AddEntry(FileSys::TitleType::Application, FileSys::ContentRecordType::Control, id,
                           ControlNca(id, version));
    };

    add_installed_control(loose_id, "9.0.0");
    auto loose_process = create(positive_loose, loose_id);
    REQUIRE(loose_process);
    auto loose_applet = std::make_shared<Applet>(system, std::move(loose_process), true);
    IApplicationFunctions loose_functions{system, loose_applet};
    std::string display;
    REQUIRE(call_accessor(loose_functions, 23, &display) == ResultSuccess.raw);
    CHECK(display == "9.0.0");
    const auto loose_raw = system.GetProcessControlData(loose_applet->aruid.pid);
    REQUIRE(loose_raw);
    CHECK(loose_raw->GetVersionString() == "3.0.0");
    loose_applet->launch_file = positive_loose;
    REQUIRE(loose_applet->process->Run());
    SCOPE_EXIT {
        finish_guest_threads(*loose_applet->process);
    };
    std::optional<std::pair<std::size_t, u64>> loose_callback;
    system.RegisterExecuteProgramCallback(
        [&](std::size_t index, auto target) { loose_callback.emplace(index, target->id); });
    system.GetUserChannel() = {{0x42}};
    loose_applet->user_channel_launch_parameter = {{0x99}};
    const std::vector<std::vector<u8>> live_channel{{0x42}};
    for (const auto command : {12U, 120U}) {
        const auto target = FileSys::GetBaseTitleIDWithProgramIndex(loose_id, 2);
        const auto kind = static_cast<u64>(ProgramSpecifyKind::ExecuteProgram);
        REQUIRE(call_accessor(loose_functions, command, nullptr, command == 12 ? target : kind,
                              2) == ResultApplicationRecordNotFound.raw);
        CHECK_FALSE(loose_callback);
        CHECK(system.GetUserChannel() == live_channel);
        CHECK(loose_applet->process->IsRunning());
        CHECK(kernel.GetProcessByProcessId(loose_applet->aruid.pid).GetPointerUnsafe() ==
              loose_applet->process->GetHandle());
    }
    REQUIRE(call_accessor(loose_functions, 123) == ResultSuccess.raw);
    for (const auto command : {12U, 120U}) {
        loose_callback.reset();
        REQUIRE(call_accessor(
                    loose_functions, command, nullptr,
                    command == 12 ? 0 : static_cast<u64>(ProgramSpecifyKind::RestartProgram)) ==
                ResultSuccess.raw);
        REQUIRE(loose_callback);
        CHECK(loose_callback->first == 1);
        CHECK(loose_callback->second == loose_id);
        CHECK(system.GetUserChannel() == loose_applet->user_channel_launch_parameter);
    }
    system.RegisterExecuteProgramCallback({});
    finish_guest_threads(*loose_applet->process);
    loose_applet->process->Finalize();

    {
        FileSys::NACP nacp;
        constexpr std::string_view version = "5.4.3";
        std::copy(version.begin(), version.end(), nacp.raw.version_string.begin());
        const auto raw = nacp.GetRawBytes();
        constexpr std::size_t image_size = 0x3000;
        constexpr std::size_t asset_size = 0x38;
        std::string nro(image_size + asset_size, '\0');
        nro.replace(0x10, 4, "NRO0");
        SetLe(nro, 0x18, image_size, 4);
        for (u32 segment = 0; segment < 3; ++segment) {
            SetLe(nro, 0x20 + 8 * segment, 0x1000 * segment, 4);
            SetLe(nro, 0x24 + 8 * segment, 0x1000, 4);
        }
        nro.replace(image_size, 4, "ASET");
        SetLe(nro, image_size + 0x18, asset_size, 8);
        SetLe(nro, image_size + 0x20, raw.size(), 8);
        nro.append(reinterpret_cast<const char*>(raw.data()), raw.size());
        auto file = std::make_shared<FileSys::VectorVfsFile>(
            std::vector<u8>(nro.begin(), nro.end()), "Direct.nro");
        auto process = create(file, 0);
        REQUIRE(process);
        auto direct = std::make_shared<Applet>(system, std::move(process), true);
        IApplicationFunctions direct_functions{system, direct};
        REQUIRE(call_accessor(direct_functions, 23, &display) == ResultSuccess.raw);
        CHECK(display == version);
    }

    IApplicationCreator creator{system, home_applet, window};
    const auto create_accessor = [&](u64 id, u32 expected = ResultSuccess.raw) {
        std::shared_ptr<IApplicationAccessor> result;
        CHECK(call_accessor(creator, 0, nullptr, id, 0, &result) == expected);
        return result;
    };
    const auto failed_file = open(t.path / "Failed/exefs/main");
    installed.AddEntry(FileSys::TitleType::Application, FileSys::ContentRecordType::Program,
                       failed_id, failed_file);
    {
        Settings::SetCurrentProgramIsSwitch2(false);
        SCOPE_EXIT { Settings::SetCurrentProgramIsSwitch2(true); };
        std::vector<std::pair<u64, std::string>> new_sessions;
        CHECK_FALSE(system.LaunchFromHomeMenuInNewSession(TitleId, "unused"));
        CHECK_FALSE(create_accessor(TitleId, ResultUnknown.raw));
        system.RegisterHomeMenuLaunchCallback([&new_sessions](u64 id, std::string path) {
            new_sessions.emplace_back(id, std::move(path));
        });
        SCOPE_EXIT { system.RegisterHomeMenuLaunchCallback(nullptr); };
        CHECK_FALSE(create_accessor(TitleId, ResultUnknown.raw));
        CHECK(new_sessions.empty());
        home_applet->program_id = switch1_qlaunch_id;
        SCOPE_EXIT { home_applet->program_id = qlaunch_id; };
        CHECK_FALSE(create_accessor(TitleId, ResultUnknown.raw));
        CHECK_FALSE(create_accessor(failed_id, ResultUnknown.raw));
        CHECK_FALSE(window.GetMainApplet());
        CHECK((new_sessions == std::vector<std::pair<u64, std::string>>{
                                   {TitleId, host_file->GetFullPath()},
                                   {failed_id, failed_file->GetFullPath()}}));
        int returns = 0;
        system.RegisterHomeMenuReturnCallback([&returns] { ++returns; });
        SCOPE_EXIT { system.RegisterHomeMenuReturnCallback(nullptr); };
        window.OnSystemButtonPress(SystemButtonType::HomeButtonShortPressing);
        CHECK(returns == 0);
    }
    auto failed_accessor = create_accessor(failed_id);
    REQUIRE(failed_accessor);
    const auto failed = window.GetMainApplet();
    REQUIRE(failed);
    CHECK(call_accessor(*failed_accessor, 10) != ResultSuccess.raw);
    CHECK_FALSE(window.GetMainApplet());
    CHECK_FALSE(failed->process->IsInitialized());
    CHECK(system.GetProgramIdForProcessId(failed->aruid.pid) == 0);
    CHECK(call_accessor(*failed_accessor, 30) != ResultSuccess.raw);
    {
        Kernel::KScopedSchedulerLock lock{kernel};
        CHECK(failed->state_changed_event.GetHandle()->IsSignaled(kernel));
    }

    auto& fs_controller = system.GetFileSystemController();
    std::vector<std::shared_ptr<IApplicationAccessor>> cancelled_accessors;
    std::vector<u64> cancelled_pids;
    for (u32 command : {20, 25}) {
        auto pending = create_accessor(TitleId);
        REQUIRE(pending);
        const auto pending_applet = window.GetMainApplet();
        REQUIRE(pending_applet);
        CHECK_FALSE(create_accessor(failed_id, Kernel::ResultBusy.raw));
        CHECK(window.GetMainApplet() == pending_applet);
        const u64 pending_pid = pending_applet->aruid.pid;
        CHECK(call_accessor(*pending, command) == ResultSuccess.raw);
        CHECK_FALSE(window.GetMainApplet());
        CHECK_FALSE(pending_applet->process->IsInitialized());
        CHECK(system.GetProgramIdForProcessId(pending_pid) == 0);
        CHECK_FALSE(window.GetByAppletResourceUserId(pending_pid));
        CHECK(call_accessor(*pending, 30) == ResultSuccess.raw);
        {
            Kernel::KScopedSchedulerLock lock{kernel};
            CHECK(pending_applet->state_changed_event.GetHandle()->IsSignaled(kernel));
        }
        CHECK(fs_controller.ListProcessBootContent(
                  pending_pid, FileSys::ContentRecordType::Data).empty());
        CHECK_FALSE(system.GetProcessControlData(pending_pid));
        CHECK(call_accessor(*pending, 10) != ResultSuccess.raw);
        cancelled_pids.push_back(pending_pid);
        cancelled_accessors.push_back(std::move(pending));
    }

    AppletMessage message{};
    while (home_applet->lifecycle_manager.PopMessage(kernel, &message)) {}

    auto access = create_accessor(TitleId);
    REQUIRE(access);
    auto& accessor = *access;
    const auto applet = window.GetMainApplet();
    REQUIRE(applet);
    REQUIRE(call_accessor(accessor, 10) == ResultSuccess.raw);
    for (std::size_t i = 0; i < cancelled_accessors.size(); ++i) {
        CHECK(system.GetProgramIdForProcessId(cancelled_pids[i]) == 0);
        CHECK(call_accessor(*cancelled_accessors[i], 101) != ResultSuccess.raw);
    }
    CHECK(fs::is_regular_file(cache_dir / "launched.json"));
    CHECK(Core::LaunchTimestampCache::GetLaunchCount(TitleId) == 3);
    const auto other_cache = t.path / "other-cache";
    REQUIRE(fs::create_directory(other_cache));
    Common::FS::SetEdenPath(Common::FS::EdenPath::CacheDir, other_cache);
    CHECK(Core::LaunchTimestampCache::GetLaunchCount(TitleId) == 0);
    CHECK_FALSE(fs::exists(other_cache / "launched.json"));
    Common::FS::SetEdenPath(Common::FS::EdenPath::CacheDir, cache_dir);
    CHECK(Core::LaunchTimestampCache::GetLaunchCount(TitleId) == 3);
    CHECK(call_accessor(accessor, 10) != ResultSuccess.raw);
    CHECK(window.GetMainApplet() == applet);
    const auto& application = applet->process;
    SCOPE_EXIT { finish_guest_threads(*application); };
    const u64 pid = application->GetProcessId();


    CHECK(application->GetDisplayVersion() == "2.0.0");
    IApplicationFunctions application_functions{system, applet};
    REQUIRE(call_accessor(application_functions, 23, &display) == ResultSuccess.raw);
    CHECK(display == "2.0.0");
    add_installed_control(TitleId, "8.0.0");
    REQUIRE(call_accessor(application_functions, 23, &display) == ResultSuccess.raw);
    CHECK(display == "8.0.0");
    CHECK(application->GetDisplayVersion() == "2.0.0");
    installed.ClearAllEntries();
    const auto control = system.GetProcessControlData(pid);
    REQUIRE(control);
    CHECK(control->GetUserAccountSwitchLock());
    CHECK(control->GetDLCBaseTitleId() == TitleId + 0x1000);
    CHECK(control->GetVersionString() == "1.0.0");
    const auto menu_control = FileSys::PatchManager::GetApplicationControlMetadata(system, TitleId);
    REQUIRE(menu_control.first);
    CHECK(menu_control.first->GetVersionString() == "1.0.0");

    auto& filesystem = system.GetFileSystemController();
    constexpr u64 sibling_id = TitleId + 1;
    const auto sibling = vfs.OpenDirectory((game / "base/romfs").string());
    REQUIRE(sibling);
    const auto addon_dir = vfs.OpenDirectory((game / "dlc/0400ABCD00011001/0/romfs").string());
    REQUIRE(addon_dir);
    REQUIRE(filesystem.SetProcessBootContent(
        pid, {{addon_id, FileSys::ContentRecordType::Data, addon_dir},
              {sibling_id, FileSys::ContentRecordType::Program, sibling}}).IsSuccess());
    auto child = create(open(t.path / "Child/exefs/main"), child_id);
    REQUIRE(child);
    REQUIRE(child->Run());
    SCOPE_EXIT { finish_guest_threads(*child); };
    const auto child_control = system.GetProcessControlData(child->GetProcessId());
    CHECK_FALSE(child_control);
    std::vector<u8> placeholder;
    REQUIRE(system.GetARPManager().GetProcessControlProperty(
        &placeholder, child_id, child->GetProcessId()).IsSuccess());
    CHECK(placeholder.size() == sizeof(FileSys::RawNACP));

    const auto account_lock = [&](Kernel::KProcess& owner) {
        Kernel::KThread client{kernel};
        Kernel::KAutoObject::Create(&client);
        REQUIRE(Kernel::KThread::InitializeDummyThread(system, &client, &owner).IsSuccess());
        SCOPE_EXIT {
            owner.UnregisterThread(kernel, &client);
            owner.Close(kernel);
            kernel.UnregisterKernelObject(&client);
        };
        auto manager = std::make_shared<Service::SessionRequestManager>(kernel, ipc_server);
        std::array<u32_le, IPC::COMMAND_BUFFER_LENGTH> words{};
        IPC::CommandHeader header{};
        header.type.Assign(IPC::CommandType::Request);
        header.data_size.Assign(6);
        std::memcpy(words.data(), &header, sizeof(header));
        words[4] = Common::MakeMagic('S', 'F', 'C', 'I');
        words[6] = 150;
        Service::HLERequestContext request{kernel, owner.GetMemory(), nullptr, &client};
        request.SetSessionRequestManager(manager);
        REQUIRE(request.PopulateFromIncomingCommandBuffer(words.data()).IsSuccess());
        Service::Account::Module::Interface account{nullptr, nullptr, system, "acc:test"};
        account.IsUserAccountSwitchLocked(request);
        CHECK(request.CommandBuffer()[6] == ResultSuccess.raw);
        return request.CommandBuffer()[8] != 0;
    };
    CHECK(account_lock(*application->GetHandle()));
    CHECK_FALSE(account_lock(*child->GetHandle()));
    add_installed_control(child_id, "4.0.0");
    CHECK(account_lock(*child->GetHandle()));
    Service::AOC::IAddOnContentManager aoc{system};
    u64 dlc_base{};
    REQUIRE(aoc.GetAddOnContentBaseId(&dlc_base, {pid}).IsSuccess());
    CHECK(dlc_base == TitleId + 0x1000);
    REQUIRE(aoc.GetAddOnContentBaseId(&dlc_base, {child->GetProcessId()}).IsSuccess());
    CHECK(dlc_base == FileSys::GetAOCBaseTitleID(child_id));
    u32 count{};
    REQUIRE(aoc.CountAddOnContent(&count, {pid}).IsSuccess());
    CHECK(count == 1);
    REQUIRE(aoc.CountAddOnContent(&count, {child->GetProcessId()}).IsSuccess());
    CHECK(count == 0);

    CHECK(filesystem.ListProcessBootContent(pid, FileSys::ContentRecordType::Data) ==
          std::vector<u64>{addon_id});
    CHECK(filesystem.ListProcessBootContent(child->GetProcessId(),
                                            FileSys::ContentRecordType::Data).empty());
    Service::FileSystem::ProgramId fs_title{};
    std::shared_ptr<Service::FileSystem::SaveDataController> save;
    std::shared_ptr<Service::FileSystem::RomFsController> romfs;
    REQUIRE(filesystem.OpenProcess(&fs_title, &save, &romfs, pid).IsSuccess());
    CHECK(romfs->OpenPatchedRomFSWithProgramIndex(TitleId, 1, FileSys::ContentRecordType::Program));
    CHECK_FALSE(create(source.file, TitleId, source.slot));
    CHECK(system.GetProcessControlData(pid));
    std::optional<std::size_t> dispatched_index;
    system.RegisterExecuteProgramCallback(
        [&](std::size_t index, auto) { dispatched_index = index; });
    const auto restart_command = static_cast<u64>(ProgramSpecifyKind::RestartProgram);
    const auto execute_command = static_cast<u64>(ProgramSpecifyKind::ExecuteProgram);
    system.GetUserChannel() = {{0x42}};
    CHECK(call_accessor(application_functions, 120, nullptr, execute_command, 2) != ResultSuccess.raw);
    CHECK(call_accessor(application_functions, 120, nullptr, restart_command) != ResultSuccess.raw);
    CHECK(call_accessor(application_functions, 12, nullptr, TitleId) != ResultSuccess.raw);
    CHECK_FALSE(dispatched_index);
    const std::vector<std::vector<u8>> original_channel{{0x42}};
    CHECK(system.GetUserChannel() == original_channel);
    CHECK(application->IsRunning());
    CHECK(home->IsRunning());

    finish_guest_threads(*application);
    REQUIRE(call_accessor(accessor, 25) == ResultSuccess.raw);
    REQUIRE(application->IsTerminated());
    window.Update();
    bool application_exited = false;
    while (home_applet->lifecycle_manager.PopMessage(kernel, &message)) {
        application_exited |= message == AppletMessage::ApplicationExited;
    }
    CHECK(application_exited);
    CHECK_FALSE(application->IsInitialized());
    CHECK(kernel.GetProcessByProcessId(pid).GetPointerUnsafe() == nullptr);
    CHECK(call_accessor(accessor, 30) == ResultSuccess.raw);
    CHECK(kernel.ApplicationProcess() == home->GetHandle());
    CHECK_FALSE(system.GetProcessControlData(pid));
    CHECK(filesystem.OpenProcess(&fs_title, &save, &romfs, pid).IsError());
    CHECK_FALSE(romfs->OpenPatchedRomFSWithProgramIndex(
        TitleId, 1, FileSys::ContentRecordType::Program));
    CHECK(filesystem.ListProcessBootContent(pid, FileSys::ContentRecordType::Data).empty());
    REQUIRE(home->IsRunning());
    auto successor_access = create_accessor(TitleId);
    REQUIRE(successor_access);
    auto& successor_accessor = *successor_access;
    const auto successor = window.GetMainApplet();
    REQUIRE(successor);
    CHECK(successor->aruid.pid != pid);
    REQUIRE(call_accessor(successor_accessor, 10) == ResultSuccess.raw);
    SCOPE_EXIT { finish_guest_threads(*successor->process); };
    CHECK(call_accessor(accessor, 101) != ResultSuccess.raw);
    CHECK(call_accessor(accessor, 10) != ResultSuccess.raw);
    CHECK(call_accessor(accessor, 25) == ResultSuccess.raw);
    CHECK(successor->process->IsRunning());
    Service::Glue::ARP_R arp_reader{system, system.GetARPManager()};
    Service::Glue::ARP_W arp_writer{system, system.GetARPManager()};
    CHECK(call_accessor(arp_reader, 0, nullptr, pid) != ResultSuccess.raw);
    CHECK(call_accessor(arp_reader, 2, nullptr, pid) != ResultSuccess.raw);
    CHECK(call_accessor(arp_writer, 1, nullptr, pid) != ResultSuccess.raw);
    CHECK(call_accessor(arp_reader, 0, nullptr, successor->aruid.pid) == ResultSuccess.raw);
    CHECK(filesystem.ListProcessBootContent(successor->aruid.pid,
                                            FileSys::ContentRecordType::Program).empty());
    CHECK(filesystem.ListProcessBootContent(successor->aruid.pid,
                                            FileSys::ContentRecordType::Data) ==
          std::vector<u64>{addon_id});

    const auto legacy_file = open(t.path / "Legacy/exefs/main");
    REQUIRE(legacy_file);
    installed.AddEntry(FileSys::TitleType::Application, FileSys::ContentRecordType::Program,
                       legacy_id, legacy_file);
    const auto legacy_source = system.GetContentProviderUnion().GetApplicationProgram(legacy_id);
    CHECK_FALSE(legacy_source.loader_backed);
    const u64 successor_pid = successor->aruid.pid;
    finish_guest_threads(*successor->process);
    window.Update();
    CHECK_FALSE(successor->process->IsInitialized());
    CHECK(kernel.GetProcessByProcessId(successor_pid).GetPointerUnsafe() == nullptr);
    CHECK(call_accessor(successor_accessor, 30) == ResultSuccess.raw);
    auto legacy_access = create_accessor(legacy_id);
    REQUIRE(legacy_access);
    const auto legacy_applet = window.GetMainApplet();
    REQUIRE(legacy_applet);
    REQUIRE(call_accessor(*legacy_access, 10) == ResultSuccess.raw);
    const auto& legacy = legacy_applet->process;
    const u64 legacy_pid = legacy->GetProcessId();
    REQUIRE(legacy_pid != 0);
    SCOPE_EXIT { finish_guest_threads(*legacy); };
    Service::Glue::ApplicationLaunchProperty launch{};
    REQUIRE(system.GetARPManager().GetLaunchProperty(&launch, legacy_id).IsSuccess());
    CHECK(launch.base_game_storage_id == FileSys::StorageId::NandUser);
    CHECK_FALSE(account_lock(*legacy->GetHandle()));

    IApplicationFunctions legacy_functions{system, legacy_applet};
    CHECK(call_accessor(legacy_functions, 120, nullptr, restart_command) != ResultSuccess.raw);
    CHECK_FALSE(dispatched_index);
    finish_guest_threads(*legacy);
    window.Update();
    REQUIRE(home->IsRunning());

    auto native_loose_access = create_accessor(loose_id);
    REQUIRE(native_loose_access);
    const auto native_loose = window.GetMainApplet();
    REQUIRE(native_loose);
    IApplicationFunctions native_loose_functions{system, native_loose};
    CHECK(call_accessor(native_loose_functions, 120, nullptr, restart_command) != ResultSuccess.raw);
    CHECK_FALSE(dispatched_index);
    CHECK(call_accessor(native_loose_functions, 120, nullptr, execute_command, 2) != ResultSuccess.raw);
    CHECK(call_accessor(*native_loose_access, 25) == ResultSuccess.raw);
    CHECK(filesystem.ListProcessBootContent(legacy_pid,
                                            FileSys::ContentRecordType::Data).empty());
    system.RegisterExecuteProgramCallback({});

    {
        constexpr u64 packed_id = 0x0400abcd00050000ULL;
        const auto packed = open(fs::path{ORCHID_NX_FIXTURE_DIR} / "home_menu_native_extras.nx");
        REQUIRE(packed);
        auto nx = Loader::GetLoader(system, packed);
        REQUIRE(nx);
        REQUIRE(nx->GetFileType() == Loader::FileType::NX);
        static_cast<Loader::AppLoader_NX&>(*nx).RegisterContent(manual);
        manual.RegisterApplicationFile(*nx, packed);
        const auto update_id = FileSys::GetUpdateTitleID(packed_id);
        const auto discovered = manual.GetEntryRaw(update_id, FileSys::ContentRecordType::Meta);
        REQUIRE(discovered);
        const auto packed_accessor = create_accessor(packed_id);
        REQUIRE(packed_accessor);
        const auto packed_applet = window.GetMainApplet();
        REQUIRE(packed_applet);
        CHECK(packed_applet->process->GetProgramId() == packed_id);
        CHECK(manual.GetEntryRaw(update_id, FileSys::ContentRecordType::Meta) == discovered);
        REQUIRE(call_accessor(*packed_accessor, 10) == ResultSuccess.raw);
        CHECK(home->IsRunning());
        finish_guest_threads(*packed_applet->process);
        REQUIRE(call_accessor(*packed_accessor, 25) == ResultSuccess.raw);
        window.Update();
        CHECK_FALSE(packed_applet->process->IsInitialized());
    }

    {
        EventObserver observer{system, window, EventObserver::Attachment::ObservedAppletsOnly};
        for (int attempt = 0; attempt < 2; ++attempt) {
            auto observed_accessor = create_accessor(TitleId);
            REQUIRE(observed_accessor);
            const auto observed = window.GetMainApplet();
            REQUIRE(observed);
            const u64 observed_pid = observed->aruid.pid;
            REQUIRE(call_accessor(*observed_accessor, 10) == ResultSuccess.raw);
            IApplicationFunctions observed_functions{system, observed};
            constexpr Result completed_result{ErrorModule::AM, 37};
            REQUIRE(call_accessor(observed_functions, 22, nullptr, completed_result.raw) ==
                    ResultSuccess.raw);
            finish_guest_threads(*observed->process);
            REQUIRE(call_accessor(*observed_accessor, 25) == ResultSuccess.raw);
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
            while (window.GetMainApplet() == observed &&
                   std::chrono::steady_clock::now() < deadline) {
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
            REQUIRE(window.GetMainApplet() == nullptr);
            CHECK(kernel.ApplicationProcess() == home->GetHandle());
            CHECK_FALSE(observed->process->IsInitialized());
            CHECK(kernel.GetProcessByProcessId(observed_pid).GetPointerUnsafe() == nullptr);
            {
                Kernel::KScopedSchedulerLock lock{kernel};
                CHECK(observed->state_changed_event.GetHandle()->IsSignaled(kernel));
            }
            CHECK(call_accessor(*observed_accessor, 30) == completed_result.raw);
        }
    }
}

namespace {

FileSys::VirtualFile ProgramNca(u64 header_id, std::optional<u64> code_id, u32 stack = 0x4000) {
    FileSys::NcaHeader header{};
    header.magic = FileSys::NcaHeader::MagicDecrypted;
    header.content_type = FileSys::NcaHeader::ContentType::Program;
    header.program_id = header_id;
    header.sdk_addon_version = 0x000C0000;
    std::vector<u8> bytes(0xc00);
    if (code_id) {
        auto npdm = RunnableNpdm(*code_id, *code_id >> 56 == 4, stack);
        const auto nso = RunnableNso();
        const std::string names{"main\0main.npdm\0", 15};
        std::string pfs(0x40, '\0');
        pfs.replace(0, 4, "PFS0");
        SetLe(pfs, 4, 2, 4);
        SetLe(pfs, 8, names.size(), 4);
        SetLe(pfs, 0x18, nso.size(), 8);
        SetLe(pfs, 0x28, nso.size(), 8);
        SetLe(pfs, 0x30, npdm.size(), 8);
        SetLe(pfs, 0x38, 5, 4);
        pfs += names + nso + npdm;
        header.fs_info[0].start_sector = 6;
        header.fs_info[0].end_sector = (0x1C00 + pfs.size() + 0x1ff) / 0x200;
        bytes.resize(size_t{header.fs_info[0].end_sector} * 0x200);
        FileSys::NcaFsHeader fs{};
        fs.version = 2;
        fs.fs_type = FileSys::NcaFsHeader::FsType::PartitionFs;
        fs.hash_type = FileSys::NcaFsHeader::HashType::HierarchicalSha256Hash;
        fs.encryption_type = FileSys::NcaFsHeader::EncryptionType::None;
        auto& sha = fs.hash_data.hierarchical_sha256_data;
        sha.hash_block_size = 0x1000;
        sha.hash_layer_count = 2;
        sha.hash_layer_region[0].size = 0x20;
        sha.hash_layer_region[1].offset = 0x1000;
        sha.hash_layer_region[1].size = pfs.size();
        std::memcpy(bytes.data() + sizeof(header), &fs, sizeof(fs));
        std::memcpy(bytes.data() + 0x1C00, pfs.data(), pfs.size());
    }
    std::memcpy(bytes.data(), &header, sizeof(header));
    return std::make_shared<FileSys::VectorVfsFile>(std::move(bytes), "program.nca");
}

enum class UpdateContents { None, Data, Program };
enum class EditionLayout { Flat, Numbered, Direct, Wrapped };
constexpr u64 MatrixLegacy = 0x0100ABCD00010000ULL;
constexpr u64 MatrixEdition = TitleId + 1;

struct EditionCase {
    bool native_base;
    UpdateContents legacy;
    UpdateContents edition;
    EditionLayout layout;
    bool equal_version;
    unsigned controls;

    bool sibling;

    u32 LegacyVersion() const {
        return equal_version ? 65536 : 131072;
    }
};

struct ExpectedProgram {
    u64 id;
    std::string code;
    std::string control;
    std::map<std::string, std::string> files;
    std::map<std::string, std::string> legacy_files;
};

std::optional<ExpectedProgram> EditionOracle(const EditionCase& c, bool allow_edition,
                                             bool allow_legacy, std::optional<size_t> requested) {
    const bool edition_code = allow_edition && c.edition == UpdateContents::Program;
    const bool legacy_code = allow_legacy && c.legacy == UpdateContents::Program;
    const bool native = requested.value_or(edition_code || c.native_base) == 1;
    if (requested.value_or(0) > 1 || (native && !edition_code && !c.native_base) ||
        (!native && !legacy_code && !(allow_edition && c.sibling) && c.native_base)) {
        return {};
    }
    const bool adjacent = allow_edition && c.sibling;
    const bool edition_data = native && allow_edition && c.edition != UpdateContents::None;
    const bool legacy_data = (allow_legacy && c.legacy != UpdateContents::None) || adjacent;
    ExpectedProgram expected{native ? MatrixEdition : MatrixLegacy,
                             native ? (edition_code ? "native" : "base")
                                    : (legacy_code || adjacent ? "legacy" : "base"),
                             c.controls & 1 ? "base" : ""};
    if (native && edition_data && (c.controls & 4)) {
        expected.control = "native";
    } else if (!native && legacy_data && (c.controls & 2)) {
        expected.control = "legacy";
    }
    expected.legacy_files = {{"base", "base"}, {"shared", "base"}};
    if (legacy_data) {
        expected.legacy_files["legacy"] = "legacy";
        expected.legacy_files["shared"] = "legacy";
    }
    if (!(native && adjacent)) {
        expected.files = expected.legacy_files;
    }
    if (edition_data) {
        expected.files["native"] = "native";
        expected.files["shared"] = "native";
    }
    return expected;
}

void WriteMatrixContent(const fs::path& path, std::string name, bool program, bool control,
                        u64 id) {
    Put(path / "romfs" / name, name);
    Put(path / "romfs/shared", name);
    if (program) {
        Put(path / "exefs/main", name);
        Put(path / "exefs/main.npdm", BootNpdm(id, (id >> 56) == 4));
    }
    if (control) {
        FileSys::NACP nacp;
        auto& entry = nacp.raw.language_entries.language_entries[0];
        std::copy(name.begin(), name.end(), entry.application_name.begin());
        nacp.raw.save_data_owner_id = 0xCAFE0000 + static_cast<u8>(name.front());
        const auto bytes = nacp.GetRawBytes();
        Put(path / "control.nacp", {reinterpret_cast<const char*>(bytes.data()), bytes.size()});
    }
}

void WriteMatrixDump(const fs::path& root, const EditionCase& c) {
    WriteMatrixContent(root / "base", "base", true, c.controls & 1,
                       c.native_base ? MatrixEdition : MatrixLegacy);
    if (c.legacy != UpdateContents::None) {
        WriteMatrixContent(root / "updates" / std::to_string(c.LegacyVersion()), "legacy",
                           c.legacy == UpdateContents::Program, c.controls & 2, MatrixLegacy);
    }
    if (c.edition != UpdateContents::None) {
        const auto upgrade = root / "upgrade/65536";
        const auto flat = !c.equal_version && c.edition == UpdateContents::Program
                              ? root / "updates/65536"
                              : upgrade;
        const std::array<fs::path, 4> paths = {flat, upgrade / "program/1", upgrade / "program1",
                                               upgrade / "program/program1"};
        WriteMatrixContent(paths[static_cast<size_t>(c.layout)], "native",
                           c.edition == UpdateContents::Program, c.controls & 4, MatrixEdition);
        if (c.sibling) {
            WriteMatrixContent(upgrade / "program/0", "legacy", true, c.controls & 2, MatrixLegacy);
        }
    }
}

}

namespace {

FileSys::VirtualFile PartitionNca(u64 id, FileSys::NcaHeader::ContentType type,
                                  const std::vector<std::pair<std::string, std::string>>& files,
                                  std::string name) {
    std::string pfs(0x10 + 0x18 * files.size(), '\0');
    std::string names, data;
    pfs.replace(0, 4, "PFS0");
    SetLe(pfs, 4, files.size(), 4);
    for (size_t i = 0; i < files.size(); ++i) {
        SetLe(pfs, 0x10 + 0x18 * i, data.size(), 8);
        SetLe(pfs, 0x18 + 0x18 * i, files[i].second.size(), 8);
        SetLe(pfs, 0x20 + 0x18 * i, names.size(), 4);
        names += files[i].first + '\0';
        data += files[i].second;
    }
    SetLe(pfs, 8, names.size(), 4);
    pfs += names + data;
    FileSys::NcaHeader header{};
    header.magic = FileSys::NcaHeader::MagicDecrypted;
    header.content_type = type;
    header.program_id = id;
    header.sdk_addon_version = 0x000C0000;
    header.fs_info[0].start_sector = 6;
    header.fs_info[0].end_sector = (0x1C00 + pfs.size() + 0x1ff) / 0x200;
    std::vector<u8> bytes(size_t{header.fs_info[0].end_sector} * 0x200);
    FileSys::NcaFsHeader fs{};
    fs.version = 2;
    fs.fs_type = FileSys::NcaFsHeader::FsType::PartitionFs;
    fs.hash_type = FileSys::NcaFsHeader::HashType::HierarchicalSha256Hash;
    fs.encryption_type = FileSys::NcaFsHeader::EncryptionType::None;
    auto& sha = fs.hash_data.hierarchical_sha256_data;
    sha.hash_block_size = 0x1000;
    sha.hash_layer_count = 2;
    sha.hash_layer_region[0].size = 0x20;
    sha.hash_layer_region[1].offset = 0x1000;
    sha.hash_layer_region[1].size = pfs.size();
    std::memcpy(bytes.data(), &header, sizeof(header));
    std::memcpy(bytes.data() + sizeof(header), &fs, sizeof(fs));
    std::memcpy(bytes.data() + 0x1C00, pfs.data(), pfs.size());
    return std::make_shared<FileSys::VectorVfsFile>(std::move(bytes), std::move(name));
}

FileSys::VirtualFile ProgramNsp(const std::vector<u64>& ids) {
    std::vector<FileSys::VirtualFile> files;
    for (size_t index = 0; index < ids.size(); ++index) {
        FileSys::CNMTHeader header{};
        header.title_id = ids[index];
        header.type = FileSys::TitleType::Application;
        header.table_offset = sizeof(FileSys::OptionalHeader);
        header.number_content_entries = 1;
        FileSys::ContentRecord record{};
        record.nca_id.fill(static_cast<u8>(0x31 + index));
        record.type = FileSys::ContentRecordType::Program;
        const auto meta = FileSys::CNMT{header, {}, {record}, {}}.Serialize();
        files.push_back(PartitionNca(ids[index], FileSys::NcaHeader::ContentType::Meta,
                                     {{"Application.cnmt", {meta.begin(), meta.end()}}},
                                     fmt::format("meta{}.cnmt.nca", index)));
        files.push_back(std::make_shared<FileSys::VectorVfsFile>(
            ProgramNca(ids[index], ids[index])->ReadAllBytes(),
            Common::HexToString(record.nca_id, false) + ".nca"));
    }
    return FileSys::BuildPartitionFile("programs.nsp", files);
}

using SwitchView =
    std::tuple<u64, bool, std::string, u64, u32, Loader::ResultStatus, std::vector<u8>,
               Loader::ResultStatus, std::map<std::string, std::string>,
               std::vector<std::tuple<std::string, u32, bool>>>;

std::string StreamedSha256(const FileSys::VirtualFile& file) {
    std::unique_ptr<EVP_MD_CTX, decltype(&EVP_MD_CTX_free)> context{EVP_MD_CTX_new(),
                                                                    EVP_MD_CTX_free};
    REQUIRE(EVP_DigestInit_ex(context.get(), EVP_sha256(), nullptr) == 1);
    std::vector<u8> block(1 << 20);
    for (size_t offset = 0; offset < file->GetSize();) {
        const size_t read = file->Read(block.data(), block.size(), offset);
        REQUIRE(read > 0);
        REQUIRE(EVP_DigestUpdate(context.get(), block.data(), read) == 1);
        offset += read;
    }
    std::array<u8, 32> digest{};
    unsigned int length{};
    REQUIRE(EVP_DigestFinal_ex(context.get(), digest.data(), &length) == 1);
    return Common::HexToString(digest, false);
}

void HashTree(const FileSys::VirtualDir& dir, const std::string& prefix,
              std::map<std::string, std::string>& out) {
    if (dir == nullptr)
        return;
    for (const auto& file : dir->GetFiles())
        out[prefix + file->GetName()] = StreamedSha256(file);
    for (const auto& sub : dir->GetSubdirectories())
        HashTree(sub, prefix + sub->GetName() + "/", out);
}

std::optional<SwitchView> ViewOfSwitch(const std::shared_ptr<Loader::ProgramLaunch>& launch,
                                       bool contents = true) {
    if (!launch)
        return std::nullopt;
    auto& loader = *launch->loader;
    FileSys::ProgramMetadata meta;
    const bool npdm = loader.ReadProgramMetadata(meta) == Loader::ResultStatus::Success;
    FileSys::NACP control;
    const auto control_status = loader.ReadControlData(control);
    FileSys::VirtualFile data;
    const auto rom_status = loader.ReadRomFS(data);
    std::vector<std::tuple<std::string, u32, bool>> rows;
    for (const auto& patch : launch->patches)
        rows.emplace_back(patch.name, patch.numeric_version, patch.enabled);
    return SwitchView{launch->id,
                      launch->switch2,
                      loader.GetFile() ? loader.GetFile()->GetFullPath() : std::string{},
                      npdm ? meta.GetTitleID() : 0,
                      npdm ? meta.GetMainThreadStackSize() : 0,
                      control_status,
                      control.GetRawBytes(),
                      rom_status,
                      [&] {
                          std::map<std::string, std::string> tree;
                          if (data && contents)
                              tree = PackedTree(FileSys::ExtractRomFS(data));
                          else if (data)
                              HashTree(FileSys::ExtractRomFS(data), "", tree);
                          return tree;
                      }(),
                      rows};
}

}

TEST_CASE("Packed edition programs follow the selection matrix", "[nup][edition-matrix]") {
    ScopedSystemTestContext environment;
    Core::System system;
    system.Initialize();
    auto& kernel = system.Kernel();
    Kernel::KThread bootstrap{kernel};
    REQUIRE(Kernel::KThread::InitializeDummyThread(system, &bootstrap, nullptr).IsSuccess());
    kernel.SetCurrentEmuThread(&bootstrap);
    kernel.Initialize();
    SCOPE_EXIT {
        system.CoreTiming().ClearPendingEvents();
        kernel.Shutdown();
        kernel.SetCurrentEmuThread(nullptr);
        kernel.UnregisterKernelObject(&bootstrap);
    };
    auto* process = Kernel::KProcess::Create(kernel);
    REQUIRE(process
                ->Initialize(kernel, Kernel::Svc::CreateProcessParameter{},
                             kernel.GetSystemResourceLimit(), false)
                .IsSuccess());
    Kernel::KProcess::Register(kernel, process);
    kernel.AppendNewProcess(process);
    SCOPE_EXIT {
        kernel.RemoveProcess(process);
        process->Close(kernel);
    };
    Kernel::KThread client{kernel};
    Kernel::KAutoObject::Create(&client);
    REQUIRE(Kernel::KThread::InitializeDummyThread(system, &client, process).IsSuccess());
    SCOPE_EXIT {
        process->UnregisterThread(kernel, &client);
        process->Close(kernel);
        kernel.UnregisterKernelObject(&client);
    };
    std::optional<std::jthread> server_thread;
    Service::ServerManager server{system};
    server_thread.emplace(
        kernel.RunOnHostCoreProcess("edition-matrix", [&] { server.LoopProcess(); }));
    auto manager = std::make_shared<Service::SessionRequestManager>(kernel, server);
    auto applet = std::make_shared<Service::AM::Applet>(
        system, std::make_unique<Service::Process>(system), true);
    Service::AM::IApplicationFunctions am{system, applet};
    std::optional<size_t> dispatched;
    u64 dispatched_id{};
    std::shared_ptr<Loader::ProgramLaunch> dispatched_launch;
    system.RegisterExecuteProgramCallback([&](size_t index, auto launch) {
        dispatched = index;
        dispatched_id = launch->id;
        dispatched_launch = launch;
    });
    const auto send = [&](u32 command, u64 kind, u64 value) {
        dispatched.reset();
        std::array<u32_le, IPC::COMMAND_BUFFER_LENGTH> words{};
        IPC::CommandHeader header{};
        header.type.Assign(IPC::CommandType::Request);
        header.data_size.Assign(10);
        std::memcpy(words.data(), &header, sizeof(header));
        words[4] = Common::MakeMagic('S', 'F', 'C', 'I');
        words[6] = command;
        std::memcpy(words.data() + 8, &kind, sizeof(kind));
        std::memcpy(words.data() + 10, &value, sizeof(value));
        Service::HLERequestContext request{kernel, process->GetMemory(), nullptr, &client};
        request.SetSessionRequestManager(manager);
        REQUIRE(request.PopulateFromIncomingCommandBuffer(words.data()).IsSuccess());
        am.InvokeRequest(request);
        return static_cast<u32>(request.CommandBuffer()[6]);
    };
    const auto ipc = [&](u32 command, u64 kind, u64 value) {
        REQUIRE(send(command, kind, value) == ResultSuccess.raw);
        REQUIRE(dispatched);
        return *dispatched;
    };

    applet->program_id = MatrixLegacy;
    CHECK(send(12, TitleId + 0x2000, 0) != ResultSuccess.raw);
    CHECK_FALSE(dispatched);
    const std::vector<std::vector<u8>> live_channel{{0x51}};
    applet->user_channel_launch_parameter = {{0xA1}};
    const auto reject = [&](u32 command, u64 kind, u64 value) {
        system.GetUserChannel() = live_channel;
        REQUIRE(send(command, kind, value) == Service::AM::ResultApplicationRecordNotFound.raw);
        CHECK_FALSE(dispatched);
        CHECK(system.GetUserChannel() == live_channel);
        CHECK(client.GetOwnerProcess() == process);
        CHECK(kernel.GetProcessByProcessId(process->GetProcessId()).GetPointerUnsafe() == process);
    };

    {
        const auto npdm = BootNpdm(MatrixLegacy, false);
        applet->launch_file = FileSys::BuildPartitionFile(
            "single.nsp", {std::make_shared<FileSys::VectorVfsFile>(std::vector<u8>{1}, "main"),
                           std::make_shared<FileSys::VectorVfsFile>(
                               std::vector<u8>(npdm.begin(), npdm.end()), "main.npdm")});
        reject(12, MatrixLegacy + 2, 0);
        reject(120, static_cast<u64>(Service::AM::ProgramSpecifyKind::ExecuteProgram), 2);
        REQUIRE(send(123, 0, 0) == ResultSuccess.raw);
    }
    {
        FileSys::ManualContentProvider manual;
        system.RegisterContentProvider(FileSys::ContentProviderUnionSlot::FrontendManual, &manual);
        SCOPE_EXIT {
            system.RegisterContentProvider(FileSys::ContentProviderUnionSlot::FrontendManual,
                                           nullptr);
        };
        const auto base = ProgramNca(TitleId, {});
        manual.AddEntry(FileSys::TitleType::Application, FileSys::ContentRecordType::Program,
                        TitleId, base);
        manual.AddEntryWithVersion(FileSys::TitleType::Update, FileSys::ContentRecordType::Program,
                                   FileSys::GetUpdateTitleID(TitleId), 65536, "1.0.0",
                                   ProgramNca(FileSys::GetUpdateTitleID(TitleId), TitleId));
        auto& settings = Settings::values.disabled_addons;
        const auto saved = settings;
        SCOPE_EXIT {
            settings = saved;
        };
        settings[MatrixLegacy] = {"ExternalUpdate@65536"};
        applet->launch_file = base;
        applet->program_id = TitleId;
        reject(12, TitleId, 0);
        reject(120, static_cast<u64>(Service::AM::ProgramSpecifyKind::RestartProgram), 0);
        REQUIRE(send(123, 0, 0) == ResultSuccess.raw);
        applet->program_id = MatrixLegacy;
    }
    if (const auto* manifest = std::getenv("ORCHID_SWITCH_ROUND_TRIPS")) {
        std::ifstream archives(manifest);
        REQUIRE(archives);
        size_t count = 0;
        const auto execute = static_cast<u64>(Service::AM::ProgramSpecifyKind::ExecuteProgram);
        for (std::string path; std::getline(archives, path);) {
            CAPTURE(path);
            applet->launch_file = Core::GetGameFileFromPath(system.GetFilesystem(), path);
            REQUIRE(applet->launch_file);
            const auto cold = Loader::PrepareProgramLaunch(system, applet->launch_file, 0, 0, {});
            REQUIRE(cold);
            const size_t home = cold->id & 0xFF;
            REQUIRE(home < 2);
            std::array<std::optional<SwitchView>, 2> seen;
            seen[home] = ViewOfSwitch(cold, false);
            applet->program_id = cold->id;
            const size_t other = 1 - home;
            const bool has_other =
                bool(Loader::PrepareProgramLaunch(system, applet->launch_file, cold->id, other, 0));
            if (!has_other)
                reject(120, execute, other);
            fmt::print("round trip {} cold {:016X} other program {}\n", path, cold->id, has_other);
            for (const size_t index : has_other ? std::vector<size_t>{other, home, other}
                                                : std::vector<size_t>{home, home}) {
                CAPTURE(index, applet->program_id);
                REQUIRE(ipc(120, execute, index) == index);
                REQUIRE(dispatched_launch);
                CHECK((dispatched_id & 0xFF) == index);
                auto view = ViewOfSwitch(dispatched_launch, false);
                if (seen[index])
                    CHECK(view == seen[index]);
                seen[index] = std::move(view);
                auto* created = Kernel::KProcess::Create(kernel);
                REQUIRE(created);
                SCOPE_EXIT {
                    created->Close(kernel);
                };
                const auto [loaded, thread] = dispatched_launch->loader->Load(*created, system);
                REQUIRE(loaded == Loader::ResultStatus::Success);
                system.GetFileSystemController().UnregisterProcess(created->GetProcessId());
                CHECK(created->GetProgramId() == dispatched_id);
                fmt::print("round trip {} index {} id {:016X} switch2 {}\n", path, index,
                           dispatched_id, dispatched_launch->switch2);
                applet->program_id = dispatched_id;
            }
            ++count;
        }
        REQUIRE(count > 0);
        return;
    }
    if (const auto* manifest = std::getenv("ORCHID_MISSING_INDEX_CASES")) {
        std::ifstream cases(manifest);
        REQUIRE(cases);
        size_t count = 0;
        unsigned index{};
        std::string path;
        while (cases >> index && std::getline(cases >> std::ws, path)) {
            CAPTURE(path, index);
            applet->launch_file = Core::GetGameFileFromPath(system.GetFilesystem(), path);
            REQUIRE(applet->launch_file);
            const auto fresh = Loader::GetLoader(system, applet->launch_file);
            REQUIRE(fresh);
            REQUIRE(fresh->ReadProgramId(applet->program_id) == Loader::ResultStatus::Success);
            reject(120, static_cast<u64>(Service::AM::ProgramSpecifyKind::ExecuteProgram), index);
            reject(12, FileSys::GetBaseTitleIDWithProgramIndex(applet->program_id, index), 0);
            REQUIRE(send(123, 0, 0) == ResultSuccess.raw);
            ++count;
        }
        REQUIRE(count > 0);
        return;
    }

    {
        TempDir tmp;
        const auto root = tmp.path / "Guest";
        WriteMatrixContent(root / "base", "base", true, false, MatrixLegacy);
        WriteMatrixContent(root / "upgrade/65536/program1", "edition", true, true, MatrixEdition);
        const auto archive = tmp.path / "guest.nup";
        REQUIRE(FileSys::Nup::PackDump(root, archive) == FileSys::Nup::PackResult::Success);
        applet->launch_file = Core::GetGameFileFromPath(system.GetFilesystem(), archive.string());
        const auto execute = static_cast<u64>(Service::AM::ProgramSpecifyKind::ExecuteProgram);
        reject(120, execute, 2);
        reject(12, MatrixLegacy + 2, 0);
        REQUIRE(send(123, 0, 0) == ResultSuccess.raw);
        REQUIRE(ipc(120, execute, 1) == 1);
        CHECK(dispatched_id == MatrixEdition);
        REQUIRE(ipc(12, MatrixEdition, 0) == 1);
        CHECK(dispatched_id == MatrixEdition);
        CHECK(system.GetUserChannel() == applet->user_channel_launch_parameter);
    }
    applet->launch_file.reset();
    TempDir tmp;
    FileSys::RealVfsFilesystem vfs;
    auto& fs_controller = system.GetFileSystemController();
    auto& settings = Settings::values.disabled_addons;
    const auto saved = settings;
    SCOPE_EXIT {
        settings = saved;
    };
    size_t archives = 0, launches = 0;
    const auto run = [&](const EditionCase& c) {
        CAPTURE(c.native_base, int(c.legacy), int(c.edition), int(c.layout), c.equal_version,
                c.controls);
        dispatched_launch.reset();
        const auto root = tmp.path / "Matrix";
        const auto archive = tmp.path / "game.nup";
        WriteMatrixDump(root, c);
        REQUIRE(FileSys::Nup::PackDump(root, archive) == FileSys::Nup::PackResult::Success);
        ++archives;
        auto file = vfs.OpenFile(archive.string(), FileSys::OpenMode::Read);
        applet->launch_file = file;
        for (const bool allow_edition : {false, true}) {
            for (const bool allow_legacy : {false, true}) {
                CAPTURE(allow_edition, allow_legacy);
                auto& disabled = settings[c.native_base ? MatrixEdition : MatrixLegacy];
                disabled.clear();
                if (!allow_edition)
                    disabled.push_back("Edition@65536");
                if (!allow_legacy && c.legacy != UpdateContents::None)
                    disabled.push_back(fmt::format("EmbeddedUpdate@{}", c.LegacyVersion()));
                Loader::AppLoader_NUP initial{file};
                u64 initial_id{};
                REQUIRE(initial.ReadProgramId(initial_id) == Loader::ResultStatus::Success);
                applet->program_id = initial_id;
                const auto patches = initial.ReadEmbeddedPatches();
                FileSys::PatchManager manager{initial_id, fs_controller,
                                              system.GetContentProvider()};
                const auto rows = manager.GetPatches(nullptr, patches);
                std::map<std::pair<std::string, u32>, bool> actual_rows, expected_rows;
                for (const auto& row : rows) {
                    if (row.type == FileSys::PatchType::Update) {
                        actual_rows[{row.name, row.numeric_version}] = row.enabled;
                    }
                }
                if (c.edition != UpdateContents::None)
                    expected_rows[{"Switch 2 Edition", 65536}] =
                        allow_edition &&
                        (c.native_base || c.edition == UpdateContents::Program || c.sibling);
                if (c.legacy != UpdateContents::None)
                    expected_rows[{"Update", c.LegacyVersion()}] = allow_legacy;
                CHECK(actual_rows == expected_rows);
                const auto fixed_editions =
                    std::ranges::count(rows, FileSys::PatchType::Edition, &FileSys::Patch::type);
                CHECK(fixed_editions == (c.native_base && c.edition == UpdateContents::None));
                for (int index : {-1, 0, 1, 2}) {
                    CAPTURE(index);
                    ++launches;
                    std::optional<size_t> requested;
                    if (index >= 0)
                        requested = static_cast<size_t>(index);
                    const auto expected = EditionOracle(c, allow_edition, allow_legacy, requested);
                    if (requested) {
                        applet->program_id = initial_id;
                        const auto execute =
                            static_cast<u64>(Service::AM::ProgramSpecifyKind::ExecuteProgram);
                        if (expected) {
                            REQUIRE(ipc(120, execute, index) == *requested);
                            CHECK(dispatched_id == expected->id);
                            CHECK(system.GetUserChannel() == applet->user_channel_launch_parameter);
                        } else {
                            reject(120, execute, index);
                            reject(12, FileSys::GetBaseTitleIDWithProgramIndex(initial_id, index),
                                   0);
                            REQUIRE(ipc(12, 0, 0) == (initial_id & 0xFF));
                            CHECK(dispatched_id == initial_id);
                        }
                    }
                    Loader::AppLoader_NUP loader{file, requested};
                    u64 id{};
                    if (!expected) {
                        CHECK(loader.ReadProgramId(id) != Loader::ResultStatus::Success);
                        continue;
                    }
                    const auto status = loader.ReadProgramId(id);
                    CHECK(status == Loader::ResultStatus::Success);
                    if (status != Loader::ResultStatus::Success)
                        continue;
                    CHECK(id == expected->id);
                    NupContainer nup{file};
                    const auto boot = Loader::SelectNupBootProgram(nup, requested);
                    REQUIRE(boot.exefs);
                    CHECK(Read(boot.exefs->GetFile("main")) == expected->code);
                    FileSys::VirtualFile romfs;
                    REQUIRE(loader.ReadRomFS(romfs) == Loader::ResultStatus::Success);
                    CHECK(PackedTree(FileSys::ExtractRomFS(romfs)) == expected->files);
                    FileSys::NACP control;
                    if (loader.ReadControlData(control) == Loader::ResultStatus::Success) {
                        const auto name = control.GetApplicationName();
                        CAPTURE(name, expected->control);
                        if (!expected->control.empty()) {
                            CHECK(control.GetTitleId() ==
                                  0xCAFE0000 + static_cast<u8>(expected->control.front()));
                        }
                        CHECK((!expected->control.empty()
                                   ? expected->control == name
                                   : name != "native" && name != "legacy" && name != "base"));
                    } else {
                        CHECK(expected->control.empty());
                    }
                    if (id == MatrixEdition && allow_edition && c.edition != UpdateContents::None) {
                        constexpr u64 pid = 0xC0FFEE;
                        REQUIRE(loader.RegisterProcessRomFS(system, pid).IsSuccess());
                        SCOPE_EXIT {
                            fs_controller.UnregisterProcess(pid);
                        };
                        u64 registered_id{};
                        std::shared_ptr<Service::FileSystem::SaveDataController> saves;
                        std::shared_ptr<Service::FileSystem::RomFsController> factory;
                        REQUIRE(fs_controller.OpenProcess(&registered_id, &saves, &factory, pid)
                                    .IsSuccess());
                        auto storage = factory->OpenPatchedRomFSWithProgramIndex(
                            id, 0, FileSys::ContentRecordType::Program);
                        CHECK(storage);
                        if (storage)
                            CHECK(PackedTree(FileSys::ExtractRomFS(storage)) ==
                                  expected->legacy_files);
                    }
                    applet->program_id = id;
                    for (auto command : {12U, 120U}) {
                        const auto restart = ipc(
                            command,
                            command == 12
                                ? 0
                                : static_cast<u64>(Service::AM::ProgramSpecifyKind::RestartProgram),
                            0);
                        CHECK(restart == (id & 0xFF));
                        CHECK(dispatched_id == id);
                        Loader::AppLoader_NUP restarted{file, restart, dispatched_id};
                        u64 restarted_id{};
                        REQUIRE(restarted.ReadProgramId(restarted_id) ==
                                Loader::ResultStatus::Success);
                        CHECK(restarted_id == expected->id);
                        FileSys::VirtualFile restarted_romfs;
                        REQUIRE(restarted.ReadRomFS(restarted_romfs) ==
                                Loader::ResultStatus::Success);
                        CHECK(PackedTree(FileSys::ExtractRomFS(restarted_romfs)) ==
                              expected->files);
                        FileSys::NACP restarted_control;
                        if (restarted.ReadControlData(restarted_control) ==
                            Loader::ResultStatus::Success)
                            CHECK(restarted_control.GetRawBytes() == control.GetRawBytes());
                        else
                            CHECK(expected->control.empty());
                    }
                }
                disabled.clear();
            }
        }
        applet->launch_file.reset();
        dispatched_launch.reset();
        file.reset();
        fs::remove_all(root);
        fs::remove(archive);
    };
    constexpr std::array contents{UpdateContents::None, UpdateContents::Data,
                                  UpdateContents::Program};
    for (bool native_base : {false, true})
        for (auto legacy : contents)
            for (auto edition : contents)
                for (auto layout : {EditionLayout::Flat, EditionLayout::Numbered,
                                    EditionLayout::Direct, EditionLayout::Wrapped})
                    for (bool equal : {false, true})
                        for (unsigned controls = 0; controls < 8; ++controls) {
                            run({native_base, legacy, edition, layout, equal, controls, false});
                            if (layout == EditionLayout::Wrapped &&
                                edition == UpdateContents::Program) {
                                run({native_base, legacy, edition, layout, equal, controls, true});
                            }
                        }
    CHECK(archives == 1248);
    CHECK(launches == 19968);

    const auto numbered = tmp.path / "Numbered";
    for (unsigned n = 0; n < 3; ++n) {
        const auto dir = numbered / "upgrade/65536/program" / std::to_string(n);
        WriteMatrixContent(dir, std::to_string(n), true, true, n ? TitleId + n : MatrixLegacy);
    }
    const auto archive = tmp.path / "numbered.nup";
    REQUIRE(FileSys::Nup::PackDump(numbered, archive) == FileSys::Nup::PackResult::Success);
    auto file = vfs.OpenFile(archive.string(), FileSys::OpenMode::Read);
    applet->launch_file = file;
    applet->program_id = MatrixLegacy;
    for (unsigned index = 0; index < 3; ++index) {
        CAPTURE(index);
        auto target =
            ipc(120, static_cast<u64>(Service::AM::ProgramSpecifyKind::ExecuteProgram), index);
        Loader::AppLoader_NUP switched{file, target};
        u64 id{};
        REQUIRE(switched.ReadProgramId(id) == Loader::ResultStatus::Success);
        CHECK(id == (index ? TitleId + index : MatrixLegacy));
        applet->program_id = id;
        for (auto command : {12U, 120U}) {
            auto value = command == 12
                             ? 0
                             : static_cast<u64>(Service::AM::ProgramSpecifyKind::RestartProgram);
            Loader::AppLoader_NUP restarted{file, ipc(command, value, 0)};
            u64 restarted_id{};
            REQUIRE(restarted.ReadProgramId(restarted_id) == Loader::ResultStatus::Success);
            CHECK(restarted_id == id);
            FileSys::VirtualFile image;
            REQUIRE(restarted.ReadRomFS(image) == Loader::ResultStatus::Success);
            CHECK(Read(FileSys::ExtractRomFS(image)->GetFile("shared")) == std::to_string(index));
        }
    }
    const auto flat = tmp.path / "Flat";
    WriteMatrixContent(flat / "base", "legacy", true, true, MatrixLegacy);
    WriteMatrixContent(flat / "updates/65536", "native", true, true, TitleId);
    const auto flat_archive = tmp.path / "flat.nup";
    REQUIRE(FileSys::Nup::PackDump(flat, flat_archive) == FileSys::Nup::PackResult::Success);
    auto flat_file = vfs.OpenFile(flat_archive.string(), FileSys::OpenMode::Read);
    applet->launch_file = flat_file;
    Loader::AppLoader_NUP flat_loader{flat_file, 0, TitleId};
    u64 flat_id{};
    REQUIRE(flat_loader.ReadProgramId(flat_id) == Loader::ResultStatus::Success);
    CHECK(flat_id == TitleId);
    for (const auto running : {TitleId, MatrixLegacy}) {
        applet->program_id = running;
        for (const auto command : {12U, 120U}) {
            const auto index = ipc(
                command,
                command == 12 ? 0
                              : static_cast<u64>(Service::AM::ProgramSpecifyKind::RestartProgram),
                0);
            CHECK(dispatched_id == running);
            const auto loader =
                Loader::GetLoader(system, flat_file, running, index, index, dispatched_id);
            REQUIRE(loader);
            REQUIRE(loader->ReadProgramId(flat_id) == Loader::ResultStatus::Success);
            CHECK(flat_id == running);
        }
        const auto other = running == TitleId ? MatrixLegacy : TitleId;
        const auto other_index = ipc(12, other, 0);
        REQUIRE(dispatched_id == other);
        Loader::AppLoader_NUP other_platform{flat_file, other_index, dispatched_id};
        REQUIRE(other_platform.ReadProgramId(flat_id) == Loader::ResultStatus::Success);
        CHECK(flat_id == other);
        const auto index =
            ipc(120, static_cast<u64>(Service::AM::ProgramSpecifyKind::ExecuteProgram), 0);
        CHECK(dispatched_id == MatrixLegacy);
        Loader::AppLoader_NUP switched{flat_file, index, dispatched_id};
        REQUIRE(switched.ReadProgramId(flat_id) == Loader::ResultStatus::Success);
        CHECK(flat_id == MatrixLegacy);
    }
    REQUIRE(flat_loader.ReadProgramId(flat_id) == Loader::ResultStatus::Success);
    constexpr u64 pid = 0xC0FFEE;
    REQUIRE(flat_loader.RegisterProcessRomFS(system, pid).IsSuccess());
    SCOPE_EXIT {
        fs_controller.UnregisterProcess(pid);
    };
    std::shared_ptr<Service::FileSystem::SaveDataController> saves;
    std::shared_ptr<Service::FileSystem::RomFsController> storage;
    REQUIRE(fs_controller.OpenProcess(&flat_id, &saves, &storage, pid).IsSuccess());
    auto own =
        storage->OpenPatchedRomFSWithProgramIndex(flat_id, 0, FileSys::ContentRecordType::Program);
    if (!own)
        own = storage->OpenRomFSCurrentProcess();
    REQUIRE(own);
    CHECK(Read(FileSys::ExtractRomFS(own)->GetFile("shared")) == "native");
    settings[MatrixLegacy] = {"Update@65536"};
    Loader::AppLoader_NUP previous_setting{flat_file};
    REQUIRE(previous_setting.ReadProgramId(flat_id) == Loader::ResultStatus::Success);
    CHECK(flat_id == MatrixLegacy);
    settings[MatrixLegacy].clear();
    settings[TitleId] = {"Edition@65536"};
    Loader::AppLoader_NUP flat_setting{flat_file};
    REQUIRE(flat_setting.ReadProgramId(flat_id) == Loader::ResultStatus::Success);
    CHECK(flat_id == MatrixLegacy);
    settings[TitleId].clear();

    for (const bool wrapped : {false, true}) {
        CAPTURE(wrapped);
        const auto root = tmp.path / (wrapped ? "StandaloneWrapped" : "StandaloneDirect");
        const auto version = root / "upgrade/65536";
        WriteMatrixContent(wrapped ? version / "program/0" : version, "legacy", true, true,
                           MatrixLegacy);
        WriteMatrixContent(wrapped ? version / "program/program1" : version / "program1", "native",
                           true, true, MatrixEdition);
        const auto path = root.parent_path() / (root.filename().string() + ".nup");
        REQUIRE(FileSys::Nup::PackDump(root, path) == FileSys::Nup::PackResult::Success);
        auto bundled = vfs.OpenFile(path.string(), FileSys::OpenMode::Read);
        for (int index : {-1, 0, 1}) {
            CAPTURE(index);
            std::optional<size_t> requested;
            if (index >= 0)
                requested = index;
            Loader::AppLoader_NUP loader{bundled, requested};
            u64 id{};
            auto status = loader.ReadProgramId(id);
            CHECK(status == Loader::ResultStatus::Success);
            if (status != Loader::ResultStatus::Success)
                continue;
            const auto name = index == 0 ? "legacy" : "native";
            CHECK(id == (index == 0 ? MatrixLegacy : MatrixEdition));
            FileSys::VirtualFile image;
            status = loader.ReadRomFS(image);
            CHECK(status == Loader::ResultStatus::Success);
            if (image)
                CHECK(Read(FileSys::ExtractRomFS(image)->GetFile("shared")) == name);
            FileSys::NACP control;
            REQUIRE(loader.ReadControlData(control) == Loader::ResultStatus::Success);
            CHECK(control.GetApplicationName() == name);
        }
    }
}

namespace {
FileSys::VirtualFile PackEditionFixture(const fs::path& root, FileSys::RealVfsFilesystem& vfs) {
    const auto archive = root.parent_path() / (root.filename().string() + ".nup");
    fs::remove(archive);
    std::string error;
    const auto result = FileSys::Nup::PackDump(root, archive, {}, {}, nullptr, &error);
    INFO(error);
    REQUIRE(result == FileSys::Nup::PackResult::Success);
    return vfs.OpenFile(archive.string(), FileSys::OpenMode::Read);
}

void WriteControl(const fs::path& path, u64 owner) {
    FileSys::NACP control;
    control.raw.save_data_owner_id = owner;
    const auto raw = control.GetRawBytes();
    Put(path, {reinterpret_cast<const char*>(raw.data()), raw.size()});
}

FileSys::VirtualFile VersionedEdition(const fs::path& root, FileSys::RealVfsFilesystem& vfs) {
    WriteMatrixContent(root / "base", "base", true, true, MatrixLegacy);
    WriteMatrixContent(root / "upgrade/65536/program1", "code", true, true, MatrixEdition);
    WriteMatrixContent(root / "upgrade/131072/program1", "data", false, false, MatrixEdition);
    WriteMatrixContent(root / "updates/0", "ordinary", false, false, MatrixLegacy);
    return PackEditionFixture(root, vfs);
}
}

TEST_CASE("Edition siblings and root data are located independently", "[nup][edition-layouts]") {
    TempDir tmp;
    FileSys::RealVfsFilesystem vfs;
    ScopedSystemTestContext environment;
    Core::System system;
    system.Initialize();
    auto& fs_controller = system.GetFileSystemController();
    for (const auto native_dir : {"program1", "program/program1", "program/1"}) {
        for (const auto sibling : {"absent", "root", "program/0"}) {
            for (const bool root_data : {false, true}) {
                for (const bool ordinary : {false, true}) {
                    CAPTURE(native_dir, sibling, root_data, ordinary);
                    const auto root = tmp.path / "Dump";
                    const auto version = root / "upgrade/65536";
                    const auto native = version / native_dir;
                    Put(native / "exefs/main", "native");
                    Put(native / "exefs/main.npdm", BootNpdm(MatrixEdition, true));
                    Put(native / "romfs/native-only", "native");
                    Put(native / "romfs/order", "native");
                    const bool has_sibling = std::string_view{sibling} != "absent";
                    if (has_sibling) {
                        const auto path =
                            std::string_view{sibling} == "root" ? version : version / sibling;
                        Put(path / "exefs/main", "legacy");
                        Put(path / "exefs/main.npdm", BootNpdm(MatrixLegacy, false));
                    }
                    if (ordinary) {
                        Put(root / "updates/32768/romfs/ordinary-only", "ordinary");
                        Put(root / "updates/32768/romfs/order", "ordinary");
                    }
                    if (root_data) {
                        Put(version / "romfs/wrapper-only", "wrapper");
                        Put(version / "romfs/order", "wrapper");
                    }
                    const auto file = PackEditionFixture(root, vfs);
                    Loader::AppLoader_NUP loader{file, 1};
                    u64 id{};
                    CHECK(loader.ReadProgramId(id) == Loader::ResultStatus::Success);
                    CHECK(id == MatrixEdition);
                    Loader::AppLoader_NUP zero{file, 0};
                    if (has_sibling) {
                        CHECK(zero.ReadProgramId(id) == Loader::ResultStatus::Success);
                        CHECK(id == MatrixLegacy);
                    } else {
                        CHECK(zero.ReadProgramId(id) != Loader::ResultStatus::Success);
                    }
                    FileSys::VirtualFile rom;
                    REQUIRE(loader.ReadRomFS(rom) == Loader::ResultStatus::Success);
                    const auto files = PackedTree(FileSys::ExtractRomFS(rom));
                    CHECK(files.at("native-only") == "native");
                    CHECK(files.at("order") == "native");
                    CHECK(files.contains("ordinary-only") == ordinary);
                    CHECK(files.contains("wrapper-only") == root_data);
                    if (ordinary || root_data) {
                        constexpr u64 pid = 0xD1FF;
                        REQUIRE(loader.RegisterProcessRomFS(system, pid).IsSuccess());
                        SCOPE_EXIT {
                            fs_controller.UnregisterProcess(pid);
                        };
                        std::shared_ptr<Service::FileSystem::SaveDataController> saves;
                        std::shared_ptr<Service::FileSystem::RomFsController> controller;
                        u64 registered_id{};
                        REQUIRE(fs_controller.OpenProcess(&registered_id, &saves, &controller, pid)
                                    .IsSuccess());
                        auto legacy = controller->OpenPatchedRomFSWithProgramIndex(
                            MatrixEdition, 0, FileSys::ContentRecordType::Program);
                        REQUIRE(legacy);
                        const auto lower = PackedTree(FileSys::ExtractRomFS(legacy));
                        CHECK(lower.contains("ordinary-only") == ordinary);
                        CHECK(lower.contains("wrapper-only") == root_data);
                        CHECK_FALSE(lower.contains("native-only"));
                        CHECK(lower.at("order") == (root_data ? "wrapper" : "ordinary"));
                    }
                    fs::remove_all(root);
                }
            }
        }
    }
}

TEST_CASE("A restart identifies the platform when both programs have index zero",
          "[nup][edition-collision]") {
    TempDir tmp;
    FileSys::RealVfsFilesystem vfs;
    const auto root = tmp.path / "Galaxy";
    WriteMatrixContent(root / "base", "legacy", true, true, MatrixLegacy);
    WriteMatrixContent(root / "updates/65536", "native", true, true, TitleId);
    const auto file = PackEditionFixture(root, vfs);
    for (auto index : {std::optional<size_t>{}, std::optional<size_t>{0}}) {
        for (const u64 target : {u64{0}, MatrixLegacy, TitleId}) {
            CAPTURE(index, target);
            Loader::AppLoader_NUP loader{file, index, target};
            u64 id{};
            REQUIRE(loader.ReadProgramId(id) == Loader::ResultStatus::Success);
            const auto expected = index && target == TitleId ? TitleId : MatrixLegacy;
            CHECK(id == expected);
            FileSys::ProgramMetadata metadata;
            REQUIRE(loader.ReadProgramMetadata(metadata) == Loader::ResultStatus::Success);
            CHECK(metadata.GetTitleID() == expected);
            CHECK(metadata.IsSwitch2() == (expected == TitleId));
        }
    }
    Loader::AppLoader_NUP unavailable{file, 0, TitleId + 0x2000};
    u64 missing_id{};
    CHECK(unavailable.ReadProgramId(missing_id) != Loader::ResultStatus::Success);
}

TEST_CASE("A metadata-free executable update owns the saves of an empty base",
          "[nup][edition-empty-base]") {
    TempDir tmp;
    FileSys::RealVfsFilesystem vfs;
    const auto root = tmp.path / "Pokopia";
    Put(root / "base/romfs/base", "base");
    fs::create_directories(root / "base/exefs");
    WriteMatrixContent(root / "updates/65536", "update", true, false, TitleId);
    SECTION("empty ExeFS directory") {}
    SECTION("incomplete ExeFS with only rtld") {
        Put(root / "base/exefs/rtld", "rtld");
    }
    const auto file = PackEditionFixture(root, vfs);
    Loader::AppLoader_NUP loader{file};
    FileSys::NACP control;
    REQUIRE(loader.ReadControlData(control) == Loader::ResultStatus::Success);
    CHECK(control.GetTitleId() == TitleId);
}

TEST_CASE("Edition control belongs to its own version directory", "[nup][edition-sidecar]") {
    TempDir tmp;
    FileSys::RealVfsFilesystem vfs;
    for (const bool base : {false, true}) {
        for (const bool local : {false, true}) {
            const auto root = tmp.path / "Control";
            const auto version = root / "upgrade/65536";
            WriteMatrixContent(base ? root / "base" : version, "legacy", true, true, MatrixLegacy);
            WriteMatrixContent(version / "program1", "native", true, false, MatrixEdition);
            WriteControl(root / "upgrade/32768/control/Acd_1/control.nacp", 0xBAD);
            if (local)
                WriteControl(version / "control/Acd_1/control.nacp", 0x12345678);
            Loader::AppLoader_NUP loader{PackEditionFixture(root, vfs), 1};
            FileSys::NACP control;
            REQUIRE(loader.ReadControlData(control) == Loader::ResultStatus::Success);
            CHECK(control.GetTitleId() == (local ? 0x12345678ULL : 0xCAFE006CULL));
            fs::remove_all(root);
        }
    }
}

TEST_CASE("The package patch bit does not classify an executable as an edition",
          "[nup][edition-patch-id]") {
    TempDir tmp;
    FileSys::RealVfsFilesystem vfs;
    const auto root = tmp.path / "Ocarina";
    WriteMatrixContent(root / "base", "base", true, true, TitleId);
    WriteMatrixContent(root / "updates/131072", "update", true, true, TitleId);
    const auto file = PackEditionFixture(root, vfs);
    auto bytes = file->ReadAllBytes();
    const auto toc = u64{0x80};
    const auto toc_size = Le(std::string(bytes.begin(), bytes.end()), 0x10, 8);
    const u64_le patch_id = TitleId + 0x800;
    std::memcpy(bytes.data() + toc + 0x30 + 0x40, &patch_id, sizeof(patch_id));
    const auto digest = Sha256({reinterpret_cast<const char*>(bytes.data() + toc), toc_size});
    std::copy(digest.begin(), digest.end(), bytes.begin() + 0x18);
    Loader::AppLoader_NUP loader{std::make_shared<FileSys::VectorVfsFile>(bytes, "ocarina.nup")};
    u64 id{};
    REQUIRE(loader.ReadProgramId(id) == Loader::ResultStatus::Success);
    CHECK(id == TitleId);
    const auto rows = loader.ReadEmbeddedPatches();
    REQUIRE(rows.size() == 1);
    CHECK(rows.front().name == "Update");
    CHECK_FALSE(rows.front().edition_update);
    CHECK(rows.front().numeric_version == 131072);
}

TEST_CASE("Versioned addon settings survive a platform switch", "[nup][edition-settings]") {
    TempDir tmp;
    FileSys::RealVfsFilesystem vfs;
    const auto file = VersionedEdition(tmp.path / "Settings", vfs);
    auto& settings = Settings::values.disabled_addons;
    const auto saved = settings;
    SCOPE_EXIT {
        settings = saved;
    };
    const std::vector<std::string> managed{"Edition@65536", "Edition@131072", "EmbeddedUpdate@0"};
    const auto read = [&] {
        Loader::AppLoader_NUP loader{file};
        u64 id{};
        REQUIRE(loader.ReadProgramId(id) == Loader::ResultStatus::Success);
        return std::pair{id, loader.ReadEmbeddedPatches()};
    };
    for (const auto alias : {MatrixLegacy, MatrixLegacy + 1, TitleId, MatrixEdition}) {
        for (const auto key : {"Edition@65536", "Update@65536"}) {
            CAPTURE(alias, key);
            settings.clear();
            settings[alias] = {key};
            CHECK(read().first == MatrixLegacy);
            FileSys::StoreAddonSelection(MatrixLegacy, {}, managed);
            auto [active, rows] = read();
            CHECK(active == MatrixEdition);
            for (const auto& row : rows) {
                CHECK(row.enabled);
                CHECK_FALSE(row.explicitly_disabled);
            }
            FileSys::StoreAddonSelection(active, {"Edition@65536", "EmbeddedUpdate@0"}, managed);
            auto [inactive, disabled] = read();
            CHECK(inactive == MatrixLegacy);
            for (const auto& row : disabled) {
                const bool off = row.numeric_version != 131072;
                CHECK(row.explicitly_disabled == off);
                CHECK_FALSE(row.enabled);
            }
            std::vector<std::string> expected{"Edition@65536", "EmbeddedUpdate@0"};
            if (std::string_view{key} == "Update@65536") {
                expected.insert(expected.begin() + 2, "EmbeddedUpdate@65536");
                expected.push_back("ExternalUpdate@65536");
            }
            CHECK(settings[MatrixLegacy] == expected);
            FileSys::StoreAddonSelection(inactive, {}, managed);
            CHECK(read().first == MatrixEdition);
        }
    }
}

#ifdef QT_GUI_LIB
TEST_CASE("Qt embedded addon checkboxes round trip through the loader", "[nup][edition-qt]") {
    TempDir tmp;
    FileSys::RealVfsFilesystem vfs;
    const auto file = VersionedEdition(tmp.path / "Qt", vfs);
    auto& settings = Settings::values.disabled_addons;
    const auto saved = settings;
    SCOPE_EXIT {
        settings = saved;
    };
    for (const auto alias : {MatrixLegacy, MatrixLegacy + 1, TitleId, MatrixEdition}) {
        settings.clear();
        settings[alias] = {"Update@65536"};
        const auto save = [&](const std::string& toggle) {
            Loader::AppLoader_NUP loader{file};
            u64 id{};
            REQUIRE(loader.ReadProgramId(id) == Loader::ResultStatus::Success);
            std::vector<std::string> keys, disabled;
            for (const auto& patch : loader.ReadEmbeddedPatches()) {
                QStandardItem item;
                QtCommon::SetVersionedUpdate(item, patch);
                if (!toggle.empty() &&
                    item.data(QtCommon::VersionedUpdateKey).toString().toStdString() == toggle) {
                    item.setCheckState(item.checkState() == Qt::Checked ? Qt::Unchecked
                                                                        : Qt::Checked);
                }
                REQUIRE(QtCommon::ReadVersionedUpdate(item, keys, disabled));
            }
            FileSys::StoreAddonSelection(id, disabled, keys);
            return id;
        };
        CHECK(save("") == MatrixLegacy);
        CHECK(save("Edition@65536") == MatrixLegacy);
        CHECK(save("") == MatrixEdition);
        CHECK(save("EmbeddedUpdate@0") == MatrixEdition);
        CHECK(settings[MatrixLegacy] == std::vector<std::string>{"EmbeddedUpdate@0",
                                                                 "EmbeddedUpdate@65536",
                                                                 "ExternalUpdate@65536"});
        CHECK(save("Edition@65536") == MatrixEdition);
        CHECK(save("Edition@65536") == MatrixLegacy);
        CHECK(save("") == MatrixEdition);
    }
}
#endif

TEST_CASE("Kotlin addon round trip native storage", "[.kotlin-addon-storage]") {
    const auto* directory = std::getenv("ORCHID_ADDON_TEST_IO");
    REQUIRE(directory);
    const fs::path io{directory};
    TempDir tmp;
    FileSys::RealVfsFilesystem vfs;
    const auto file = VersionedEdition(tmp.path / "Kotlin", vfs);
    auto& settings = Settings::values.disabled_addons;
    const auto saved = settings;
    SCOPE_EXIT {
        settings = saved;
    };
    settings.clear();
    std::ifstream input(io / "request");
    REQUIRE(input);
    std::string verb, key;
    u64 id{}, apply_id{};
    std::vector<std::string> disabled, managed;
    while (input >> verb) {
        if (verb == "bucket") {
            input >> id >> key;
            settings[id].push_back(key);
        } else if (verb == "apply") {
            input >> apply_id;
        } else if (verb == "disabled") {
            input >> key;
            disabled.push_back(key);
        } else {
            REQUIRE(verb == "managed");
            input >> key;
            managed.push_back(key);
        }
    }
    if (apply_id) {
        FileSys::StoreAddonSelection(apply_id, disabled, managed);
    }
    Loader::AppLoader_NUP loader{file};
    REQUIRE(loader.ReadProgramId(id) == Loader::ResultStatus::Success);
    std::ofstream output(io / "response");
    output << "id " << id << '\n';
    for (const auto& row : loader.ReadEmbeddedPatches()) {
        output << "patch " << row.numeric_version << ' ' << row.edition_update << ' ' << row.enabled
               << ' ' << row.explicitly_disabled << '\n';
    }
    for (const auto& [bucket, keys] : settings)
        for (const auto& value : keys)
            output << "bucket " << bucket << ' ' << value << '\n';
    REQUIRE(output.good());
}

TEST_CASE("A flat loose native executable can reopen its own program index",
          "[nup][loose_directory][edition-flat-loose]") {
    TempDir tmp;
    FileSys::RealVfsFilesystem vfs;
    for (const auto folder : {"base", "flat"}) {
        auto root = tmp.path / folder;
        WriteMatrixContent(root, "native", true, true, MatrixEdition);
        auto file = vfs.OpenFile((root / "exefs/main").string(), FileSys::OpenMode::Read);
        REQUIRE_FALSE(Loader::FindLooseProgramMain(file, 0));
        auto native = Loader::FindLooseProgramMain(file, 1);
        REQUIRE(native);
        CHECK(Read(native) == "native");
        CHECK_FALSE(Loader::FindLooseProgramMain(file, 2));
    }
}

TEST_CASE("Standalone numeric edition retains the root legacy executable",
          "[nup][edition-root-code]") {
    TempDir tmp;
    FileSys::RealVfsFilesystem vfs;
    const auto root = tmp.path / "Standalone";
    const auto version = root / "upgrade/65536";
    WriteMatrixContent(version, "legacy", true, true, MatrixLegacy);
    WriteMatrixContent(version / "program/1", "native", true, true, MatrixEdition);
    const auto file = PackEditionFixture(root, vfs);
    for (size_t index : {0, 1}) {
        CAPTURE(index);
        Loader::AppLoader_NUP loader{file, index};
        u64 id{};
        CHECK(loader.ReadProgramId(id) == Loader::ResultStatus::Success);
        CHECK(id == (index == 0 ? MatrixLegacy : MatrixEdition));
    }
}

TEST_CASE("Each checked code and data version survives saving the displayed choice",
          "[nup][edition-active-versions]") {
    TempDir tmp;
    FileSys::RealVfsFilesystem vfs;
    const auto root = tmp.path / "Versions";
    const auto file = VersionedEdition(root, vfs);
    Loader::AppLoader_NUP loader{file};
    for (const auto& patch : loader.ReadEmbeddedPatches()) {
        CAPTURE(patch.name, patch.numeric_version);
        CHECK(patch.enabled);
    }
    Loader::AppLoader_NUP one{file, 1};
    u64 id{};
    REQUIRE(one.ReadProgramId(id) == Loader::ResultStatus::Success);
    CHECK(id == MatrixEdition);
    FileSys::VirtualFile image;
    REQUIRE(one.ReadRomFS(image) == Loader::ResultStatus::Success);
    CHECK(PackedTree(FileSys::ExtractRomFS(image)).at("shared") == "data");
}

TEST_CASE("Full program identity selects the executable through public lookup",
          "[nup][r5][r5-target]") {
    ScopedSystemTestContext environment;
    Core::System system;
    system.Initialize();
    struct TrackingProvider final : FileSys::ManualContentProvider {
        mutable std::vector<u64> lookups;
        FileSys::VirtualFile GetEntryRaw(u64 id, FileSys::ContentRecordType type) const override {
            if (type == FileSys::ContentRecordType::Program)
                lookups.push_back(id);
            return ManualContentProvider::GetEntryRaw(id, type);
        }
    } provider;
    system.RegisterContentProvider(FileSys::ContentProviderUnionSlot::FrontendManual, &provider);
    TempDir tmp;
    FileSys::RealVfsFilesystem vfs;
    const auto root = tmp.path / "Targets";
    WriteMatrixContent(root / "base", "legacy", true, true, MatrixLegacy);
    SECTION("flat loose programs share index zero") {
        WriteMatrixContent(root / "updates/65536", "native", true, true, TitleId);
        const auto main =
            vfs.OpenFile((root / "base/exefs/main").string(), FileSys::OpenMode::Read);
        for (const auto target : {TitleId, MatrixLegacy}) {
            const auto loader = Loader::GetLoader(system, main, MatrixLegacy, 0, 0, target);
            REQUIRE(loader);
            u64 id{};
            REQUIRE(loader->ReadProgramId(id) == Loader::ResultStatus::Success);
            CHECK(id == target);
            FileSys::ProgramMetadata metadata;
            REQUIRE(loader->ReadProgramMetadata(metadata) == Loader::ResultStatus::Success);
            CHECK(metadata.IsSwitch2() == (target == TitleId));
        }
    }
    SECTION("an old-platform provider entry cannot shadow local native code") {
        WriteMatrixContent(root / "upgrade/65536/program1", "native", true, true, MatrixEdition);
        const auto file = PackEditionFixture(root, vfs);
        const auto install = [&](u64 key, u64 header_id, std::optional<u64> code_id) {
            provider.AddEntry(FileSys::TitleType::Application, FileSys::ContentRecordType::Program,
                              key, ProgramNca(header_id, code_id));
        };
        install(MatrixLegacy + 1, MatrixLegacy + 1, MatrixLegacy + 1);
        const auto expect = [&](u64 hint, Loader::FileType type) {
            provider.lookups.clear();
            const auto loader = Loader::GetLoader(system, file, MatrixLegacy, 1, 1, hint);
            REQUIRE(loader);
            CHECK(loader->GetFileType() == type);
            u64 id{};
            REQUIRE(loader->ReadProgramId(id) == Loader::ResultStatus::Success);
            CHECK(id == MatrixEdition);
            FileSys::ProgramMetadata metadata;
            REQUIRE(loader->ReadProgramMetadata(metadata) == Loader::ResultStatus::Success);
            CHECK(metadata.GetTitleID() == MatrixEdition);
            CHECK(metadata.IsSwitch2());
            CHECK(std::ranges::find(provider.lookups, MatrixEdition) != provider.lookups.end());
            CHECK(std::ranges::find(provider.lookups, MatrixLegacy + 1) == provider.lookups.end());
        };
        for (auto hint : {u64{0}, MatrixEdition}) {
            expect(hint, Loader::FileType::NUP);
        }
        const auto old =
            provider.GetEntryRaw(MatrixLegacy + 1, FileSys::ContentRecordType::Program);
        REQUIRE(old);
        CHECK_FALSE(Loader::GetLoader(system, old, MatrixLegacy, 1, 1, MatrixEdition));
        CHECK_FALSE(Loader::GetLoader(system, old, MatrixLegacy, 0, 0, TitleId));
        CHECK_FALSE(Loader::GetLoader(system, file, MatrixLegacy, 1, 1, TitleId));
        CHECK_FALSE(Loader::GetLoader(system, file, MatrixLegacy, 256, 256));
        install(MatrixEdition, MatrixLegacy + 1, MatrixEdition);
        expect(MatrixEdition, Loader::FileType::NUP);
        install(MatrixEdition, MatrixEdition, MatrixLegacy + 1);
        expect(MatrixEdition, Loader::FileType::NUP);
        install(MatrixEdition, MatrixEdition, std::nullopt);
        expect(MatrixEdition, Loader::FileType::NUP);
        install(FileSys::GetUpdateTitleID(MatrixEdition), MatrixEdition, MatrixEdition);
        expect(MatrixEdition, Loader::FileType::NCA);
        install(MatrixEdition, MatrixEdition, MatrixEdition);
        expect(0, Loader::FileType::NCA);
        expect(MatrixEdition, Loader::FileType::NCA);
    }
}

TEST_CASE("Native index zero retains the selected control and volume", "[nup][r5][r5-zero]") {
    TempDir tmp;
    FileSys::RealVfsFilesystem vfs;
    const auto root = tmp.path / "Zero";
    for (const bool native_base : {false, true}) {
        CAPTURE(native_base);
        const auto upgrade = native_base ? root / "upgrade/65536/program1" : root / "updates/65536";
        WriteMatrixContent(root / "base", "base", true, true, native_base ? TitleId : MatrixLegacy);
        WriteMatrixContent(upgrade, "edition", !native_base, true, TitleId);
        WriteControl(root / "base/control.nacp", 0x1111);
        WriteControl(upgrade / "control.nacp", 0x2222);
        const auto file = PackEditionFixture(root, vfs);
        for (const auto target : {TitleId, native_base ? TitleId : MatrixLegacy}) {
            Loader::AppLoader_NUP loader{file, 0, target};
            u64 id{};
            REQUIRE(loader.ReadProgramId(id) == Loader::ResultStatus::Success);
            CHECK(id == target);
            FileSys::NACP control;
            REQUIRE(loader.ReadControlData(control) == Loader::ResultStatus::Success);
            CHECK(control.GetTitleId() == (id == TitleId ? 0x2222U : 0x1111U));
            FileSys::VirtualFile romfs;
            REQUIRE(loader.ReadRomFS(romfs) == Loader::ResultStatus::Success);
            const auto tree = PackedTree(FileSys::ExtractRomFS(romfs));
            CHECK(tree.contains("edition") == (id == TitleId));
            if (native_base) {
                Loader::AppLoader_NUP fresh{file};
                REQUIRE(fresh.ReadRomFS(romfs) == Loader::ResultStatus::Success);
                CHECK(PackedTree(FileSys::ExtractRomFS(romfs)) == tree);
                FileSys::NACP original;
                REQUIRE(fresh.ReadControlData(original) == Loader::ResultStatus::Success);
                CHECK(control.GetRawBytes() == original.GetRawBytes());
            }
        }
        fs::remove_all(root);
    }
}

TEST_CASE("Standalone programs above one survive without program zero", "[nup][r5][r5-two]") {
    TempDir tmp;
    FileSys::RealVfsFilesystem vfs;
    const auto root = tmp.path / "Standalone";
    const auto wrapper = root / "upgrade/65536/program";
    WriteMatrixContent(wrapper / "1", "one", true, true, MatrixEdition);
    WriteMatrixContent(wrapper / "2", "two", true, true, TitleId + 2);
    u64 second_id = TitleId + 2;
    bool standalone = false;
    SECTION("no program zero") {
        standalone = true;
    }
    SECTION("numbered legacy code above zero has its own identity and control") {
        standalone = true;
        second_id = MatrixLegacy + 2;
        WriteMatrixContent(wrapper / "2", "two", true, true, second_id);
        WriteControl(wrapper / "2/control.nacp", 0x3333);
    }
    SECTION("additional loose base") {
        WriteMatrixContent(root / "base", "legacy", true, true, MatrixLegacy);
    }
    SECTION("legacy code at version root") {
        WriteMatrixContent(root / "upgrade/65536", "legacy", true, true, MatrixLegacy);
    }
    SECTION("ordinary update data stays outside a secondary base volume") {
        const auto name = tmp.path / "NumberedWithUpdate.nup";
        std::ofstream(name, std::ios::binary) << BuildHandNup({
            {MatrixEdition,
             0,
             0,
             "exefs",
             "romfs",
             {{"exefs/main", "one"},
              {"exefs/main.npdm", BootNpdm(MatrixEdition, true)},
              {"romfs/one", "one"}}},
            {MatrixLegacy + 2,
             0,
             0,
             "exefs",
             "romfs",
             {{"exefs/main", "two"},
              {"exefs/main.npdm", BootNpdm(MatrixLegacy + 2, false)},
              {"romfs/two", "two"}}},
            {MatrixLegacy, 1, 131072, "", "romfs", {{"romfs/ordinary", "ordinary"}}},
        });
        const auto file = vfs.OpenFile(name.string(), FileSys::OpenMode::Read);
        Loader::AppLoader_NUP secondary{file, 2};
        FileSys::VirtualFile image;
        REQUIRE(secondary.ReadRomFS(image) == Loader::ResultStatus::Success);
        CHECK(PackedTree(FileSys::ExtractRomFS(image)) ==
              std::map<std::string, std::string>{{"two", "two"}});
        const auto rows = secondary.ReadEmbeddedPatches();
        const auto ordinary = std::ranges::find(rows, 131072u, &FileSys::Patch::numeric_version);
        REQUIRE(ordinary != rows.end());
        CHECK_FALSE(ordinary->enabled);
        return;
    }
    const auto file = PackEditionFixture(root, vfs);
    NupContainer archive{file};
    if (standalone)
        CHECK(archive.GetPackages().size() == 2);
    for (size_t index : {1, 2}) {
        Loader::AppLoader_NUP loader{file, index};
        u64 id{};
        REQUIRE(loader.ReadProgramId(id) == Loader::ResultStatus::Success);
        CHECK(id == (index == 1 ? MatrixEdition : second_id));
        const auto selected = Loader::SelectNupBootProgram(archive, index, id);
        CHECK_FALSE(selected.switch1_program);
        if (index == 2 && standalone)
            CHECK(selected.base_romfs_only);
        if (index == 2 && second_id == MatrixLegacy + 2) {
            FileSys::NACP control;
            REQUIRE(loader.ReadControlData(control) == Loader::ResultStatus::Success);
            CHECK(control.GetTitleId() == 0x3333);
        }
        FileSys::VirtualFile romfs;
        REQUIRE(loader.ReadRomFS(romfs) == Loader::ResultStatus::Success);
        const auto tree = PackedTree(FileSys::ExtractRomFS(romfs));
        CHECK(tree.at("shared") == (index == 1 ? "one" : "two"));
        if (index == 2)
            CHECK_FALSE(tree.contains("ordinary"));
    }
}

#ifdef QT_GUI_LIB
namespace {
constexpr unsigned AddonBit(unsigned kind, unsigned version) {
    return 1U << (kind * 2 + version);
}

std::string MatrixUpdateKey(unsigned position) {
    const std::array<std::string_view, 3> prefixes{"EmbeddedUpdate", "Edition", "ExternalUpdate"};
    return fmt::format("{}@{}", prefixes[position / 2], 65536 * (1 + position % 2));
}

unsigned ExpectedActiveUpdates(unsigned allowed) {
    unsigned result = 0;
    for (unsigned kind = 0; kind < 3; ++kind) {
        const auto low = AddonBit(kind, 0), high = AddonBit(kind, 1);
        result |= (allowed & high) ? high : (allowed & low);
    }
    if (!(allowed & AddonBit(1, 0)))
        result &= ~(AddonBit(1, 0) | AddonBit(1, 1));
    return result | (allowed & AddonBit(1, 0));
}

struct AddonView {
    u64 id{};
    unsigned present{}, allowed{}, active{};
    std::array<QStandardItem, 6> items;
};
}

TEST_CASE("Version permissions round trip across sources versions and title buckets",
          "[nup][r5][r5-addon-property]") {
    ScopedSystemTestContext environment;
    Core::System system;
    system.Initialize();
    FileSys::ManualContentProvider manual;
    system.RegisterContentProvider(FileSys::ContentProviderUnionSlot::FrontendManual, &manual);
    TempDir tmp;
    FileSys::RealVfsFilesystem vfs;
    auto& settings = Settings::values.disabled_addons;
    const auto saved = settings;
    SCOPE_EXIT {
        settings = saved;
    };
    std::ofstream kotlin;
    if (const auto* output = std::getenv("ORCHID_ADDON_MATRIX"))
        kotlin.open(output);
    const std::array<u64, 4> buckets{MatrixLegacy, TitleId, MatrixEdition, MatrixLegacy + 1};
    for (unsigned present = 0; present < 64; ++present) {
        CAPTURE(present);
        const auto root = tmp.path / std::to_string(present);
        WriteMatrixContent(root / "base", "base", true, true, MatrixLegacy);
        manual.ClearAllEntries();
        for (unsigned n = 0; n < 2; ++n) {
            const unsigned version = 65536 * (n + 1);
            const auto folder = std::to_string(version);
            if (present & AddonBit(0, n))
                WriteMatrixContent(root / "updates" / folder, "ordinary", false, false,
                                   MatrixLegacy);
            if (present & AddonBit(1, n))
                WriteMatrixContent(root / "upgrade" / folder / "program1", "edition", n == 0, true,
                                   MatrixEdition);
            if (present & AddonBit(2, n)) {
                for (const auto id : {MatrixLegacy, MatrixEdition}) {
                    manual.AddEntryWithVersion(FileSys::TitleType::Update,
                                               FileSys::ContentRecordType::Program,
                                               FileSys::GetUpdateTitleID(id), version, folder,
                                               std::make_shared<FileSys::VectorVfsFile>(
                                                   std::vector<u8>{}, "external.nca"));
                }
            }
        }
        const auto file = PackEditionFixture(root, vfs);
        const auto read = [&](AddonView& view) {
            Loader::AppLoader_NUP loader{file};
            REQUIRE(loader.ReadProgramId(view.id) == Loader::ResultStatus::Success);
            FileSys::PatchManager manager{view.id, system.GetFileSystemController(),
                                          system.GetContentProvider()};
            for (const auto& patch : manager.GetPatches(nullptr, loader.ReadEmbeddedPatches())) {
                if (patch.type != FileSys::PatchType::Update)
                    continue;
                const unsigned kind = patch.source == FileSys::PatchSource::External ? 2
                                      : patch.edition_update                         ? 1
                                                                                     : 0;
                const unsigned n = patch.numeric_version / 65536 - 1;
                REQUIRE(n < 2);
                const unsigned position = kind * 2 + n, bit = 1U << position;
                REQUIRE_FALSE(view.present & bit);
                view.present |= bit;
                auto& item = view.items[position];
                QtCommon::SetVersionedUpdate(item, patch);
                CHECK(item.data(QtCommon::VersionedUpdateKey).toString().toStdString() ==
                      MatrixUpdateKey(position));
                if (item.checkState() == Qt::Checked)
                    view.allowed |= bit;
                if (patch.enabled)
                    view.active |= bit;
            }
        };
        const auto save = [&](AddonView& view, unsigned desired) {
            std::vector<std::string> managed, disabled;
            for (unsigned i = 0; i < 6; ++i) {
                if (!(view.present & (1U << i)))
                    continue;
                auto& item = view.items[i];
                item.setCheckState((desired & (1U << i)) ? Qt::Checked : Qt::Unchecked);
                REQUIRE(QtCommon::ReadVersionedUpdate(item, managed, disabled));
            }
            FileSys::StoreAddonSelection(view.id, disabled, managed);
        };
        for (unsigned off = present;; off = (off - 1) & present) {
            for (unsigned low_buckets = 0; low_buckets < 16; ++low_buckets) {
                for (unsigned high_buckets = 0; high_buckets < 16; ++high_buckets) {
                    CAPTURE(off, low_buckets, high_buckets);
                    settings.clear();
                    for (unsigned i = 0; i < 6; ++i) {
                        if (off & (1U << i))
                            settings[buckets[i % 4]].push_back(MatrixUpdateKey(i));
                    }
                    unsigned allowed = present & ~off;
                    for (unsigned n = 0; n < 2; ++n) {
                        const auto bucket_mask = n ? high_buckets : low_buckets;
                        if (!bucket_mask)
                            continue;
                        for (size_t b = 0; b < buckets.size(); ++b) {
                            if (bucket_mask & (1U << b))
                                settings[buckets[b]].push_back(
                                    fmt::format("Update@{}", 65536 * (n + 1)));
                        }
                        allowed &= ~AddonBit(2, n);
                        allowed &= ~(AddonBit(0, n) | AddonBit(1, n));
                    }
                    const auto original = settings;
                    AddonView before;
                    read(before);
                    REQUIRE(before.present == present);
                    REQUIRE(before.allowed == allowed);
                    REQUIRE(before.active == ExpectedActiveUpdates(allowed));
                    for (int toggle = -2; toggle < 6; ++toggle) {
                        if (toggle >= 0 && !(present & (1U << toggle)))
                            continue;
                        const auto desired = toggle == -2   ? 0U
                                             : toggle == -1 ? allowed
                                                            : allowed ^ (1U << toggle);
                        CAPTURE(toggle, desired);
                        settings = original;
                        save(before, desired);
                        const auto canonical = settings;
                        AddonView after;
                        read(after);
                        REQUIRE(after.present == present);
                        REQUIRE(after.allowed == desired);
                        REQUIRE(after.active == ExpectedActiveUpdates(desired));
                        REQUIRE(after.id ==
                                ((desired & AddonBit(1, 0)) ? MatrixEdition : MatrixLegacy));
                        save(after, desired);
                        CHECK(settings == canonical);
                        if (kotlin.is_open())
                            kotlin << present << ' ' << before.allowed << ' ' << before.active
                                   << ' ' << toggle << ' ' << after.allowed << ' ' << after.active
                                   << '\n';
                    }
                }
            }
            if (off == 0)
                break;
        }
    }
}
TEST_CASE("A unique executable update is locked in the add-on model", "[nup][r5][r5-required]") {
    TempDir tmp;
    FileSys::RealVfsFilesystem vfs;
    const auto root = tmp.path / "Standalone";
    Put(root / "base/romfs/base", "base");
    fs::create_directories(root / "base/exefs");
    WriteMatrixContent(root / "updates/65536", "code", true, true, TitleId);
    const auto file = PackEditionFixture(root, vfs);
    auto& settings = Settings::values.disabled_addons;
    const auto saved = settings;
    SCOPE_EXIT {
        settings = saved;
    };
    settings.clear();
    Loader::AppLoader_NUP loader{file};
    const auto rows = loader.ReadEmbeddedPatches();
    REQUIRE(rows.size() == 1);
    const auto& row = rows.front();
    u64 id{};
    REQUIRE(loader.ReadProgramId(id) == Loader::ResultStatus::Success);
    CHECK(id == TitleId);
    CHECK_FALSE(row.explicitly_disabled);
    CHECK(row.required_for_start);
    QStandardItem item;
    QtCommon::SetVersionedUpdate(item, row);
    CHECK_FALSE(item.isEnabled());
    CHECK(item.text().contains(QStringLiteral("Required to start")));
    CHECK(item.checkState() == Qt::Checked);
    item.setCheckState(Qt::Unchecked);
    std::vector<std::string> managed, disabled;
    REQUIRE(QtCommon::ReadVersionedUpdate(item, managed, disabled));
    CHECK(disabled.empty());
}
#endif

#ifdef QT_GUI_LIB
TEST_CASE("Unchecking every ordinary update disables the older fallback", "[nup][r5][r5-all-off]") {
    TempDir tmp;
    FileSys::RealVfsFilesystem vfs;
    const auto root = tmp.path / "Metroid";
    WriteMatrixContent(root / "base", "base", true, true, MatrixLegacy);
    WriteMatrixContent(root / "updates/65536", "older", true, true, MatrixLegacy);
    WriteMatrixContent(root / "updates/131072", "newer", true, true, MatrixLegacy);
    const auto file = PackEditionFixture(root, vfs);
    const auto saved = Settings::values.disabled_addons;
    SCOPE_EXIT {
        Settings::values.disabled_addons = saved;
    };
    std::vector<std::string> managed, disabled;
    Loader::AppLoader_NUP initial{file};
    for (const auto& patch : initial.ReadEmbeddedPatches()) {
        QStandardItem item;
        QtCommon::SetVersionedUpdate(item, patch);
        CHECK(item.checkState() == Qt::Checked);
        CHECK(patch.enabled == (patch.numeric_version == 131072));
        CHECK(item.text().contains(QStringLiteral("In use")) == patch.enabled);
        item.setCheckState(Qt::Unchecked);
        REQUIRE(QtCommon::ReadVersionedUpdate(item, managed, disabled));
    }
    FileSys::StoreAddonSelection(MatrixLegacy, disabled, managed);
    Loader::AppLoader_NUP reload{file};
    const auto rows = reload.ReadEmbeddedPatches();
    REQUIRE(rows.size() == 2);
    CHECK(std::ranges::none_of(rows, &FileSys::Patch::enabled));
    FileSys::VirtualFile romfs;
    REQUIRE(reload.ReadRomFS(romfs) == Loader::ResultStatus::Success);
    CHECK(PackedTree(FileSys::ExtractRomFS(romfs)).at("shared") == "base");
}

TEST_CASE("A manual update and an edition retain independent permissions",
          "[nup][r5][r5-sources]") {
    ScopedSystemTestContext environment;
    Core::System system;
    system.Initialize();
    FileSys::ManualContentProvider manual;
    system.RegisterContentProvider(FileSys::ContentProviderUnionSlot::FrontendManual, &manual);
    manual.AddEntryWithVersion(
        FileSys::TitleType::Update, FileSys::ContentRecordType::Program,
        FileSys::GetUpdateTitleID(MatrixEdition), 65536, "1",
        std::make_shared<FileSys::VectorVfsFile>(std::vector<u8>{}, "external.nca"));
    TempDir tmp;
    FileSys::RealVfsFilesystem vfs;
    const auto root = tmp.path / "Collision";
    WriteMatrixContent(root / "base", "base", true, true, MatrixLegacy);
    WriteMatrixContent(root / "upgrade/65536/program1", "native", true, true, MatrixEdition);
    const auto file = PackEditionFixture(root, vfs);
    auto& settings = Settings::values.disabled_addons;
    const auto saved = settings;
    SCOPE_EXIT {
        settings = saved;
    };
    SECTION("An intermediate embedded alias applies to both embedded sources only") {
        settings.clear();
        settings[MatrixEdition] = {"LegacyEmbeddedUpdate@65536"};
        CHECK(FileSys::IsUpdateDisabled(MatrixLegacy, "EmbeddedUpdate", 65536));
        CHECK(FileSys::IsUpdateDisabled(MatrixLegacy, "Edition", 65536));
        CHECK_FALSE(FileSys::IsUpdateDisabled(MatrixLegacy, "ExternalUpdate", 65536));
        FileSys::StoreAddonSelection(MatrixLegacy, {}, {});
        const std::vector<std::string> expected{"Edition@65536", "EmbeddedUpdate@65536"};
        CHECK(settings[MatrixLegacy] == expected);
    }
    SECTION("saving only external permissions retains the unlisted embedded source") {
        settings.clear();
        settings[MatrixEdition] = {"Update@65536"};
        FileSys::StoreAddonSelection(MatrixLegacy, {"ExternalUpdate@65536"},
                                     {"ExternalUpdate@65536"});
        Loader::AppLoader_NUP hidden{file};
        u64 id{};
        REQUIRE(hidden.ReadProgramId(id) == Loader::ResultStatus::Success);
        CHECK(id == MatrixLegacy);
        const auto all_sources = tmp.path / "AllSources";
        fs::copy(root, all_sources, fs::copy_options::recursive);
        WriteMatrixContent(all_sources / "updates/65536", "update", true, true, MatrixLegacy);
        const auto complete = PackEditionFixture(all_sources, vfs);
        Loader::AppLoader_NUP both{complete};
        REQUIRE(both.ReadProgramId(id) == Loader::ResultStatus::Success);
        CHECK(id == MatrixLegacy);
        auto embedded = both.ReadEmbeddedPatches();
        for (const auto& patch : embedded)
            CHECK(patch.explicitly_disabled);
        const auto ordinary = std::ranges::find(embedded, false, &FileSys::Patch::edition_update);
        REQUIRE(ordinary != embedded.end());
        const auto repeated = *ordinary;
        embedded.push_back(repeated);
        FileSys::PatchManager manager{id, system.GetFileSystemController(),
                                      system.GetContentProvider()};
        const auto rows = manager.GetPatches(nullptr, embedded);
        REQUIRE(rows.size() == 3);
        CHECK(std::ranges::count(rows, FileSys::PatchSource::External, &FileSys::Patch::source) ==
              1);
        CHECK(std::ranges::count(rows, FileSys::PatchSource::Embedded, &FileSys::Patch::source) ==
              2);
        CHECK(std::ranges::count(rows, true, &FileSys::Patch::edition_update) == 1);
        FileSys::StoreAddonSelection(id, {}, {"Edition@65536", "EmbeddedUpdate@65536"});
        CHECK(settings[MatrixLegacy] == std::vector<std::string>{"ExternalUpdate@65536"});
    }
    SECTION("external update and edition can be changed separately") {
        for (const bool historical : {false, true}) {
            CAPTURE(historical);
            settings.clear();
            if (historical)
                settings[MatrixEdition] = {"Update@65536"};
            Loader::AppLoader_NUP before{file};
            FileSys::PatchManager patches{MatrixEdition, system.GetFileSystemController(),
                                          system.GetContentProvider()};
            std::vector<std::string> managed, disabled;
            for (const auto& row : patches.GetPatches(nullptr, before.ReadEmbeddedPatches())) {
                QStandardItem item;
                QtCommon::SetVersionedUpdate(item, row);
                CHECK(item.checkState() == (historical ? Qt::Unchecked : Qt::Checked));
                item.setCheckState(row.source == FileSys::PatchSource::External ? Qt::Unchecked
                                                                                : Qt::Checked);
                REQUIRE(QtCommon::ReadVersionedUpdate(item, managed, disabled));
            }
            FileSys::StoreAddonSelection(MatrixEdition, disabled, managed);
            Loader::AppLoader_NUP after{file};
            u64 id{};
            REQUIRE(after.ReadProgramId(id) == Loader::ResultStatus::Success);
            CHECK(id == MatrixEdition);
            std::vector<std::string> retained{"ExternalUpdate@65536"};
            if (historical)
                retained.insert(retained.begin(), "EmbeddedUpdate@65536");
            CHECK(settings[MatrixLegacy] == retained);
            CHECK_FALSE(FileSys::IsAddonDisabled(MatrixEdition, "Update@65536"));
            const auto reloaded = patches.GetPatches(nullptr, after.ReadEmbeddedPatches());
            REQUIRE(reloaded.size() == 2);
            for (const auto& row : reloaded)
                CHECK(row.enabled == (row.source == FileSys::PatchSource::Embedded));
        }
    }
}
#endif

static void CheckLaunchContract(bool review_cases) {
    ScopedSystemTestContext environment;
    Core::System system;
    system.Initialize();
    FileSys::ManualContentProvider manual;
    system.RegisterContentProvider(FileSys::ContentProviderUnionSlot::FrontendManual, &manual);
    TempDir tmp;
    FileSys::RealVfsFilesystem vfs;
    auto& settings = Settings::values.disabled_addons;
    const auto saved = settings;
    SCOPE_EXIT {
        settings = saved;
    };
    const auto root = tmp.path / "Family";
    WriteMatrixContent(root / "base", "base", true, true, MatrixLegacy);
    WriteMatrixContent(root / "updates/65536", "edition", true, true, MatrixEdition);
    const auto main_code = RunnableNso();
    for (const auto& [directory, id] :
         std::array{std::pair{"base", MatrixLegacy}, std::pair{"updates/65536", MatrixEdition}}) {
        Put(root / directory / "exefs/main", main_code);
        Put(root / directory / "exefs/main.npdm", RunnableNpdm(id, id >> 56 == 4));
    }
    const auto nup = PackEditionFixture(root, vfs);
    const auto loose = vfs.OpenFile((root / "base/exefs/main").string(), FileSys::OpenMode::Read);
    const auto base = ProgramNca(MatrixLegacy, MatrixLegacy);
    const auto empty = ProgramNca(TitleId, {});
    const auto update = ProgramNca(FileSys::GetUpdateTitleID(TitleId), TitleId);
    const auto indexed = ProgramNca(MatrixEdition, MatrixEdition);
    const auto npdm = RunnableNpdm(MatrixLegacy, false);
    const auto nsp = FileSys::BuildPartitionFile(
        "extracted.nsp", {std::make_shared<FileSys::VectorVfsFile>(
                              std::vector<u8>(main_code.begin(), main_code.end()), "main"),
                          std::make_shared<FileSys::VectorVfsFile>(
                              std::vector<u8>(npdm.begin(), npdm.end()), "main.npdm")});
    const auto nx = vfs.OpenFile(std::string(ORCHID_NX_FIXTURE_DIR) + "/standalone_update.nx",
                                 FileSys::OpenMode::Read);
    const u64 nx_id = 0x0100123456780000;
    const auto native_nx =
        vfs.OpenFile(std::string(ORCHID_NX_FIXTURE_DIR) + "/home_menu_native_extras.nx",
                     FileSys::OpenMode::Read);
    constexpr u64 native_nx_id = 0x0400ABCD00050000;
    const auto type = FileSys::ContentRecordType::Program;
    const auto versioned = [&](u64 id, FileSys::VirtualFile content) {
        manual.AddEntryWithVersion(FileSys::TitleType::Update, type, FileSys::GetUpdateTitleID(id),
                                   65536, "1.0.0", std::move(content));
    };
    if (review_cases) SECTION("Review cases") {
        SECTION("Extracted NSP cannot invent another executable") {
            const auto unidentified = ProgramNca(0, {});
            const auto candidate = Loader::GetLoader(system, unidentified);
            REQUIRE(candidate);
            u64 placeholder{};
            REQUIRE(candidate->ReadProgramId(placeholder) == Loader::ResultStatus::Success);
            REQUIRE(placeholder == 0);
            CHECK_FALSE(Loader::PrepareProgramLaunch(system, unidentified, 0, 0, 0));

            const FileSys::NSP archive{nsp, MatrixLegacy, 2};
            CHECK(archive.GetProgramTitleID() == MatrixLegacy);
            CHECK_FALSE(Loader::PrepareProgramLaunch(system, nsp, MatrixLegacy, 2, 0));
            CHECK_FALSE(
                Loader::PrepareProgramLaunch(system, nsp, MatrixLegacy, 2, MatrixLegacy + 2));
        }
        SECTION("Index zero and full ID prefer the same installed source") {
            manual.AddEntry(FileSys::TitleType::Application, type, MatrixLegacy, base);
            const auto cold = Loader::GetLoader(system, nup, MatrixLegacy, 0);
            REQUIRE(cold);
            CHECK(cold->GetFile() == nup);
            manual.AddEntry(FileSys::TitleType::Application, type, MatrixEdition, indexed);
            const auto secondary = Loader::GetLoader(system, nup, TitleId, 1);
            REQUIRE(secondary);
            CHECK(secondary->GetFile() == indexed);
            for (u64 hint : {u64{}, MatrixLegacy}) {
                auto launch = Loader::PrepareProgramLaunch(system, nup, MatrixEdition, 0, hint);
                REQUIRE(launch);
                CHECK(launch->loader->GetFile() == base);
            }
        }
        SECTION("An embedded update whose code an external update replaces stays inactive") {
            const auto dump = tmp.path / "CodeOnlyUpdate";
            WriteMatrixContent(dump / "base", "base", true, false, MatrixLegacy);
            Put(dump / "updates/65536/exefs/main", "embedded");
            Put(dump / "updates/65536/exefs/main.npdm", BootNpdm(MatrixLegacy, false));
            versioned(MatrixLegacy,
                      ProgramNca(FileSys::GetUpdateTitleID(MatrixLegacy), MatrixLegacy));
            const auto launch =
                Loader::PrepareProgramLaunch(system, PackEditionFixture(dump, vfs), 0, 0, {});
            REQUIRE(launch);
            std::map<FileSys::PatchSource, bool> active;
            for (const auto& row : launch->patches)
                if (row.type == FileSys::PatchType::Update)
                    active[row.source] = row.enabled;
            CHECK(active == std::map<FileSys::PatchSource, bool>{
                                {FileSys::PatchSource::Embedded, false},
                                {FileSys::PatchSource::External, true}});
        }
        SECTION("An edition that only supplies control stays active under external code") {
            FileSys::NACP nacp;
            const std::string name = "native";
            std::ranges::copy(name, nacp.raw.language_entries.language_entries[0]
                                        .application_name.begin());
            const auto raw = nacp.GetRawBytes();
            const auto archive = tmp.path / "ControlOnlyEdition.nup";
            std::ofstream(archive, std::ios::binary) << BuildHandNup({
                {MatrixLegacy, 0, 0, "", "romfs", {{"romfs/base", "base"}}},
                {MatrixLegacy,
                 1,
                 65536,
                 "",
                 "",
                 {{"program1/exefs/main", "native"},
                  {"program1/exefs/main.npdm", BootNpdm(MatrixEdition, true)},
                  {"program1/control.nacp",
                   std::string(reinterpret_cast<const char*>(raw.data()), raw.size())}}},
            });
            versioned(MatrixEdition,
                      ProgramNca(FileSys::GetUpdateTitleID(MatrixEdition), MatrixEdition));
            const auto launch = Loader::PrepareProgramLaunch(
                system, vfs.OpenFile(archive.string(), FileSys::OpenMode::Read), 0, 0, {});
            REQUIRE(launch);
            REQUIRE(launch->id == MatrixEdition);
            FileSys::NACP control;
            REQUIRE(launch->loader->ReadControlData(control) == Loader::ResultStatus::Success);
            CHECK(control.GetApplicationName() == "native");
            std::map<FileSys::PatchSource, bool> active;
            for (const auto& row : launch->patches)
                if (row.type == FileSys::PatchType::Update)
                    active[row.source] = row.enabled;
            CHECK(active == std::map<FileSys::PatchSource, bool>{
                                {FileSys::PatchSource::Embedded, true},
                                {FileSys::PatchSource::External, true}});
        }
        SECTION("A disabled external update cannot supply standalone or missing code") {
            versioned(MatrixEdition, indexed);
            for (auto with_base : {false, true}) {
                if (with_base)
                    manual.AddEntry(FileSys::TitleType::Application, type, MatrixEdition,
                                    ProgramNca(MatrixEdition, {}));
                settings[MatrixLegacy] = {"ExternalUpdate@65536"};
                auto launch =
                    Loader::PrepareProgramLaunch(system, nup, MatrixLegacy, 1, MatrixEdition);
                REQUIRE(launch);
                CHECK(launch->loader->GetFile() == nup);
                settings.clear();
                launch = Loader::PrepareProgramLaunch(system, nup, MatrixLegacy, 1, MatrixEdition);
                REQUIRE(launch);
                CHECK(launch->loader->GetFileType() == Loader::FileType::NCA);
            }
        }
        SECTION("Packed executable fallback respects the same provider permissions as RomFS") {
            FileSys::PatchManager patches{TitleId, system.GetFileSystemController(),
                                          system.GetContentProvider()};
            CHECK(patches.SelectUpdate(type, update).file == update);
            Loader::AppLoader_NCA packed{empty, 0, {}, update};
            packed.PrepareForLaunch(system);
            FileSys::ProgramMetadata metadata;
            REQUIRE(packed.ReadProgramMetadata(metadata) == Loader::ResultStatus::Success);
            CHECK(metadata.GetTitleID() == TitleId);
            for (const auto* key : {"Update", "Update (NAND)", "Update (SDMC)"}) {
                settings[TitleId] = {key};
                CHECK_FALSE(patches.SelectUpdate(type, update).file);
            }
            settings.clear();
            auto installed = ProgramNca(FileSys::GetUpdateTitleID(TitleId), TitleId);
            versioned(TitleId, installed);
            const auto preferred = patches.SelectUpdate(type, update);
            CHECK(preferred.file == installed);
            CHECK(preferred.version == 65536U);
            settings[MatrixLegacy] = {"ExternalUpdate@65536"};
            CHECK_FALSE(patches.SelectUpdate(type, update).file);
            settings.clear();
            const auto update_id = FileSys::GetUpdateTitleID(TitleId);
            const auto control_type = FileSys::ContentRecordType::Control;
            auto packed_control = ControlNca(TitleId, "packed");
            auto installed_control = ControlNca(update_id, "installed");
            manual.AddEntryWithVersion(FileSys::TitleType::Update, control_type, update_id, 32768,
                                       "1.0.0", installed_control);
            const FileSys::NCA base_control{packed_control};
            const FileSys::NCA expected{installed_control};
            auto data = patches.PatchRomFS(&base_control, base_control.GetRomFS(), control_type,
                                           packed_control, false);
            REQUIRE(data);
            CHECK(data->ReadAllBytes() == expected.GetRomFS()->ReadAllBytes());
            manual.ClearAllEntries();
            manual.AddEntryWithVersion(FileSys::TitleType::Update, control_type, update_id, 32768,
                                       "1.0.0", installed_control);
            CHECK(patches.SelectUpdate(type, update).file == update);
        }
        SECTION("Historical permission covers all three sources exactly once") {
            settings[MatrixEdition] = {"Update@65536"};
            FileSys::StoreAddonSelection(MatrixLegacy, {}, {});
            const std::vector<std::string> expected{"Edition@65536", "EmbeddedUpdate@65536",
                                                    "ExternalUpdate@65536"};
            CHECK(settings[MatrixLegacy] == expected);
            FileSys::StoreAddonSelection(MatrixEdition, {}, {});
            CHECK(settings[MatrixLegacy] == expected);
        }
        SECTION("External control alone supplies the active version and stays on handoff") {
            const auto update_id = FileSys::GetUpdateTitleID(MatrixLegacy);
            manual.AddEntryWithVersion(FileSys::TitleType::Update,
                                       FileSys::ContentRecordType::Control, update_id, 65536,
                                       "1.0.0", ControlNca(update_id, "1.0.0"));
            auto launch = Loader::PrepareProgramLaunch(system, base, 0, 0, {});
            REQUIRE(launch);
            REQUIRE(launch->patches.size() == 1);
            CHECK(launch->patches.front().enabled);
            settings[MatrixLegacy] = {"ExternalUpdate@65536"};
            FileSys::NACP control;
            REQUIRE(launch->loader->ReadControlData(control) == Loader::ResultStatus::Success);
            CHECK(control.GetVersionString() == "1.0.0");
            auto disabled = Loader::PrepareProgramLaunch(system, base, 0, 0, {});
            REQUIRE(disabled);
            CHECK(disabled->loader->ReadControlData(control) ==
                  Loader::ResultStatus::ErrorNoControl);
            REQUIRE(disabled->patches.size() == 1);
            CHECK_FALSE(disabled->patches.front().enabled);
        }
        SECTION("A secondary program without control inherits the application control") {
            constexpr u64 application = 0x0100ABCD00200000ULL;
            manual.AddEntry(FileSys::TitleType::Application, FileSys::ContentRecordType::Meta,
                            application, ControlNca(application, "meta"));
            manual.AddEntry(FileSys::TitleType::Application, FileSys::ContentRecordType::Program,
                            application + 1, ProgramNca(application + 1, application + 1));
            manual.AddEntry(FileSys::TitleType::Application, FileSys::ContentRecordType::Control,
                            application, ControlNca(application, "parent"));
            const FileSys::PatchManager secondary{application + 1,
                                                  system.GetFileSystemController(), manual};
            const auto metadata = secondary.GetControlMetadata();
            REQUIRE(metadata.first);
            CHECK(metadata.first->GetVersionString() == "parent");
        }
        SECTION("A control update without NACP is not reported as the control version") {
            const auto update_id = FileSys::GetUpdateTitleID(MatrixLegacy);
            manual.AddEntryWithVersion(FileSys::TitleType::Update,
                                       FileSys::ContentRecordType::Control, update_id, 65536,
                                       "1.0.0", ControlNca(update_id, "1.0.0", "other.nacp"));
            const FileSys::PatchManager manager{MatrixLegacy, system.GetFileSystemController(),
                                                manual};
            std::optional<u32> used_version;
            CHECK_FALSE(manager.GetControlMetadata(&used_version).first);
            CHECK_FALSE(used_version);
        }
        SECTION("Newer control and older executable both contribute to an empty base") {
            versioned(TitleId, update);
            const auto update_id = FileSys::GetUpdateTitleID(TitleId);
            manual.AddEntryWithVersion(FileSys::TitleType::Update,
                                       FileSys::ContentRecordType::Control, update_id, 131072,
                                       "2.0.0", ControlNca(update_id, "2.0.0"));
            auto launch = Loader::PrepareProgramLaunch(system, empty, 0, 0, {});
            REQUIRE(launch);
            REQUIRE(launch->switch2);
            CHECK(launch->catalog.version == 0);
            CHECK_FALSE(launch->catalog.base_slot);
            CHECK(launch->catalog.update_slot == FileSys::ContentProviderUnionSlot::FrontendManual);
            REQUIRE(launch->patches.size() == 2);
            CHECK(std::ranges::all_of(launch->patches, &FileSys::Patch::enabled));
            FileSys::NACP control;
            REQUIRE(launch->loader->ReadControlData(control) == Loader::ResultStatus::Success);
            CHECK(control.GetVersionString() == "2.0.0");
        }
        SECTION("ARP preserves the installed catalog for mixed code and control") {
            class InstalledCatalog final : public FileSys::ManualContentProvider {
            public:
                std::optional<u32> GetEntryVersion(u64 id) const override {
                    if (HasEntry(id, FileSys::ContentRecordType::Control))
                        return 131072;
                    return {};
                }
            } installed;
            auto& kernel = system.Kernel();
            Kernel::KThread bootstrap{kernel};
            REQUIRE(
                Kernel::KThread::InitializeDummyThread(system, &bootstrap, nullptr).IsSuccess());
            kernel.SetCurrentEmuThread(&bootstrap);
            kernel.Initialize();
            SCOPE_EXIT {
                system.CoreTiming().ClearPendingEvents();
                kernel.Shutdown();
                kernel.SetCurrentEmuThread(nullptr);
                kernel.UnregisterKernelObject(&bootstrap);
            };
            const auto update_id = FileSys::GetUpdateTitleID(TitleId);
            const auto control_file = ControlNca(update_id, "2.0.0");
            installed.AddEntry(FileSys::TitleType::Application, type, TitleId, empty);
            installed.AddEntry(FileSys::TitleType::Update, FileSys::ContentRecordType::Control,
                               update_id, control_file);
            system.RegisterContentProvider(FileSys::ContentProviderUnionSlot::UserNAND, &installed);
            SCOPE_EXIT {
                system.RegisterContentProvider(FileSys::ContentProviderUnionSlot::UserNAND,
                                               nullptr);
            };
            versioned(TitleId, update);
            manual.AddEntryWithVersion(FileSys::TitleType::Update,
                                       FileSys::ContentRecordType::Control, update_id, 131072,
                                       "2.0.0", control_file);
            auto launch = Loader::PrepareProgramLaunch(system, empty, 0, 0, {});
            REQUIRE(launch);
            REQUIRE(launch->patches.size() == 2);
            REQUIRE(std::ranges::all_of(launch->patches, &FileSys::Patch::enabled));
            installed.ClearAllEntries();
            manual.ClearAllEntries();
            manual.AddEntry(FileSys::TitleType::Application, type, TitleId, empty);
            installed.AddEntry(FileSys::TitleType::Update, type, update_id, update);

            std::vector<u8> raw;
            Loader::ResultStatus result{};
            auto process = Service::AM::CreateResolvedApplicationProcess(
                raw, launch->loader, result, system, {}, false, &launch->catalog);
            REQUIRE(result == Loader::ResultStatus::Success);
            REQUIRE(process);
            Service::Glue::ApplicationLaunchProperty property{};
            REQUIRE(system.GetARPManager()
                        .GetProcessLaunchProperty(&property, TitleId, process->GetProcessId())
                        .IsSuccess());
            CHECK(property.title_id == TitleId);
            CHECK(property.version == 131072);
            CHECK(property.base_game_storage_id == FileSys::StorageId::NandUser);
            CHECK(property.update_storage_id == FileSys::StorageId::Host);
            CHECK(process->GetDisplayVersion() == "2.0.0");
        }
        SECTION("Frontend retains a failed preflight when the provider changes") {
            Service::AM::FrontendAppletParameters params{.program_id = MatrixLegacy};
            params.SetApplicationInitiatedProgramSwitch(2);
            params.PrepareLaunch(system, nsp);
            REQUIRE_FALSE(params.launch);
            const auto id = MatrixLegacy + 2;
            manual.AddEntry(FileSys::TitleType::Application, type, id, ProgramNca(id, id));
            REQUIRE(Loader::PrepareProgramLaunch(system, nsp, MatrixLegacy, 2, 0));
            params.PrepareLaunch(system, nsp);
            CHECK_FALSE(params.launch);
            params.SetApplicationInitiatedProgramSwitch(2);
            params.PrepareLaunch(system, nsp);
            REQUIRE(params.launch);
            CHECK(params.launch->id == id);
        }
        SECTION("NX uses the platform of the selected installed executable") {
            manual.AddEntry(FileSys::TitleType::Application, type, nx_id, ProgramNca(nx_id, nx_id));
            const auto update_id = FileSys::GetUpdateTitleID(nx_id);
            manual.AddEntryWithVersion(FileSys::TitleType::Update, type, update_id, 131072, "2.0.0",
                                       ProgramNca(update_id, nx_id));
            auto launch = Loader::PrepareProgramLaunch(system, nx, 0, 0, {});
            REQUIRE(launch);
            FileSys::ProgramMetadata metadata;
            REQUIRE(launch->loader->ReadProgramMetadata(metadata) == Loader::ResultStatus::Success);
            REQUIRE(metadata.GetTitleID() == nx_id);
            REQUIRE_FALSE(metadata.IsSwitch2());
            CHECK_FALSE(launch->switch2);
        }
        SECTION("NX observes source migration on reopening") {
            settings[nx_id] = {"Update@131072"};
            auto before = Loader::GetLoader(system, nx);
            REQUIRE(before);
            std::string old_version, new_version;
            REQUIRE(before->ReadDisplayVersion(old_version) == Loader::ResultStatus::Success);
            auto rows = before->ReadEmbeddedPatches();
            const auto row = std::ranges::find(rows, 131072U, &FileSys::Patch::numeric_version);
            REQUIRE(row != rows.end());
            CHECK(row->explicitly_disabled);
            CHECK_FALSE(row->enabled);
            FileSys::StoreAddonSelection(nx_id, {"EmbeddedUpdate@131072"},
                                         {"EmbeddedUpdate@131072"});
            REQUIRE(Loader::GetLoader(system, nx)->ReadDisplayVersion(new_version) ==
                    Loader::ResultStatus::Success);
            CHECK(new_version == old_version);
        }
        SECTION("Flat native update is discoverable by index alone") {
            const auto launch = Loader::PrepareProgramLaunch(system, loose, MatrixLegacy, 1, 0);
            REQUIRE(launch);
            CHECK(launch->id == MatrixEdition);
        }
        SECTION("Frontend keeps the guest target even if its provider changes") {
            manual.AddEntry(FileSys::TitleType::Application, type, MatrixLegacy, base);
            Service::AM::FrontendAppletParameters params;
            params.SetApplicationInitiatedProgramSwitch(0);
            params.launch =
                Loader::PrepareProgramLaunch(system, nup, MatrixEdition, 0, MatrixLegacy);
            REQUIRE(params.launch);
            manual.ClearAllEntries();
            auto* expected_loader = params.launch->loader.get();
            params.PrepareLaunch(system, loose);
            CHECK(params.launch->id == MatrixLegacy);
            CHECK(params.launch->loader.get() == expected_loader);
            CHECK(params.launch->launch_file == nup);
            CHECK(params.launch->loader->GetFile() == base);
        }
        SECTION("Cold boot of an empty base gets its platform from allowed update code") {
            versioned(TitleId, update);
            auto launch = Loader::PrepareProgramLaunch(system, empty, 0, 0, {});
            REQUIRE(launch);
            CHECK(launch->switch2);
            FileSys::ProgramMetadata meta;
            REQUIRE(launch->loader->ReadProgramMetadata(meta) == Loader::ResultStatus::Success);
            CHECK(meta.GetTitleID() == TitleId);
        }
        SECTION("An explicitly disabled sole external executable stays off until enabled") {
            versioned(TitleId, update);
            settings[MatrixLegacy] = {"ExternalUpdate@65536"};
            const auto launch = Loader::PrepareProgramLaunch(system, empty, 0, 0, {});
            REQUIRE(launch);
            REQUIRE(launch->patches.size() == 1);
            const auto& row = launch->patches.front();
            CHECK(row.required_for_start);
            CHECK(row.explicitly_disabled);
            CHECK_FALSE(row.enabled);
            const auto expected =
                fmt::format("ExternalUpdate@65536 ({:016X})", FileSys::GetUpdateTitleID(TitleId));
            CHECK(launch->MissingRequiredPackage() == expected);
            const auto direct = Loader::PrepareProgramLaunch(system, update, 0, 0, {});
            REQUIRE(direct);
            CHECK(direct->MissingRequiredPackage() == expected);
            CHECK_FALSE(Loader::PrepareProgramLaunch(system, update, TitleId, 0, TitleId));
            Kernel::KProcess never_started{system.Kernel()};
            CHECK(launch->loader->Load(never_started, system).first ==
                  Loader::ResultStatus::ErrorNoExeFS);
            std::vector<std::string> managed, disabled;
#ifdef QT_GUI_LIB
            QStandardItem item;
            QtCommon::SetVersionedUpdate(item, row);
            REQUIRE(item.isEnabled());
            REQUIRE(item.checkState() == Qt::Unchecked);
            CHECK(item.text().contains(QStringLiteral("Required to start")));
            REQUIRE(QtCommon::ReadVersionedUpdate(item, managed, disabled));
#else
            managed = {"ExternalUpdate@65536"};
            disabled = managed;
#endif
            FileSys::StoreAddonSelection(launch->id, disabled, managed);
            REQUIRE(
                Loader::PrepareProgramLaunch(system, empty, 0, 0, {})->MissingRequiredPackage() ==
                expected);
            disabled.clear();
#ifdef QT_GUI_LIB
            item.setCheckState(Qt::Checked);
            managed.clear();
            REQUIRE(QtCommon::ReadVersionedUpdate(item, managed, disabled));
#endif
            FileSys::StoreAddonSelection(launch->id, disabled, managed);
            const auto allowed = Loader::PrepareProgramLaunch(system, empty, 0, 0, {});
            REQUIRE(allowed);
            CHECK(allowed->MissingRequiredPackage().empty());
            REQUIRE(allowed->patches.size() == 1);
            REQUIRE(allowed->patches.front().enabled);
#ifdef QT_GUI_LIB
            QtCommon::SetVersionedUpdate(item, allowed->patches.front());
            CHECK_FALSE(item.isEnabled());
            CHECK(item.checkState() == Qt::Checked);
#endif
        }
        SECTION("A historical colliding edition supplies no layer on the legacy boot") {
            const auto legacy = tmp.path / "Historical";
            WriteMatrixContent(legacy / "base", "base", true, true, MatrixLegacy);
            WriteMatrixContent(legacy / "upgrade/393216", "edition", true, true, TitleId);
            auto file = PackEditionFixture(legacy, vfs);
            const auto launch = Loader::PrepareProgramLaunch(system, file, 0, 0, {});
            REQUIRE(launch);
            CHECK(launch->id == MatrixLegacy);
            const auto rows = launch->loader->ReadEmbeddedPatches();
            REQUIRE(rows.size() == 1);
            CHECK_FALSE(rows.front().explicitly_disabled);
            CHECK_FALSE(rows.front().enabled);
        }
    }
    if (!review_cases) SECTION("Format, permissions, competition and request form are independent") {
        constexpr u32 external_stack = 0x9000;
        auto& kernel = system.Kernel();
        Kernel::KThread bootstrap{kernel};
        REQUIRE(Kernel::KThread::InitializeDummyThread(system, &bootstrap, nullptr).IsSuccess());
        kernel.SetCurrentEmuThread(&bootstrap);
        kernel.Initialize();
        SCOPE_EXIT {
            system.CoreTiming().ClearPendingEvents();
            kernel.Shutdown();
            kernel.SetCurrentEmuThread(nullptr);
            kernel.UnregisterKernelObject(&bootstrap);
        };
        std::ofstream trace;
        if (const auto* path = std::getenv("ORCHID_LAUNCH_ROWS"))
            trace.open(path);
        const auto view = [](Loader::ProgramLaunch& launch) {
            auto& loader = *launch.loader;
            FileSys::ProgramMetadata meta;
            const auto npdm_status = loader.ReadProgramMetadata(meta);
            if (npdm_status == Loader::ResultStatus::Success) {
                CHECK(launch.switch2 == meta.IsSwitch2());
                CHECK(launch.id == meta.GetTitleID());
            }
            FileSys::NACP control;
            const auto control_status = loader.ReadControlData(control);
            FileSys::VirtualFile data;
            const auto rom_status = loader.ReadRomFS(data);
            std::vector<std::tuple<std::string, u32, bool, bool>> rows;
            for (const auto& patch : launch.patches)
                rows.emplace_back(patch.name, patch.numeric_version, patch.enabled,
                                  patch.explicitly_disabled);
            const auto directory = data ? FileSys::ExtractRomFS(data) : nullptr;
            REQUIRE(bool(directory) == (rom_status == Loader::ResultStatus::Success));
            auto files = PackedTree(directory);
            return std::tuple{
                launch.id,
                launch.switch2,
                loader.GetFile(),
                npdm_status,
                npdm_status == Loader::ResultStatus::Success ? meta.GetTitleID() : 0,
                control_status,
                control.GetRawBytes(),
                rom_status,
                files,
                rows,
                npdm_status == Loader::ResultStatus::Success ? meta.GetMainThreadPriority() : 0,
                npdm_status == Loader::ResultStatus::Success ? meta.GetMainThreadStackSize() : 0};
        };
        for (const auto& [file, family] :
             std::vector<std::pair<FileSys::VirtualFile, u64>>{{nsp, MatrixLegacy},
                                                               {base, MatrixLegacy},
                                                               {empty, TitleId},
                                                               {indexed, MatrixEdition},
                                                               {update, TitleId},
                                                               {nx, nx_id},
                                                               {native_nx, native_nx_id},
                                                               {nup, MatrixLegacy},
                                                               {loose, MatrixLegacy}}) {
            for (const bool competing : {false, true}) {
                manual.ClearAllEntries();
                if (competing) {
                    manual.AddEntry(FileSys::TitleType::Application, type, MatrixLegacy, base);
                    for (const u64 id : {MatrixEdition, TitleId}) {
                        versioned(id,
                                  ProgramNca(FileSys::GetUpdateTitleID(id), id, external_stack));
                    }
                    if (file == nx || file == native_nx) {
                        manual.AddEntry(FileSys::TitleType::Application, type, family,
                                        ProgramNca(family, family));
                        const auto update_id = FileSys::GetUpdateTitleID(family);
                        manual.AddEntryWithVersion(FileSys::TitleType::Update, type, update_id,
                                                   file == nx ? 131072 : 65536, "2.0.0",
                                                   ProgramNca(update_id, family, external_stack));
                    }
                }
                for (unsigned mask = 0; mask < 16; ++mask) {
                    const u32 version = file == nx ? 131072 : 65536;
                    const std::array prefixes{"Edition", "EmbeddedUpdate", "ExternalUpdate",
                                              "Update"};
                    settings.clear();
                    for (unsigned k = 0; k < prefixes.size(); ++k)
                        if (mask & (1U << k))
                            settings[family].push_back(fmt::format("{}@{}", prefixes[k], version));
                    const auto configured = settings;
                    for (size_t index : {0, 1, 2}) {
                        for (int request : {0, 1, 2, 3}) {
                            if (!request && index)
                                continue;
                            const std::optional<u64> target =
                                !request
                                    ? std::nullopt
                                    : std::optional<u64>{
                                          request == 1 ? 0
                                                       : FileSys::GetBaseTitleIDWithProgramIndex(
                                                             family, index)};
                            CAPTURE(file->GetName(), competing, mask, index, request);
                            settings = configured;
                            auto launch =
                                Loader::PrepareProgramLaunch(system, file, family, index, target);
                            Service::AM::FrontendAppletParameters params{.program_id = family};
                            if (request) {
                                params.SetApplicationInitiatedProgramSwitch(index);
                                params.target_program_id = *target;
                            }
                            if (request == 3)
                                params.launch = launch;
                            params.PrepareLaunch(system, file);
                            REQUIRE(bool(params.launch) == bool(launch));
                            if (!launch)
                                continue;
                            CHECK(view(*params.launch) == view(*launch));
                            if (request && *target)
                                CHECK(launch->id == *target);
                            if (request)
                                CHECK((launch->id & 0xff) == index);
                            if (request == 3)
                                CHECK(params.launch == launch);
                            const auto original = view(*params.launch);
                            std::vector<std::string> managed, disabled;
                            for (const auto& row : launch->patches) {
                                if (row.type != FileSys::PatchType::Update ||
                                    (row.source != FileSys::PatchSource::External &&
                                     row.source != FileSys::PatchSource::Embedded))
                                    continue;
#ifdef QT_GUI_LIB
                                QStandardItem item;
                                QtCommon::SetVersionedUpdate(item, row);
                                REQUIRE(QtCommon::ReadVersionedUpdate(item, managed, disabled));
                                CHECK(item.text().contains(QStringLiteral("In use")) ==
                                      (row.enabled && !row.required_for_start));
                                CHECK(item.text().contains(QStringLiteral("Required to start")) ==
                                      row.required_for_start);
                                CHECK((item.checkState() == Qt::Checked) ==
                                      !row.explicitly_disabled);
                                CHECK(item.isEnabled() ==
                                      (!row.required_for_start || row.explicitly_disabled));
#else
                                const auto prefix = row.source == FileSys::PatchSource::External
                                                        ? "ExternalUpdate"
                                                    : row.edition_update ? "Edition"
                                                                         : "EmbeddedUpdate";
                                managed.push_back(
                                    fmt::format("{}@{}", prefix, row.numeric_version));
                                if (row.explicitly_disabled)
                                    disabled.push_back(managed.back());
#endif
                                CHECK_FALSE((row.enabled && row.explicitly_disabled));
                                if (row.source == FileSys::PatchSource::External)
                                    CHECK(row.enabled ==
                                          launch->loader->UsesExternalUpdate(row.numeric_version));
                                if (trace.is_open())
                                    trace << int(row.source) << ' ' << row.numeric_version << ' '
                                          << row.edition_update << ' ' << row.enabled << ' '
                                          << row.explicitly_disabled << ' '
                                          << row.required_for_start << ' ' << managed.back()
                                          << '\n';
                            }
                            FileSys::StoreAddonSelection(launch->id, disabled, managed);
                            const auto reopened =
                                Loader::PrepareProgramLaunch(system, file, family, index, target);
                            REQUIRE(reopened);
                            CHECK(view(*reopened) == original);
                            auto* process = Kernel::KProcess::Create(kernel);
                            REQUIRE(process);
                            SCOPE_EXIT {
                                process->Close(kernel);
                            };
                            const auto [loaded, thread] =
                                params.launch->loader->Load(*process, system);
                            if (std::get<3>(original) != Loader::ResultStatus::Success) {
                                CHECK(loaded != Loader::ResultStatus::Success);
                                continue;
                            }
                            REQUIRE(loaded == Loader::ResultStatus::Success);
                            SCOPE_EXIT {
                                system.GetFileSystemController().UnregisterProcess(
                                    process->GetProcessId());
                            };
                            CHECK(process->GetProgramId() == params.launch->id);
                            REQUIRE(thread);
                            CHECK(thread->main_thread_priority == std::get<10>(original));
                            CHECK(thread->main_thread_stack_size == std::get<11>(original));
                            const bool external_active =
                                std::ranges::any_of(params.launch->patches, [](const auto& row) {
                                    return row.source == FileSys::PatchSource::External &&
                                           row.type == FileSys::PatchType::Update && row.enabled;
                                });
                            CHECK(external_active ==
                                  (thread->main_thread_stack_size == external_stack));
                            u64 mounted_id{};
                            std::shared_ptr<Service::FileSystem::SaveDataController> saves;
                            std::shared_ptr<Service::FileSystem::RomFsController> storage;
                            REQUIRE(system.GetFileSystemController()
                                        .OpenProcess(&mounted_id, &saves, &storage,
                                                     process->GetProcessId())
                                        .IsSuccess());
                            CHECK(mounted_id == params.launch->id);
                            const auto mounted = storage->OpenRomFSCurrentProcess();
                            CHECK(bool(mounted) ==
                                  (std::get<7>(original) == Loader::ResultStatus::Success));
                            if (mounted) {
                                const auto mounted_root = FileSys::ExtractRomFS(mounted);
                                REQUIRE(mounted_root);
                                CHECK(PackedTree(mounted_root) == std::get<8>(original));
                            }
                            CHECK(view(*params.launch) == original);
                        }
                    }
                }
            }
        }
    }
}

TEST_CASE("Review cases keep the prepared launch", "[core][launch-contract][launch-review]") {
    CheckLaunchContract(true);
}

TEST_CASE("Every boot request keeps the same executable, control and data on handoff",
          "[core][launch-contract]") {
    CheckLaunchContract(false);
}

namespace {

std::string ViewDifference(const std::optional<SwitchView>& lhs,
                           const std::optional<SwitchView>& rhs) {
    if (!lhs || !rhs)
        return fmt::format("present {} {}", bool(lhs), bool(rhs));
    std::string fields;
    [&]<size_t... I>(std::index_sequence<I...>) {
        ((std::get<I>(*lhs) != std::get<I>(*rhs) ? fields += fmt::format(" {}", I) : fields), ...);
    }(std::make_index_sequence<std::tuple_size_v<SwitchView>>{});
    return "differing fields:" + fields;
}

struct SwitchFixture {
    std::string name;
    FileSys::VirtualFile file;
    std::array<std::optional<u64>, 3> programs;
    bool cold_by_id;
    size_t cold_index = 0;
    bool loose_updates_cold_start = false;
};

struct SwitchTestSystem {
    ScopedSystemTestContext environment;
    Core::System system;
    FileSys::ManualContentProvider manual;
    TempDir tmp;
    FileSys::RealVfsFilesystem vfs;
    decltype(Settings::values.disabled_addons) saved = Settings::values.disabled_addons;

    SwitchTestSystem() {
        system.Initialize();
        system.RegisterContentProvider(FileSys::ContentProviderUnionSlot::FrontendManual, &manual);
        Settings::values.disabled_addons.clear();
    }
    ~SwitchTestSystem() {
        Settings::values.disabled_addons = saved;
    }

    void Provide(std::optional<u64> program) {
        manual.ClearAllEntries();
        if (program)
            manual.AddEntry(FileSys::TitleType::Application, FileSys::ContentRecordType::Program,
                            *program, ProgramNca(*program, *program));
    }

    std::vector<SwitchFixture> Fixtures() {
        std::vector<SwitchFixture> fixtures;
        fixtures.push_back({"packed nsp",
                            ProgramNsp({0x0100ABCD00070000, 0x0100ABCD00070001}),
                            {0x0100ABCD00070000, 0x0100ABCD00070001, {}},
                            true});
        fixtures.push_back({"packed nsp, programs 01/04",
                            ProgramNsp({0x0100ABCD000F0000, 0x0400ABCD000F0001}),
                            {0x0100ABCD000F0000, 0x0400ABCD000F0001, {}},
                            true});
        fixtures.push_back(
            {"nca", ProgramNca(MatrixLegacy, MatrixLegacy), {MatrixLegacy, {}, {}}, false});
        for (const auto& [name, first, second] : {
                 std::tuple{"two_programs_sole_update.nx", 0x0400ABCD00060000ULL,
                            std::optional<u64>{0x0400ABCD00060001ULL}},
                 std::tuple{"mixed_prefix_programs.nx", 0x0100ABCD000A0000ULL,
                            std::optional<u64>{0x0400ABCD000A0001ULL}},
                 std::tuple{"native_programs.nx", 0x0400ABCD000B0000ULL,
                            std::optional<u64>{0x0400ABCD000B0001ULL}},
                 std::tuple{"native_programs_mixed.nx", 0x0100ABCD000C0000ULL,
                            std::optional<u64>{0x0400ABCD000C0001ULL}},
                 std::tuple{"single_native_programs.nx", 0x0400ABCD000D0000ULL,
                            std::optional<u64>{0x0400ABCD000D0001ULL}},
                 std::tuple{"single_native_programs_mixed.nx", 0x0100ABCD000E0000ULL,
                            std::optional<u64>{0x0400ABCD000E0001ULL}},
                 std::tuple{"home_menu_native_extras.nx", 0x0400ABCD00050000ULL,
                            std::optional<u64>{}},
                 std::tuple{"standalone_update.nx", 0x0100123456780000ULL, std::optional<u64>{}},
             }) {
            fixtures.push_back({name,
                                vfs.OpenFile(std::string(ORCHID_NX_FIXTURE_DIR) + "/" + name,
                                             FileSys::OpenMode::Read),
                                {first, second, {}},
                                true});
        }
        size_t dumps = 0;
        for (const auto layout : {EditionLayout::Flat, EditionLayout::Numbered,
                                  EditionLayout::Direct, EditionLayout::Wrapped}) {
            for (const bool native_base : {false, true}) {
                for (const bool sibling : {false, true}) {
                    if (sibling && layout != EditionLayout::Wrapped)
                        continue;
                    for (const auto legacy : {UpdateContents::None, UpdateContents::Program}) {
                        const EditionCase c{native_base, legacy, UpdateContents::Program,
                                            layout,      false,  7,
                                            sibling};
                        const auto root = tmp.path / fmt::format("Dump{}", dumps++);
                        WriteMatrixDump(root, c);
                        std::array<std::optional<u64>, 3> programs;
                        for (size_t i = 0; i < programs.size(); ++i)
                            if (const auto expected = EditionOracle(c, true, true, i))
                                programs[i] = expected->id;
                        const auto cold = EditionOracle(c, true, true, {});
                        const size_t cold_index = cold && cold->id == programs[1] ? 1 : 0;
                        const auto label =
                            fmt::format("layout {} native {} sibling {} legacy {}", int(layout),
                                        native_base, sibling, int(legacy));
                        fixtures.push_back({"nup " + label, PackEditionFixture(root, vfs), programs,
                                            false, cold_index});
                        fixtures.push_back(
                            {"loose " + label,
                             Core::GetGameFileFromPath(system.GetFilesystem(), root.string()),
                             programs, false, cold_index,
                             layout == EditionLayout::Flat && legacy == UpdateContents::Program});
                    }
                }
            }
        }
        return fixtures;
    }
};

}

TEST_CASE("A program switch from any running program matches the target's cold start",
          "[core][launch-contract][launch-switch]") {
    SwitchTestSystem harness;
    auto& system = harness.system;
    std::ofstream table;
    if (const auto* path = std::getenv("ORCHID_SWITCH_TABLE"))
        table.open(path);
    for (const auto& fixture : harness.Fixtures()) {
        REQUIRE(fixture.file);
        const auto& programs = fixture.programs;
        for (const bool installed : {false, true}) {
            CAPTURE(fixture.name, installed);
            harness.Provide(installed ? programs[0] : std::nullopt);
            const auto cold = Loader::PrepareProgramLaunch(system, fixture.file, 0, 0, {});
            CHECK(cold);
            if (!cold)
                continue;
            std::array<std::shared_ptr<Loader::ProgramLaunch>, 3> cold_starts;
            if (!fixture.loose_updates_cold_start) {
                CHECK(cold->id == *programs[fixture.cold_index]);
                cold_starts[fixture.cold_index] = cold;
            }
            std::array<std::optional<SwitchView>, 3> switch_views;
            for (size_t i = 0; fixture.cold_by_id && i < programs.size(); ++i) {
                if (!programs[i] || cold_starts[i])
                    continue;
                CAPTURE(i);
                cold_starts[i] =
                    Loader::PrepareProgramLaunch(system, fixture.file, *programs[i], 0, {});
                CHECK(cold_starts[i]);
                if (cold_starts[i])
                    CHECK(cold_starts[i]->id == *programs[i]);
            }
            for (size_t running = 0; running < programs.size(); ++running) {
                if (!programs[running])
                    continue;
                const u64 running_id = *programs[running];
                for (size_t i = 0; i < programs.size(); ++i) {
                    for (const bool full_id : {false, true}) {
                        CAPTURE(running, i, full_id);
                        const u64 requested =
                            full_id ? programs[i].value_or((running_id & ~0x1FFFULL) + i) : 0;
                        const auto launch = Loader::PrepareProgramLaunch(system, fixture.file,
                                                                         running_id, i, requested);
                        if (table.is_open())
                            table << fmt::format(
                                "{} | installed {} | {:016X} -> {} by {} | "
                                "expected {} | got {}\n",
                                fixture.name, installed, running_id, i,
                                full_id ? "full id" : "index",
                                programs[i] ? fmt::format("{:016X}", *programs[i]) : "refused",
                                launch ? fmt::format("{:016X}", launch->id) : "refused");
                        CHECK(bool(launch) == programs[i].has_value());
                        if (!launch || !programs[i])
                            continue;
                        CHECK(launch->id == *programs[i]);
                        if (installed)
                            continue;
                        const auto view = ViewOfSwitch(launch);
                        if (cold_starts[i]) {
                            const auto cold_view = ViewOfSwitch(cold_starts[i]);
                            INFO(ViewDifference(view, cold_view));
                            CHECK(view == cold_view);
                        }
                        if (!switch_views[i])
                            switch_views[i] = view;
                        INFO(ViewDifference(view, switch_views[i]));
                        CHECK(view == switch_views[i]);
                        if (full_id) {
                            const u64 foreign = running_id ^ (0x05ULL << 56);
                            CHECK(ViewOfSwitch(Loader::PrepareProgramLaunch(
                                      system, fixture.file, foreign, i, requested)) == view);
                        }
                    }
                }
            }
            if (programs[0] && programs[1]) {
                u64 current = *programs[0];
                for (const size_t i : {1, 0, 1, 0}) {
                    CAPTURE(i);
                    const auto launch =
                        Loader::PrepareProgramLaunch(system, fixture.file, current, i, 0);
                    CHECK(launch);
                    if (!launch)
                        break;
                    CHECK(launch->id == *programs[i]);
                    current = launch->id;
                    if (!installed)
                        CHECK(ViewOfSwitch(launch) == switch_views[i]);
                }
            }
        }
    }
    const auto bundle = ProgramNsp({0x0100ABCD00080000, 0x0100ABCD00090000, 0x0100ABCD00090001});
    harness.Provide(std::nullopt);
    for (const auto& [running_id, index, expected] :
         {std::tuple{0x0100ABCD00090000ULL, size_t{0}, 0x0100ABCD00090000ULL},
          std::tuple{0x0100ABCD00090000ULL, size_t{1}, 0x0100ABCD00090001ULL},
          std::tuple{0x0100ABCD00090001ULL, size_t{0}, 0x0100ABCD00090000ULL},
          std::tuple{0x0100ABCD00080000ULL, size_t{0}, 0x0100ABCD00080000ULL}}) {
        CAPTURE(running_id, index);
        const auto launch = Loader::PrepareProgramLaunch(system, bundle, running_id, index, 0);
        CHECK(launch);
        if (launch)
            CHECK(launch->id == expected);
    }
}

TEST_CASE("Index and full-ID program switches agree for every program pair",
          "[core][launch-contract][launch-switch-parity]") {
    SwitchTestSystem harness;
    for (const auto& fixture : harness.Fixtures()) {
        REQUIRE(fixture.file);
        const auto& programs = fixture.programs;
        for (const bool installed : {false, true}) {
            harness.Provide(installed ? programs[0] : std::nullopt);
            for (size_t running = 0; running < programs.size(); ++running) {
                for (size_t i = 0; i < programs.size(); ++i) {
                    if (!programs[running] || !programs[i])
                        continue;
                    CAPTURE(fixture.name, installed, running, i);
                    const auto by_index = Loader::PrepareProgramLaunch(harness.system, fixture.file,
                                                                       *programs[running], i, 0);
                    const auto by_id = Loader::PrepareProgramLaunch(
                        harness.system, fixture.file, *programs[running], i, *programs[i]);
                    CHECK(bool(by_index) == bool(by_id));
                    CHECK(by_id);
                    if (by_index && by_id) {
                        CHECK(by_index->id == by_id->id);
                        INFO(ViewDifference(ViewOfSwitch(by_index), ViewOfSwitch(by_id)));
                        CHECK(ViewOfSwitch(by_index) == ViewOfSwitch(by_id));
                    }
                }
            }
        }
    }
}

TEST_CASE("Program switches stay inside the running application of a multi-application NX",
          "[core][launch-contract][launch-switch]") {
    SwitchTestSystem harness;
    const auto file =
        harness.vfs.OpenFile(std::string(ORCHID_NX_FIXTURE_DIR) + "/two_platform_applications.nx",
                             FileSys::OpenMode::Read);
    REQUIRE(file);
    constexpr u64 nx_program = 0x0100ABCD00100000;
    constexpr u64 edition = 0x0400ABCD00100000;
    constexpr u64 edition_extra = 0x0400ABCD00100001;
    for (const auto& [running_id, index, requested, expected] : {
             std::tuple{edition, size_t{1}, u64{0}, std::optional{edition_extra}},
             std::tuple{edition, size_t{1}, edition_extra, std::optional{edition_extra}},
             std::tuple{edition_extra, size_t{0}, u64{0}, std::optional{edition}},
             std::tuple{edition_extra, size_t{0}, edition, std::optional{edition}},
             std::tuple{nx_program, size_t{0}, u64{0}, std::optional{nx_program}},
             std::tuple{nx_program, size_t{0}, nx_program, std::optional{nx_program}},
             std::tuple{nx_program, size_t{1}, u64{0}, std::optional<u64>{}},
         }) {
        CAPTURE(running_id, index, requested);
        const auto launch =
            Loader::PrepareProgramLaunch(harness.system, file, running_id, index, requested);
        CHECK(bool(launch) == expected.has_value());
        if (launch && expected)
            CHECK(launch->id == *expected);
    }
    const auto single = harness.vfs.OpenFile(
        std::string(ORCHID_NX_FIXTURE_DIR) + "/single_native_programs.nx", FileSys::OpenMode::Read);
    REQUIRE(single);
    for (const auto& [index, loaded] : {std::pair{size_t{1}, 0x0400ABCD000D0001ULL},
                                        std::pair{size_t{2}, 0x0400ABCD000D0000ULL}}) {
        CAPTURE(index);
        Loader::AppLoader_NX loader{harness.system, single, 0x0400ABCD000D0000, index};
        u64 id{};
        REQUIRE(loader.ReadProgramId(id) == Loader::ResultStatus::Success);
        CHECK(id == loaded);
    }
}

TEST_CASE("NUP converts a dump whose folder name contains dots", "[nup]") {
    TempDir t;
    for (const char* name : {"Mario Wonder v1.2.1", "dump.1.2.1", "Zelda Ünï v1.0", "Super Mario Bros. Wonder", "a..b", ".hid.den", "Game 1.2.1 [0100.]"}) {
        const auto root = t.path / name;
        MakeDump(root);
        const auto archive = FileSys::Nup::DefaultArchivePath(root);
        REQUIRE(archive == t.path / (std::string{name} + ".nup"));
        REQUIRE(FileSys::Nup::PackDump(root, archive) == FileSys::Nup::PackResult::Success);
        REQUIRE(fs::exists(archive));
        REQUIRE(FileSys::Nup::DefaultExtractPath(archive) == root);
        REQUIRE(Loader::GuessFromFilename(archive.filename().string()) == Loader::FileType::NUP);
        REQUIRE(FileSys::Nup::ReadNupMetadata(archive).has_value());
    }
}

static void PutPackage(const fs::path& dir, std::string_view tag) {
    Put(dir / "exefs/main", std::string{tag} + " main");
    Put(dir / "exefs/main.npdm", Npdm(TitleId));
    Put(dir / "romfs/file", std::string{tag} + " rom");
}

static fs::path MakeBaseDump(const fs::path& root) {
    PutPackage(root / "base", "base");
    return root;
}

TEST_CASE("NUP refuses an update folder without a numeric title version and names it", "[nup]") {
    for (const char* name : {"1.2.1", "1.2", "01.02", "v1.2.1"}) {
        TempDir t;
        const auto root = MakeBaseDump(t.path / "Wonder 1.2.1");
        PutPackage(root / "updates" / name, "update");
        PutPackage(root / "updates/327680", "numeric");
        const auto archive = t.path / "Wonder.nup";
        FileSys::Nup::PackOptions options;
        options.delete_sources = true;
        std::string error;
        INFO(name);
        REQUIRE(FileSys::Nup::PackDump(root, archive, options, {}, nullptr, &error) ==
                FileSys::Nup::PackResult::InvalidSource);
        REQUIRE(error.find((fs::path{"updates"} / name).generic_string()) != std::string::npos);
        REQUIRE(error.find("numeric title version") != std::string::npos);
        REQUIRE_FALSE(fs::exists(archive));
        REQUIRE(fs::exists(root / "updates" / name / "exefs/main"));
        REQUIRE(fs::exists(root / "updates/327680/exefs/main"));
    }
}

TEST_CASE("NUP gives an update-only dump with a dotted folder the same clear error", "[nup]") {
    TempDir t;
    const auto root = t.path / "Wonder";
    PutPackage(root / "updates/1.2.1", "update");
    std::string error;
    REQUIRE(FileSys::Nup::PackDump(root, t.path / "Wonder.nup", {}, {}, nullptr, &error) ==
            FileSys::Nup::PackResult::InvalidSource);
    REQUIRE(error.find("updates") != std::string::npos);
    REQUIRE(error.find("1.2.1") != std::string::npos);
    REQUIRE(error.find("numeric title version") != std::string::npos);
    const auto found = FileSys::Nup::DumpRootFromMain(root / "updates/1.2.1/exefs");
    REQUIRE(found.has_value());
    REQUIRE(*found == root);
    Put(t.path / "Plain/exefs/notes.txt", "x");
    REQUIRE_FALSE(FileSys::Nup::DumpRootFromMain(t.path / "Plain/exefs").has_value());
}

TEST_CASE("NUP ignores helper folders under updates that are not versions", "[nup]") {
    TempDir t;
    const auto root = MakeBaseDump(t.path / "Wonder");
    PutPackage(root / "updates/327680", "update");
    Put(root / "updates/backup/romfs/README", "notes");
    Put(root / "updates/notes/exefs/README", "notes");
    const auto archive = t.path / "Wonder.nup";
    std::string error;
    REQUIRE(FileSys::Nup::PackDump(root, archive, {}, {}, nullptr, &error) ==
            FileSys::Nup::PackResult::Success);
    INFO(error);
    FileSys::RealVfsFilesystem real;
    NupContainer nup{real.OpenFile(archive.string(), FileSys::OpenMode::Read)};
    REQUIRE(nup.GetPackages().size() == 2);
    REQUIRE(nup.GetPackages()[1].version == 327680);
}

TEST_CASE("NUP rejects two update folders with the same version before removing sources",
          "[nup]") {
    TempDir t;
    const auto root = MakeBaseDump(t.path / "Wonder");
    PutPackage(root / "updates/327680", "a");
    PutPackage(root / "updates/0327680", "b");
    const auto archive = t.path / "Wonder.nup";
    FileSys::Nup::PackOptions options;
    options.delete_sources = true;
    std::string error;
    REQUIRE(FileSys::Nup::PackDump(root, archive, options, {}, nullptr, &error) ==
            FileSys::Nup::PackResult::InvalidSource);
    REQUIRE(error.find("327680") != std::string::npos);
    REQUIRE_FALSE(fs::exists(archive));
    REQUIRE(fs::exists(root / "updates/327680/exefs/main"));
    REQUIRE(fs::exists(root / "updates/0327680/exefs/main"));
}

TEST_CASE("NUP refuses a dotted update folder that holds only the edition program", "[nup]") {
    for (const char* layout : {"program1", "program/program1"}) {
        TempDir t;
        const auto root = MakeBaseDump(t.path / "Wonder");
        PutPackage(root / "updates/1.2.1" / layout, "edition");
        std::string error;
        INFO(layout);
        REQUIRE(FileSys::Nup::PackDump(root, t.path / "Wonder.nup", {}, {}, nullptr, &error) ==
                FileSys::Nup::PackResult::InvalidSource);
        REQUIRE(error.find("updates") != std::string::npos);
        REQUIRE(error.find("1.2.1") != std::string::npos);
        REQUIRE(error.find("numeric title version") != std::string::npos);
    }
}

TEST_CASE("NUP refuses a dotted RomFS-only update that carries its own control", "[nup]") {
    for (const char* control : {"control.nacp", "control/control.nacp"}) {
        TempDir t;
        const auto root = MakeBaseDump(t.path / "Wonder");
        Put(root / "updates/1.2.1/romfs/file", "update rom");
        Put(root / "updates/1.2.1" / control, std::string(0x4000, 'n'));
        Put(root / "updates/backup/romfs/README", "notes");
        std::string error;
        INFO(control);
        REQUIRE(FileSys::Nup::PackDump(root, t.path / "Wonder.nup", {}, {}, nullptr, &error) ==
                FileSys::Nup::PackResult::InvalidSource);
        REQUIRE(error.find("1.2.1") != std::string::npos);
        REQUIRE(error.find("numeric title version") != std::string::npos);
    }
}

TEST_CASE("NUP ignores helper folders whatever control.nacp the working directory holds", "[nup]") {
    TempDir t;
    const auto cwd = t.path / "cwd";
    Put(cwd / "control.nacp", std::string(0x4000, 'n'));
    const auto root = MakeBaseDump(t.path / "Wonder");
    PutPackage(root / "updates/327680", "update");
    Put(root / "updates/backup/romfs/README", "notes");
    Put(root / "updates/notes/exefs/README", "notes");
    const auto previous = fs::current_path();
    fs::current_path(cwd);
    const auto result = FileSys::Nup::PackDump(root, t.path / "Wonder.nup");
    fs::current_path(previous);
    REQUIRE(result == FileSys::Nup::PackResult::Success);
}

namespace {

class NupRomFSView {
public:
    explicit NupRomFSView(const fs::path& archive)
        : loader{vfs.OpenFile(archive.string(), FileSys::OpenMode::Read)} {
        REQUIRE(loader.ReadRomFS(romfs_file) == Loader::ResultStatus::Success);
        root = FileSys::ExtractRomFS(romfs_file);
        REQUIRE(root != nullptr);
    }

    [[nodiscard]] std::optional<std::string> File(std::string_view name) const {
        const auto file = root->GetFile(std::string{name});
        return file != nullptr ? std::optional<std::string>(Read(file)) : std::nullopt;
    }

private:
    FileSys::RealVfsFilesystem vfs;
    Loader::AppLoader_NUP loader;
    FileSys::VirtualFile romfs_file;
    FileSys::VirtualDir root;
};

}

TEST_CASE("NUP layers a Switch 2 Edition's upgrade pack over the update", "[nup][nup-upgrade-pack]") {
    constexpr u64 ProgramId = TitleId + 1;
    TempDir tmp;
    const auto root = tmp.path / "dump";
    Put(root / "base/exefs/main", "main");
    Put(root / "base/exefs/main.npdm", Npdm(ProgramId));
    Put(root / "base/romfs/title.bin", "base title");
    Put(root / "updates/65536/exefs/main", "update main");
    Put(root / "updates/65536/exefs/main.npdm", Npdm(ProgramId));
    Put(root / "updates/65536/romfs/title.bin", "update title");
    Put(root / "updates/65536/romfs/update_only.bin", "update only");
    Put(root / "dlc/0100ABCD00011001/0/romfs/System/AoCUpgradeVersion.txt", "120");
    Put(root / "dlc/0100ABCD00011001/0/romfs/title.bin", "pack title");
    Put(root / "dlc/0100ABCD00011001/0/romfs/pack_only.bin", "pack only");
    const auto archive = tmp.path / "game.nup";
    REQUIRE(FileSys::Nup::PackDump(root, archive) == FileSys::Nup::PackResult::Success);

    const NupRomFSView romfs{archive};
    CHECK(romfs.File("title.bin") == "pack title");
    CHECK(romfs.File("update_only.bin") == "update only");
    CHECK(romfs.File("pack_only.bin") == "pack only");
}

TEST_CASE("NUP picks the newest marked upgrade pack over older packs and plain add-ons",
          "[nup][nup-upgrade-pack]") {
    constexpr u64 ProgramId = TitleId + 1;
    TempDir tmp;
    const auto root = tmp.path / "dump";
    Put(root / "base/exefs/main", "main");
    Put(root / "base/exefs/main.npdm", Npdm(ProgramId));
    Put(root / "base/romfs/title.bin", "base title");
    Put(root / "dlc/0100ABCD00011001/0/romfs/System/AoCUpgradeVersion.txt", "100");
    Put(root / "dlc/0100ABCD00011001/0/romfs/title.bin", "v0 pack");
    Put(root / "dlc/0100ABCD00011001/65536/romfs/System/Table.Nin_Ounce_NVN2.byml", "ounce");
    Put(root / "dlc/0100ABCD00011001/65536/romfs/title.bin", "v1 pack");
    Put(root / "dlc/0100ABCD00011002/131072/romfs/title.bin", "plain dlc");
    Put(root / "dlc/0100ABCD00011003/0/romfs/System/AoCUpgradeVersion.txt", "090");
    Put(root / "dlc/0100ABCD00011003/0/romfs/title.bin", "older pack");
    const auto archive = tmp.path / "game.nup";
    REQUIRE(FileSys::Nup::PackDump(root, archive) == FileSys::Nup::PackResult::Success);

    const NupRomFSView romfs{archive};
    CHECK(romfs.File("title.bin") == "v1 pack");
}

TEST_CASE("NUP keeps non-upgrade add-on content out of the program RomFS",
          "[nup][nup-upgrade-pack]") {
    SECTION("an add-on of the program itself") {
        TempDir tmp;
        const auto root = tmp.path / "own";
        Put(root / "base/exefs/main", "main");
        Put(root / "base/exefs/main.npdm", Npdm(TitleId));
        Put(root / "base/romfs/title.bin", "base title");
        Put(root / "dlc/0400ABCD00011001/0/romfs/System/AoCUpgradeVersion.txt", "120");
        Put(root / "dlc/0400ABCD00011001/0/romfs/addon.bin", "addon data");
        const auto archive = tmp.path / "own.nup";
        REQUIRE(FileSys::Nup::PackDump(root, archive) == FileSys::Nup::PackResult::Success);

        const NupRomFSView romfs{archive};
        CHECK(romfs.File("addon.bin") == std::nullopt);
    }

    SECTION("a Switch 1 add-on without the upgrade marker") {
        TempDir tmp;
        const auto root = tmp.path / "unmarked";
        Put(root / "base/exefs/main", "main");
        Put(root / "base/exefs/main.npdm", Npdm(TitleId + 1));
        Put(root / "base/romfs/title.bin", "base title");
        Put(root / "updates/65536/exefs/main", "update main");
        Put(root / "updates/65536/exefs/main.npdm", Npdm(TitleId + 1));
        Put(root / "updates/65536/romfs/title.bin", "update title");
        Put(root / "dlc/0100ABCD00011001/0/romfs/addon.bin", "addon data");
        const auto archive = tmp.path / "unmarked.nup";
        REQUIRE(FileSys::Nup::PackDump(root, archive) == FileSys::Nup::PackResult::Success);

        const NupRomFSView romfs{archive};
        CHECK(romfs.File("addon.bin") == std::nullopt);
        CHECK(romfs.File("title.bin") == "update title");
    }

    SECTION("a Switch 1 program with a marked Switch 1 add-on") {
        constexpr u64 Switch1Program = 0x0100ABCD00010000ULL;
        TempDir tmp;
        const auto root = tmp.path / "switch1";
        Put(root / "base/exefs/main", "main");
        Put(root / "base/exefs/main.npdm", Npdm(Switch1Program));
        Put(root / "base/romfs/title.bin", "switch1 base");
        Put(root / "dlc/0100ABCD00011001/0/romfs/System/AoCUpgradeVersion.txt", "120");
        Put(root / "dlc/0100ABCD00011001/0/romfs/addon.bin", "addon data");
        const auto archive = tmp.path / "switch1.nup";
        REQUIRE(FileSys::Nup::PackDump(root, archive) == FileSys::Nup::PackResult::Success);

        const NupRomFSView romfs{archive};
        CHECK(romfs.File("addon.bin") == std::nullopt);
    }

    SECTION("an unrelated Switch 1 add-on with the upgrade marker") {
        TempDir tmp;
        const auto root = tmp.path / "foreign";
        Put(root / "base/exefs/main", "main");
        Put(root / "base/exefs/main.npdm", Npdm(TitleId + 1));
        Put(root / "base/romfs/title.bin", "base title");
        Put(root / "dlc/0100ABCD00021001/0/romfs/System/AoCUpgradeVersion.txt", "120");
        Put(root / "dlc/0100ABCD00021001/0/romfs/addon.bin", "foreign data");
        const auto archive = tmp.path / "foreign.nup";
        REQUIRE(FileSys::Nup::PackDump(root, archive) == FileSys::Nup::PackResult::Success);

        const NupRomFSView romfs{archive};
        CHECK(romfs.File("addon.bin") == std::nullopt);
    }
}

namespace {

constexpr u64 EditionProgramId = TitleId + 1;
constexpr u64 UpgradePackId = 0x0100ABCD00011001ULL;
constexpr u64 PlainDlcId = 0x0100ABCD00011002ULL;

fs::path PackEditionWithAddons(const fs::path& dir, bool upgrade_pack, bool plain_dlc) {
    const auto root = dir / "dump";
    Put(root / "base/exefs/main", "main");
    Put(root / "base/exefs/main.npdm", Npdm(EditionProgramId));
    Put(root / "base/romfs/title.bin", "base title");
    if (upgrade_pack) {
        Put(root / "dlc/0100ABCD00011001/0/romfs/System/AoCUpgradeVersion.txt", "120");
        Put(root / "dlc/0100ABCD00011001/0/romfs/title.bin", "pack title");
    }
    if (plain_dlc) {
        Put(root / "dlc/0100ABCD00011002/65536/romfs/dlc.bin", "dlc data");
    }
    const auto archive = dir / "game.nup";
    REQUIRE(FileSys::Nup::PackDump(root, archive) == FileSys::Nup::PackResult::Success);
    return archive;
}

struct EditionAddons {
    std::vector<std::string> rows;
    std::vector<u32> listed;
    u32 counted{};
    std::optional<std::string> title;
};

EditionAddons BootEditionAddons(const fs::path& archive, bool dlc_disabled) {
    auto& disabled = Settings::values.disabled_addons[EditionProgramId];
    const auto saved = disabled;
    disabled = dlc_disabled ? std::vector<std::string>{"DLC"} : std::vector<std::string>{};
    SCOPE_EXIT {
        disabled = saved;
    };

    EditionAddons out;
    FileSys::RealVfsFilesystem real;
    Loader::AppLoader_NUP loader{real.OpenFile(archive.string(), FileSys::OpenMode::Read)};
    for (const auto& patch : loader.ReadEmbeddedPatches()) {
        if (patch.type == FileSys::PatchType::Edition || patch.type == FileSys::PatchType::DLC) {
            out.rows.push_back(fmt::format(
                "{} {} {:016X} {}", patch.type == FileSys::PatchType::DLC ? "dlc" : "info",
                patch.name, patch.title_id, patch.enabled ? "on" : "off"));
        }
    }
    FileSys::VirtualFile romfs_file;
    REQUIRE(loader.ReadRomFS(romfs_file) == Loader::ResultStatus::Success);
    if (const auto file = FileSys::ExtractRomFS(romfs_file)->GetFile("title.bin")) {
        out.title = Read(file);
    }

    ScopedSystemTestContext environment;
    Core::System system;
    system.Initialize();
    auto& kernel = system.Kernel();
    Kernel::KThread bootstrap{kernel};
    REQUIRE(Kernel::KThread::InitializeDummyThread(system, &bootstrap, nullptr).IsSuccess());
    kernel.SetCurrentEmuThread(&bootstrap);
    kernel.Initialize();
    SCOPE_EXIT {
        system.CoreTiming().ClearPendingEvents();
        kernel.Shutdown();
        kernel.SetCurrentEmuThread(nullptr);
        kernel.UnregisterKernelObject(&bootstrap);
    };
    auto* process = Kernel::KProcess::Create(kernel);
    Kernel::Svc::CreateProcessParameter params{};
    params.program_id = EditionProgramId;
    REQUIRE(process->Initialize(kernel, params, kernel.GetSystemResourceLimit(), false)
                .IsSuccess());
    Kernel::KProcess::Register(kernel, process);
    kernel.AppendNewProcess(process);
    SCOPE_EXIT {
        kernel.RemoveProcess(process);
        process->Close(kernel);
    };
    const u64 pid = process->GetProcessId();
    REQUIRE(loader.RegisterProcessRomFS(system, pid).IsSuccess());
    SCOPE_EXIT {
        system.GetFileSystemController().UnregisterProcess(pid);
    };

    Service::AOC::IAddOnContentManager aoc{system};
    REQUIRE(aoc.CountAddOnContent(&out.counted, {pid}).IsSuccess());
    std::array<u32, 8> ids{};
    u32 listed{};
    REQUIRE(aoc.ListAddOnContent(&listed,
                                 std::span<u8>{reinterpret_cast<u8*>(ids.data()), sizeof(ids)},
                                 0, static_cast<u32>(ids.size()), {pid})
                .IsSuccess());
    out.listed.assign(ids.begin(), ids.begin() + listed);
    return out;
}

}

TEST_CASE("NUP shows a Switch 2 Edition's upgrade pack as part of the edition, not as DLC",
          "[nup][nup-upgrade-pack]") {
    TempDir tmp;
    const auto archive = PackEditionWithAddons(tmp.path, true, false);
    const std::vector<std::string> rows{
        "info Switch 2 Edition 0400ABCD00010001 on",
        "info Switch 2 Upgrade Pack 0100ABCD00011001 on",
    };

    for (const bool dlc_disabled : {false, true}) {
        CAPTURE(dlc_disabled);
        const auto addons = BootEditionAddons(archive, dlc_disabled);
        CHECK(addons.rows == rows);
        CHECK(addons.title == "pack title");
        CHECK(addons.counted == 1);
        CHECK(addons.listed == std::vector<u32>{UpgradePackId & 0x7FF});
    }
}

TEST_CASE("NUP keeps a Switch 2 Edition's plain DLC switchable", "[nup][nup-upgrade-pack]") {
    TempDir tmp;
    const auto archive = PackEditionWithAddons(tmp.path, false, true);

    const auto enabled = BootEditionAddons(archive, false);
    CHECK(enabled.rows == std::vector<std::string>{"info Switch 2 Edition 0400ABCD00010001 on",
                                                   "dlc DLC 0100ABCD00011002 on"});
    CHECK(enabled.title == "base title");
    CHECK(enabled.counted == 1);
    CHECK(enabled.listed == std::vector<u32>{PlainDlcId & 0x7FF});

    const auto disabled = BootEditionAddons(archive, true);
    CHECK(disabled.rows == std::vector<std::string>{"info Switch 2 Edition 0400ABCD00010001 on",
                                                    "dlc DLC 0100ABCD00011002 off"});
    CHECK(disabled.counted == 0);
    CHECK(disabled.listed.empty());
}

TEST_CASE("NUP switches off a Switch 2 Edition's DLC without its upgrade pack",
          "[nup][nup-upgrade-pack]") {
    TempDir tmp;
    const auto archive = PackEditionWithAddons(tmp.path, true, true);

    const auto enabled = BootEditionAddons(archive, false);
    CHECK(enabled.rows ==
          std::vector<std::string>{"info Switch 2 Edition 0400ABCD00010001 on",
                                   "info Switch 2 Upgrade Pack 0100ABCD00011001 on",
                                   "dlc DLC 0100ABCD00011002 on"});
    CHECK(enabled.title == "pack title");
    CHECK(enabled.counted == 2);
    CHECK(enabled.listed == std::vector<u32>{UpgradePackId & 0x7FF, PlainDlcId & 0x7FF});

    const auto disabled = BootEditionAddons(archive, true);
    CHECK(disabled.rows ==
          std::vector<std::string>{"info Switch 2 Edition 0400ABCD00010001 on",
                                   "info Switch 2 Upgrade Pack 0100ABCD00011001 on",
                                   "dlc DLC 0100ABCD00011002 off"});
    CHECK(disabled.title == "pack title");
    CHECK(disabled.counted == 1);
    CHECK(disabled.listed == std::vector<u32>{UpgradePackId & 0x7FF});
}

TEST_CASE("NUP removes only Orchid temporary spill files left by earlier runs",
          "[nup][nup_spill_cleanup]") {
    TempDir t;
    const auto dir = t.path / "spill";
    const auto dead_low = dir / "2147483646-0123456789abcdef-8.tmp";
    const auto dead_high = dir / "4294967294-0123456789abcdef-8.tmp";
    const auto own_pid = FileSys::NupContainer::CurrentProcessIdForSpills();
    REQUIRE(own_pid != 0);
    const auto own = dir / fmt::format("{}-0123456789abcdef-9.tmp", own_pid);
#ifndef _WIN32
    const auto parent_pid = static_cast<u64>(getppid());
    const auto other_alive = dir / fmt::format("{}-0123456789abcdef-6.tmp", parent_pid);
#endif
    const auto legacy_old = dir / "0123456789abcdef-8.tmp";
    const auto legacy_recent = dir / "fedcba9876543210-8.tmp";
    const auto unrelated_tmp = dir / "unrelated.tmp";
    const auto foreign_dash_tmp = dir / "foo-bar.tmp";
    const auto zero_pid_tmp = dir / "0-0123456789abcdef-8.tmp";
    const auto bad_hex_tmp = dir / "2147483646-0123456789abcdeg-8.tmp";
    const auto bad_idx_tmp = dir / "2147483646-0123456789abcdef-x.tmp";
    const auto non_tmp = dir / "notes.txt";
    const auto victim = t.path / "victim.dat";

    Put(dead_low, "dead owner low");
    Put(dead_high, "dead owner high");
    Put(own, "this process");
#ifndef _WIN32
    Put(other_alive, "other live process");
#endif
    Put(legacy_old, "old build, old");
    Put(legacy_recent, "old build, recent");
    Put(unrelated_tmp, "not ours");
    Put(foreign_dash_tmp, "not ours dash");
    Put(zero_pid_tmp, "zero pid");
    Put(bad_hex_tmp, "bad hex");
    Put(bad_idx_tmp, "bad idx");
    Put(non_tmp, "not tmp");
    Put(victim, "symlink target");

    const auto old_time = fs::file_time_type::clock::now() - std::chrono::hours{2};
    for (const auto& p : {legacy_old, unrelated_tmp, foreign_dash_tmp, zero_pid_tmp, bad_hex_tmp,
                          bad_idx_tmp}) {
        fs::last_write_time(p, old_time);
    }

#ifndef _WIN32
    const auto symlink_trap = dir / "2147483646-abcdef0123456789-7.tmp";
    fs::create_symlink(victim, symlink_trap);
#endif

    FileSys::NupContainer::RemoveLeftoverSpills(dir);

    CHECK_FALSE(fs::exists(dead_low));
    CHECK_FALSE(fs::exists(dead_high));
    CHECK(fs::exists(own));
#ifndef _WIN32
    CHECK(fs::exists(other_alive));
#endif
    CHECK_FALSE(fs::exists(legacy_old));
    CHECK(fs::exists(legacy_recent));
    CHECK(fs::exists(unrelated_tmp));
    CHECK(fs::exists(foreign_dash_tmp));
    CHECK(fs::exists(zero_pid_tmp));
    CHECK(fs::exists(bad_hex_tmp));
    CHECK(fs::exists(bad_idx_tmp));
    CHECK(fs::exists(non_tmp));
#ifndef _WIN32
    CHECK(fs::is_symlink(symlink_trap));
    CHECK(fs::exists(victim));
#endif
}

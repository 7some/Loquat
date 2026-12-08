// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include "core/file_sys/nup_writer.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <charconv>
#include <cstring>
#include <functional>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include <fmt/format.h>
#include <nlohmann/json.hpp>
#include <openssl/evp.h>
#include <zstd.h>

#include "common/fs/file.h"
#include "common/fs/path_util.h"
#include "core/file_sys/common_funcs.h"
#include "core/file_sys/control_metadata.h"
#include "core/file_sys/nup_container.h"
#include "core/file_sys/vfs/vfs_real.h"
#include "core/loader/deconstructed_rom_directory.h"
#include "core/loader/loose_directory.h"
#include "core/loader/nup.h"

#ifdef __linux__
#include <fcntl.h>
#include <linux/fs.h>
#include <sys/ioctl.h>
#include <unistd.h>
#endif

namespace FileSys::Nup {
namespace {

using Json = nlohmann::json;
namespace fs = std::filesystem;

constexpr std::array<u8, 4> Magic{'N', 'U', 'P', 0x01};
constexpr std::array<u8, 4> TocMagic{'T', 'O', 'C', 0x01};
constexpr u64 SuperblockSize = 0x80;
constexpr u64 TocHeaderSize = 0x30;
constexpr u64 PackageRecordSize = 0x40;
constexpr u64 DirRecordSize = 0x18;
constexpr u64 FileRecordSize = 0x50;
constexpr u64 ExtentAlignment = 16;
constexpr u32 NoDir = 0xFFFFFFFF;

constexpr u8 KindBase = 0;
constexpr u8 KindUpdate = 1;
constexpr u8 KindAddon = 2;
constexpr u8 FlagStandaloneUpdate = 0x01;
constexpr u8 CodecRaw = 0;
constexpr u8 CodecZstd = 1;
constexpr u8 CodecChunked = 3;
constexpr size_t ChunkSize = 64 * 1024;
constexpr u32 ChunkRawFlag = 0x80000000;
constexpr u64 ChunkMinGainDivisor = 32;
constexpr u64 ChunkProbeBlocks = 64;

constexpr u16 TlvNpdm = 0x0001;
constexpr u16 TlvNacp = 0x0002;
constexpr u16 TlvIcon = 0x0003;
constexpr u16 TlvDisplayVersion = 0x0004;
constexpr u16 TlvTitleName = 0x0005;
constexpr u16 TlvPublisher = 0x0006;
constexpr u16 TlvSourceDump = 0x0008;
// ExtractNup leaves each package's metadata block in this file at the package's root, because the
// name, icon, control data and display version of an archive are not files of the dump.
constexpr std::string_view MetaSidecar = ".nupmeta";
// Only in a .nupmeta file, never in an archive: the version of a base package (u32, little
// endian), which the folder layout has no place for.
constexpr u16 SidecarBaseVersion = 0xFF00;

constexpr int JournalVersion = 1;
constexpr u64 ProgressStep = 64ULL * 1024 * 1024;
constexpr size_t MaxChunkFiles = 4096;
constexpr size_t ReadBufferSize = 4 * 1024 * 1024;

class PackError : public std::runtime_error {
public:
    PackError(PackResult result_, const std::string& message)
        : std::runtime_error(message), result{result_} {}
    PackResult result;
};

u64 AlignUp(u64 value, u64 alignment) {
    return (value + alignment - 1) / alignment * alignment;
}

std::string ToUtf8(const fs::path& path) {
    const auto u8 = path.generic_u8string();
    return {u8.begin(), u8.end()};
}

fs::path FromUtf8(const std::string& value) {
    return fs::path{std::u8string{value.begin(), value.end()}};
}

std::string Lower(std::string value) {
    std::ranges::transform(value, value.begin(),
                           [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return value;
}

fs::path WithSuffix(fs::path path, std::string_view suffix) {
    path += suffix;
    return path;
}

bool IsFile(const fs::path& path) {
    std::error_code ec;
    return fs::is_regular_file(path, ec);
}

fs::path FindDirectory(const fs::path& parent, std::string_view name) {
    std::error_code ec;
    if (parent.empty() || !fs::is_directory(parent, ec)) {
        return {};
    }
    const auto wanted = Lower(std::string{name});
    for (const auto& entry : fs::directory_iterator(parent, ec)) {
        if (entry.is_directory(ec) && Lower(ToUtf8(entry.path().filename())) == wanted) {
            return entry.path();
        }
    }
    return {};
}

bool HasCompleteExeFS(const fs::path& package) {
    const auto exefs = FindDirectory(package, "exefs");
    return !exefs.empty() && IsFile(exefs / "main") && IsFile(exefs / "main.npdm");
}

std::optional<u64> ParseDecimal(const std::string& name) {
    u64 value{};
    const auto* end = name.data() + name.size();
    const auto [ptr, ec] = std::from_chars(name.data(), end, value);
    if (name.empty() || ec != std::errc{} || ptr != end) {
        return std::nullopt;
    }
    return value;
}

// Whether the selected program is a variant from the multi-program edition layout.
bool IsProgramVariant(const fs::path& main) {
    const auto package = main.parent_path().parent_path();
    const auto index = ToUtf8(package.filename());
    return (index == "0" || index == "1") &&
           Lower(ToUtf8(package.parent_path().filename())) == "program";
}

bool IsConsolidatedProgram(const fs::path& main) {
    return Lower(ToUtf8(main.parent_path().parent_path().filename())) == "program1";
}

// Share the loose loader's program selection so packing cannot silently select the legacy
// executable when a usable edition program is present.
bool HasBootableExeFS(const fs::path& root) {
    const auto selected = Loader::ResolveLooseProgramPath(root);
    if (!selected || !IsFile(*selected) || !IsFile(selected->parent_path() / "main.npdm")) {
        return false;
    }
    const auto package = selected->parent_path().parent_path();
    const auto base = FindDirectory(root, "base");
    return !FindDirectory(package, "romfs").empty() ||
           (IsProgramVariant(*selected) && !FindDirectory(root, "dlc").empty()) ||
           !FindDirectory(base, "romfs").empty();
}

bool DirHasFiles(const fs::path& dir) {
    std::error_code ec;
    for (auto it = fs::recursive_directory_iterator(dir, ec);
         !ec && it != fs::recursive_directory_iterator(); it.increment(ec)) {
        if (it->is_regular_file(ec)) {
            return true;
        }
    }
    return false;
}

fs::path EditionProgramDir(const fs::path& dir) {
    const auto wrapped = FindDirectory(dir, "program");
    for (const auto& candidate :
         {FindDirectory(dir, "program1"), FindDirectory(wrapped, "program1"),
          FindDirectory(wrapped, "1")}) {
        if (HasCompleteExeFS(candidate) || DirHasFiles(FindDirectory(candidate, "romfs"))) {
            return candidate;
        }
    }
    return {};
}

std::optional<fs::path> FindUnversionedUpdate(const fs::path& root) {
    std::error_code ec;
    for (const auto& storage : {FindDirectory(root, "updates"), FindDirectory(root, "upgrade")}) {
        if (storage.empty()) {
            continue;
        }
        for (const auto& entry : fs::directory_iterator(storage, ec)) {
            if (!entry.is_directory(ec) || ParseDecimal(ToUtf8(entry.path().filename()))) {
                continue;
            }
            const auto control = FindDirectory(entry.path(), "control");
            if (HasCompleteExeFS(entry.path()) || Loader::ResolveLooseProgramPath(entry.path()) ||
                !EditionProgramDir(entry.path()).empty() ||
                IsFile(entry.path() / "control.nacp") ||
                (!control.empty() && IsFile(control / "control.nacp"))) {
                return entry.path();
            }
        }
    }
    return std::nullopt;
}

[[noreturn]] void ThrowUnversionedUpdate(const fs::path& root, const fs::path& folder) {
    throw PackError(PackResult::InvalidSource,
                    ToUtf8(fs::relative(folder, root)) +
                        ": the folder name is not a numeric title version. Rename it to the numeric "
                        "title version (for example updates/327680); a name like 1.2.1 is only the "
                        "displayed version");
}

std::optional<u64> ParseTitleId(const std::string& name) {
    u64 value{};
    const auto* end = name.data() + name.size();
    const auto [ptr, ec] = std::from_chars(name.data(), end, value, 16);
    if (name.size() != 16 || ec != std::errc{} || ptr != end) {
        return std::nullopt;
    }
    return value;
}

std::string ToHex(std::span<const u8> data) {
    static constexpr char digits[] = "0123456789abcdef";
    std::string out;
    out.reserve(data.size() * 2);
    for (const u8 byte : data) {
        out += digits[byte >> 4];
        out += digits[byte & 0xF];
    }
    return out;
}

std::vector<u8> FromHex(const std::string& hex) {
    if (hex.size() % 2 != 0) {
        throw PackError(PackResult::IoError, "malformed journal");
    }
    std::vector<u8> out(hex.size() / 2);
    for (size_t i = 0; i < out.size(); ++i) {
        const auto [ptr, ec] = std::from_chars(hex.data() + i * 2, hex.data() + i * 2 + 2, out[i], 16);
        if (ec != std::errc{} || ptr != hex.data() + i * 2 + 2) {
            throw PackError(PackResult::IoError, "malformed journal");
        }
    }
    return out;
}

std::vector<u8> ReadWholeFile(const fs::path& path) {
    Common::FS::IOFile in{path, Common::FS::FileAccessMode::Read};
    if (!in.IsOpen()) {
        return {};
    }
    std::vector<u8> data(in.GetSize());
    if (in.ReadSpan(std::span{data}) != data.size()) {
        return {};
    }
    return data;
}

// Same as pack.py: the program ID at ACI0 + 0x10, whatever the NPDM header revision.
std::optional<u64> NpdmProgramId(std::span<const u8> npdm) {
    static constexpr std::array<u8, 4> aci0{'A', 'C', 'I', '0'};
    const auto it = std::search(npdm.begin(), npdm.end(), aci0.begin(), aci0.end());
    const auto offset = static_cast<size_t>(it - npdm.begin());
    if (it == npdm.end() || offset + 0x18 > npdm.size()) {
        return std::nullopt;
    }
    u64 id = 0;
    for (size_t i = 0; i < 8; ++i) {
        id |= static_cast<u64>(npdm[offset + 0x10 + i]) << (8 * i);
    }
    return id;
}

void PutLE(std::vector<u8>& buffer, size_t offset, u64 value, size_t bytes) {
    for (size_t i = 0; i < bytes; ++i) {
        buffer[offset + i] = static_cast<u8>(value >> (8 * i));
    }
}

void PutBytes(std::vector<u8>& buffer, size_t offset, std::span<const u8> bytes) {
    if (!bytes.empty()) {
        std::memcpy(buffer.data() + offset, bytes.data(), bytes.size());
    }
}

using Digest = std::array<u8, 32>;

class Sha256 {
public:
    Sha256() : ctx{EVP_MD_CTX_new()} {
        if (!ctx) {
            throw PackError(PackResult::IoError, "cannot initialise SHA-256");
        }
        Reset();
    }
    ~Sha256() {
        EVP_MD_CTX_free(ctx);
    }
    Sha256(const Sha256&) = delete;
    Sha256& operator=(const Sha256&) = delete;

    void Reset() {
        if (EVP_DigestInit_ex(ctx, EVP_sha256(), nullptr) != 1) {
            throw PackError(PackResult::IoError, "cannot initialise SHA-256");
        }
    }

    void Update(const void* data, size_t size) {
        EVP_DigestUpdate(ctx, data, size);
    }

    Digest Final() {
        Digest digest{};
        unsigned int length{};
        EVP_DigestFinal_ex(ctx, digest.data(), &length);
        return digest;
    }

private:
    EVP_MD_CTX* ctx;
};

class ZstdContext {
public:
    // Archives must be byte-identical across platforms, so compression is always
    // single-threaded (zstd's multithreaded frames differ) and every frame parameter is set
    // explicitly instead of relying on library defaults.
    explicit ZstdContext(int level) : cctx{ZSTD_createCCtx()} {
        if (!cctx || ZSTD_isError(ZSTD_CCtx_setParameter(cctx, ZSTD_c_compressionLevel, level)) ||
            ZSTD_isError(ZSTD_CCtx_setParameter(cctx, ZSTD_c_nbWorkers, 0)) ||
            ZSTD_isError(ZSTD_CCtx_setParameter(cctx, ZSTD_c_contentSizeFlag, 1)) ||
            ZSTD_isError(ZSTD_CCtx_setParameter(cctx, ZSTD_c_checksumFlag, 0)) ||
            ZSTD_isError(ZSTD_CCtx_setParameter(cctx, ZSTD_c_dictIDFlag, 0))) {
            throw PackError(PackResult::IoError, "cannot initialise zstd");
        }
    }
    ~ZstdContext() {
        ZSTD_freeCCtx(cctx);
    }
    ZstdContext(const ZstdContext&) = delete;
    ZstdContext& operator=(const ZstdContext&) = delete;

    // The pledged size makes zstd record the content size in the frame header, which the
    // format requires.
    void Begin(u64 size) {
        if (ZSTD_isError(ZSTD_CCtx_reset(cctx, ZSTD_reset_session_only)) ||
            ZSTD_isError(ZSTD_CCtx_setPledgedSrcSize(cctx, size))) {
            throw PackError(PackResult::IoError, "cannot start zstd frame");
        }
    }

    ZSTD_CCtx* get() const {
        return cctx;
    }

private:
    ZSTD_CCtx* cctx;
};

// One package and the metadata it is written with. The plan is everything that must survive a
// low-storage run deleting its sources, so it is what the journal stores.
struct PlanPackage {
    u8 kind{};
    u8 flags{};
    u64 title_id{};
    u32 version{};
    std::vector<u8> meta;
};

struct PlanEntry {
    u32 package{};
    std::string path;   // inside the package tree, e.g. "romfs/Data/file.bin"
    std::string source; // relative to the dump root
    bool directory{};
};

struct Plan {
    std::vector<PlanPackage> packages;
    std::vector<PlanEntry> entries;
};

struct Extent {
    u64 size{};
    Digest sha256{};
    u64 offset{};
    u64 stored_size{};
    u8 codec{};
};

struct Layout {
    struct Dir {
        std::string name;
        u32 first_child{};
        u32 child_count{};
    };
    struct File {
        std::string name;
        size_t entry{};
    };
    struct Package {
        u32 root_dir{};
        u32 exefs_dir = NoDir;
        u32 romfs_dir = NoDir;
    };
    std::vector<Dir> dirs;
    std::vector<File> files;
    std::vector<u64> children; // FileTag | file index, or dir index
    std::vector<Package> packages;
    std::string pool;
    std::unordered_map<std::string, u32> pool_index;
    u64 toc_size{};
    u64 blob_offset{};

    static constexpr u64 FileTag = 1ULL << 32;

    u32 Intern(const std::string& name) {
        const auto [it, inserted] = pool_index.try_emplace(name, static_cast<u32>(pool.size()));
        if (inserted) {
            pool += name;
        }
        return it->second;
    }
};

// Children sorted by the bytes of their names: std::string compares as unsigned char.
struct TreeDir {
    struct Child {
        std::unique_ptr<TreeDir> dir;
        size_t file_entry{};
    };
    std::string name;
    std::map<std::string, Child> children;

    TreeDir* Descend(const std::string& component) {
        auto& child = children[component];
        if (!child.dir) {
            child.dir = std::make_unique<TreeDir>();
            child.dir->name = component;
        }
        return child.dir.get();
    }
};

// Lays out nodes as pack.py does: directories in pre-order, each directory's child slots
// contiguous, its files numbered in slot order before its subdirectories are visited.
u32 AssignDir(TreeDir& dir, Layout& layout) {
    const auto id = static_cast<u32>(layout.dirs.size());
    layout.dirs.push_back({dir.name, static_cast<u32>(layout.children.size()),
                           static_cast<u32>(dir.children.size())});
    const size_t slot_base = layout.children.size();
    layout.children.resize(slot_base + dir.children.size());
    size_t slot = slot_base;
    for (auto& [name, child] : dir.children) {
        if (!child.dir) {
            layout.children[slot] = Layout::FileTag | layout.files.size();
            layout.files.push_back({name, child.file_entry});
        }
        ++slot;
    }
    slot = slot_base;
    for (auto& [name, child] : dir.children) {
        if (child.dir) {
            layout.children[slot] = AssignDir(*child.dir, layout);
        }
        ++slot;
    }
    return id;
}

Layout BuildLayout(const Plan& plan) {
    std::vector<TreeDir> roots(plan.packages.size());
    for (size_t i = 0; i < plan.entries.size(); ++i) {
        const auto& entry = plan.entries[i];
        TreeDir* dir = &roots.at(entry.package);
        size_t start = 0;
        while (true) {
            const auto slash = entry.path.find('/', start);
            const auto component = entry.path.substr(start, slash - start);
            if (slash == std::string::npos) {
                if (entry.directory) {
                    dir->Descend(component);
                } else {
                    auto& child = dir->children[component];
                    if (child.dir) {
                        throw PackError(PackResult::InvalidSource,
                                        "a file and a folder share the name " + entry.path);
                    }
                    child.file_entry = i;
                }
                break;
            }
            dir = dir->Descend(component);
            start = slash + 1;
        }
    }

    Layout layout;
    for (auto& root : roots) {
        Layout::Package package;
        package.root_dir = AssignDir(root, layout);
        layout.packages.push_back(package);
    }

    std::vector<u64> file_counts(layout.dirs.size(), 0);
    for (std::size_t i = layout.dirs.size(); i-- > 0;) {
        u64 total = 0;
        const auto first = layout.dirs[i].first_child;
        const auto count = layout.dirs[i].child_count;
        for (u32 slot = first; slot < first + count; ++slot) {
            const u64 child = layout.children[slot];
            if (child & Layout::FileTag) {
                total += 1;
            } else {
                total += file_counts[static_cast<std::size_t>(child)];
            }
        }
        file_counts[i] = total;
    }

    const auto child = [&](u32 parent, std::string_view name, bool file = false) -> u32 {
        if (parent == NoDir) {
            return NoDir;
        }
        const auto& dir = layout.dirs[parent];
        for (u32 slot = dir.first_child; slot < dir.first_child + dir.child_count; ++slot) {
            const u64 entry = layout.children[slot];
            const auto id = static_cast<u32>(entry);
            if (((entry & Layout::FileTag) != 0) == file &&
                Lower(file ? layout.files[id].name : layout.dirs[id].name) == name) {
                return id;
            }
        }
        return NoDir;
    };
    const auto complete = [&](u32 exefs) {
        return child(exefs, "main", true) != NoDir && child(exefs, "main.npdm", true) != NoDir;
    };
    for (std::size_t i = 0; i < layout.packages.size(); ++i) {
        auto& package = layout.packages[i];
        const u32 root = package.root_dir;
        const u32 wrapped = child(root, "program");
        const u32 zero = child(wrapped, "0");
        u32 exefs = child(zero, "exefs");
        if (!complete(exefs)) {
            exefs = child(root, "exefs");
        }
        if (exefs != NoDir && file_counts[exefs]) {
            package.exefs_dir = exefs;
        }
        package.romfs_dir = child(root, "romfs");
        if (package.romfs_dir == NoDir) {
            package.romfs_dir = child(zero, "romfs");
        }
        if ((plan.packages[i].flags & FlagStandaloneUpdate) && complete(exefs)) {
            continue;
        }
        for (const u32 parent : {root, wrapped}) {
            u32 dir = child(parent, "program1");
            if (dir == NoDir && parent == wrapped) {
                dir = child(wrapped, "1");
            }
            const u32 edition = child(dir, "exefs");
            if (complete(edition)) {
                package.exefs_dir = edition;
                break;
            }
        }
    }

    if (layout.dirs.size() + layout.files.size() >= NoDir) {
        throw PackError(PackResult::InvalidSource, "the dump has too many files");
    }
    for (const auto& dir : layout.dirs) {
        layout.Intern(dir.name);
    }
    for (const auto& file : layout.files) {
        layout.Intern(file.name);
    }
    if (layout.pool.size() > std::numeric_limits<u32>::max()) {
        throw PackError(PackResult::InvalidSource, "the dump's file names are too long");
    }

    const u64 unpadded = TocHeaderSize + plan.packages.size() * PackageRecordSize +
                         layout.dirs.size() * DirRecordSize + layout.files.size() * FileRecordSize +
                         layout.children.size() * sizeof(u32) + layout.pool.size();
    layout.toc_size = AlignUp(unpadded, ExtentAlignment);
    layout.blob_offset = AlignUp(SuperblockSize + layout.toc_size, ExtentAlignment);
    return layout;
}

std::vector<u8> SerializeTlvs(std::vector<std::pair<u16, std::vector<u8>>> records) {
    std::ranges::stable_sort(records, {}, &std::pair<u16, std::vector<u8>>::first);
    std::vector<u8> out;
    for (const auto& [type, payload] : records) {
        const size_t at = out.size();
        out.resize(at + 8 + payload.size());
        PutLE(out, at, type, 2);
        PutLE(out, at + 4, payload.size(), 4);
        PutBytes(out, at + 8, payload);
    }
    return out;
}

// The block comes from an archive or from a .nupmeta file in a dump, so the sizes are checked.
std::vector<std::pair<u16, std::vector<u8>>> ParseTlvs(std::span<const u8> block) {
    std::vector<std::pair<u16, std::vector<u8>>> tlvs;
    size_t pos = 0;
    while (pos + 8 <= block.size()) {
        const auto type = static_cast<u16>(block[pos] | block[pos + 1] << 8);
        size_t size = 0;
        for (size_t i = 0; i < 4; ++i) {
            size |= static_cast<size_t>(block[pos + 4 + i]) << (8 * i);
        }
        pos += 8;
        if (size > block.size() - pos) {
            throw PackError(PackResult::InvalidSource, "damaged metadata block");
        }
        tlvs.emplace_back(type, std::vector<u8>(block.begin() + pos, block.begin() + pos + size));
        pos += size;
    }
    return tlvs;
}

std::vector<u8> StringBytes(const std::string& value) {
    return {value.begin(), value.end()};
}

void SetTlv(std::vector<std::pair<u16, std::vector<u8>>>& tlvs, u16 type,
            std::vector<u8> payload) {
    std::erase_if(tlvs, [type](const auto& tlv) { return tlv.first == type; });
    tlvs.emplace_back(type, std::move(payload));
}

// The dump's own loader supplies control data and the display version, the same way a loose
// dump reports them when it boots (control.nacp beside it, else the RomFS's version tag).
std::unique_ptr<Loader::AppLoader_DeconstructedRomDirectory> OpenLoader(
    RealVfsFilesystem& vfs, const fs::path& package_dir) {
    const auto exefs = FindDirectory(package_dir, "exefs");
    if (exefs.empty() || !IsFile(exefs / "main")) {
        return nullptr;
    }
    auto main = vfs.OpenFile(Common::FS::PathToUTF8String(exefs / "main"), OpenMode::Read);
    if (!main) {
        return nullptr;
    }
    return std::make_unique<Loader::AppLoader_DeconstructedRomDirectory>(std::move(main));
}

class Discovery {
public:
    Discovery(const fs::path& dump_root_, std::vector<fs::path> excluded_,
              const Metadata& overrides_)
        : dump_root{dump_root_}, excluded{std::move(excluded_)}, overrides{overrides_} {}

    Plan Run() {
        const auto base = FindDirectory(dump_root, "base");
        const auto updates = FindDirectory(dump_root, "updates");
        const auto dlc = FindDirectory(dump_root, "dlc");
        const auto selected = Loader::ResolveLooseProgramPath(dump_root);
        const auto programs =
            selected ? selected->parent_path().parent_path().parent_path() : fs::path{};
        const auto version_dir = programs.parent_path();
        const auto storage_name = Lower(ToUtf8(version_dir.parent_path().filename()));
        const bool in_version = storage_name == "updates" || storage_name == "upgrade";
        std::error_code ec;
        const bool program_variant = [&] {
            if (!selected || !IsProgramVariant(*selected))
                return false;
            if (!base.empty() && !HasCompleteExeFS(programs / "0"))
                return false;
            if (!in_version)
                return true;
            if (HasCompleteExeFS(version_dir))
                return false;
            if (!FindDirectory(programs / "0", "romfs").empty())
                return true;
            for (const auto& entry : fs::directory_iterator(programs, ec)) {
                const auto index = ParseDecimal(ToUtf8(entry.path().filename()));
                if (index && *index > 1 && *index <= 0xff && HasCompleteExeFS(entry.path()))
                    return true;
            }
            return false;
        }();

        std::optional<u64> base_title_id;
        if (program_variant) {
            // A legacy base/update must not shadow the native edition's selected executable.
            const auto program = selected->parent_path().parent_path();
            base_title_id = AddPackage(KindBase, program, 0, {});
            // The other programs follow as further base packages, keyed by program index:
            // Switch 2 Editions read the original game data of program 0.
            std::vector<std::pair<u64, fs::path>> siblings;
            for (const auto& sibling : fs::directory_iterator(program.parent_path(), ec)) {
                const auto index = ParseDecimal(ToUtf8(sibling.path().filename()));
                const auto romfs = FindDirectory(sibling.path(), "romfs");
                if (index && *index <= 0xFF && sibling.path() != program &&
                    (HasCompleteExeFS(sibling.path()) || (!romfs.empty() && DirHasFiles(romfs)))) {
                    siblings.emplace_back(*index, sibling.path());
                }
            }
            std::ranges::sort(siblings);
            for (const auto& [index, path] : siblings) {
                AddPackage(KindBase, path, 0, {});
                plan.packages.back().title_id = GetBaseTitleIDWithProgramIndex(*base_title_id, index);
            }
        } else if (!base.empty() && HasContent(base)) {
            base_title_id = AddPackage(KindBase, base, 0, {});
        } else if (updates.empty() && HasContent(dump_root)) {
            base_title_id = AddPackage(KindBase, dump_root, 0, {"base", "updates", "dlc"});
        }

        std::vector<std::pair<u64, fs::path>> versions;
        for (const auto& storage : {updates, FindDirectory(dump_root, "upgrade")}) {
            if (program_variant || storage.empty()) {
                continue;
            }
            for (const auto& entry : fs::directory_iterator(storage, ec)) {
                const auto version = ParseDecimal(ToUtf8(entry.path().filename()));
                const auto edition = EditionProgramDir(entry.path());
                if (!version || !entry.is_directory(ec) ||
                    !(HasContent(entry.path()) || HasContent(edition))) {
                    continue;
                }
                if (*version > std::numeric_limits<u32>::max()) {
                    throw PackError(PackResult::InvalidSource,
                                    "update version out of range: " + ToUtf8(entry.path()));
                }
                versions.emplace_back(*version, entry.path());
            }
        }
        std::ranges::sort(versions);
        for (size_t i = 1; i < versions.size(); ++i) {
            if (versions[i].first == versions[i - 1].first &&
                versions[i].second.parent_path() == versions[i - 1].second.parent_path()) {
                throw PackError(PackResult::InvalidSource,
                                ToUtf8(versions[i - 1].second) + " and " +
                                    ToUtf8(versions[i].second) + " are both update " +
                                    std::to_string(versions[i].first));
            }
        }
        const u8 update_flags = base_title_id ? 0 : FlagStandaloneUpdate;
        for (const auto& [version, path] : versions) {
            AddPackage(KindUpdate, path, static_cast<u32>(version), {}, update_flags,
                       base_title_id.value_or(0));
            if (Lower(ToUtf8(path.parent_path().filename())) == "upgrade") {
                package_tlvs.back().emplace_back(NupContainer::EditionUpgradeMetadata,
                                                 std::vector<u8>{});
            }
        }

        if (!dlc.empty()) {
            std::vector<std::pair<std::string, fs::path>> addons;
            for (const auto& title : fs::directory_iterator(dlc, ec)) {
                const auto title_name = ToUtf8(title.path().filename());
                if (!ParseTitleId(title_name) || !title.is_directory(ec)) {
                    continue;
                }
                for (const auto& content : fs::directory_iterator(title.path(), ec)) {
                    const auto package = AddonPackageDir(content.path());
                    if (!package.empty()) {
                        addons.emplace_back(title_name + "/" + ToUtf8(content.path().filename()),
                                            package);
                    }
                }
            }
            std::ranges::sort(addons);
            for (const auto& [name, path] : addons) {
                const auto version = ParseDecimal(name.substr(17)).value_or(0);
                if (version > std::numeric_limits<u32>::max()) {
                    throw PackError(PackResult::InvalidSource, "add-on content version exceeds u32");
                }
                AddPackage(KindAddon, path, static_cast<u32>(version), {}, 0,
                           *ParseTitleId(name.substr(0, 16)));
            }
        }

        if (plan.packages.empty()) {
            throw PackError(PackResult::InvalidSource, "no packages found in the dump");
        }
        AddApplicationMetadata();
        for (size_t i = 0; i < plan.packages.size(); ++i) {
            auto& tlvs = package_tlvs[i];
            tlvs.emplace_back(TlvSourceDump, StringBytes(ToUtf8(dump_root.filename())));
            plan.packages[i].meta = SerializeTlvs(std::move(tlvs));
        }
        return std::move(plan);
    }

private:
    static bool HasContent(const fs::path& dir) {
        return DirHasFiles(FindDirectory(dir, "exefs")) ||
               DirHasFiles(FindDirectory(dir, "romfs"));
    }

    // The folder holding an add-on version's content, found the way the loose loader's
    // FindLooseAOC finds it: the version folder, its base/, or program/0 inside either. Dumps
    // hold the full patched RomFS, so the newest updates/<patch>/program/0 replaces them.
    static fs::path AddonPackageDir(const fs::path& version_dir) {
        const auto program_zero = [](const fs::path& package) {
            const auto programs = FindDirectory(package, "program");
            return programs.empty() ? fs::path{} : programs / "0";
        };
        fs::path found;
        const auto base = FindDirectory(version_dir, "base");
        for (const auto& dir : {version_dir, program_zero(version_dir), base, program_zero(base)}) {
            if (HasContent(dir)) {
                found = dir;
                break;
            }
        }
        u64 best_patch = 0;
        std::error_code ec;
        for (const auto& patch :
             fs::directory_iterator(FindDirectory(version_dir, "updates"), ec)) {
            const auto number = ParseDecimal(ToUtf8(patch.path().filename()));
            const auto dir = program_zero(patch.path());
            if (number && *number >= best_patch && HasContent(dir)) {
                found = dir;
                best_patch = *number;
            }
        }
        return found;
    }

    // Returns the package's title ID: the NPDM program ID, else the folder's or base's.
    u64 AddPackage(u8 kind, const fs::path& dir, u32 version,
                   const std::vector<std::string>& skip, u8 flags = 0, u64 fallback_id = 0) {
        const auto index = static_cast<u32>(plan.packages.size());
        PlanPackage package{kind, flags, fallback_id, version, {}};
        auto& tlvs = package_tlvs.emplace_back();
        package_dirs.push_back(dir);

        const auto exefs = FindDirectory(dir, "exefs");
        const auto zero = FindDirectory(FindDirectory(dir, "program"), "0");
        const auto legacy = HasCompleteExeFS(zero) ? zero : dir;
        const auto program1 = EditionProgramDir(dir);
        const bool standalone_legacy = (flags & FlagStandaloneUpdate) && HasCompleteExeFS(legacy);
        const bool complete_edition = HasCompleteExeFS(program1) && !standalone_legacy;
        const auto metadata_dir = complete_edition ? program1 : legacy;
        const auto metadata_exefs = FindDirectory(metadata_dir, "exefs");
        const auto romfs = FindDirectory(dir, "romfs");
        fs::path npdm_path = metadata_exefs.empty() ? fs::path{} : metadata_exefs / "main.npdm";
        if (!IsFile(npdm_path)) {
            npdm_path = dir / "main.npdm";
        }
        if (IsFile(npdm_path)) {
            auto npdm = ReadWholeFile(npdm_path);
            if (const auto id = NpdmProgramId(npdm); kind != KindAddon && id && *id != 0) {
                package.title_id = *id;
            }
            tlvs.emplace_back(TlvNpdm, std::move(npdm));
        }

        if (kind == KindUpdate) {
            const auto content = !standalone_legacy && !program1.empty() ? program1 : metadata_dir;
            const auto controls = FindDirectory(content, "control");
            const bool edition_controls = (!standalone_legacy && !program1.empty()) ||
                                          ((package.title_id >> 56) == 4 &&
                                           (package.title_id != GetBaseTitleID(package.title_id) ||
                                            (fallback_id >> 56) == 1));
            const auto localized = FindDirectory(controls, edition_controls ? "Acd_1" : "Acd_0");
            for (const auto& sidecar_dir :
                 {FindDirectory(content, "exefs"), localized, controls, content,
                  edition_controls ? FindDirectory(FindDirectory(dir, "control"), "Acd_1")
                                   : fs::path{}}) {
                if (sidecar_dir.empty() || !IsFile(sidecar_dir / "control.nacp")) {
                    continue;
                }
                if (auto nacp = ReadWholeFile(sidecar_dir / "control.nacp");
                    nacp.size() == sizeof(RawNACP)) {
                    tlvs.emplace_back(TlvNacp, std::move(nacp));
                    break;
                }
            }
        }

        if (kind != KindAddon) {
            if (auto loader = OpenLoader(vfs, metadata_dir)) {
                std::string display_version;
                if (loader->ReadDisplayVersion(display_version) == Loader::ResultStatus::Success &&
                    !display_version.empty()) {
                    tlvs.emplace_back(TlvDisplayVersion, StringBytes(display_version));
                }
                loaders.emplace_back(index, std::move(loader));
            }
        }
        plan.packages.push_back(std::move(package));

        if (!exefs.empty() && DirHasFiles(exefs)) {
            CollectTree(index, exefs, "exefs");
        }
        // An empty romfs folder is kept: a Switch 2 Edition whose data lives in its add-ons
        // still opens its own (empty) RomFS and panics when there is none.
        if (!romfs.empty()) {
            CollectTree(index, romfs, "romfs");
        }
        std::error_code ec;
        for (const auto& entry : fs::directory_iterator(dir, ec)) {
            const auto name = ToUtf8(entry.path().filename());
            const auto lower = Lower(name);
            if (entry.path() == exefs || entry.path() == romfs || lower == MetaSidecar ||
                std::ranges::find(skip, lower) != skip.end()) {
                continue;
            }
            // Keep the dump's own layout for anything that is not exefs/romfs, the
            // same way the reference packer does: a root-level data/ folder stays
            // data/, and other extras keep their name instead of moving under data/.
            if (entry.is_directory(ec)) {
                CollectTree(index, entry.path(), name);
            } else {
                AddFile(index, entry, name);
            }
        }
        return plan.packages.back().title_id;
    }

    void AddApplicationMetadata() {
        const auto app = static_cast<u32>(std::distance(
            plan.packages.begin(), std::ranges::find(plan.packages, KindBase, &PlanPackage::kind)));
        const u32 target = app < plan.packages.size() ? app : 0;
        for (const auto& [index, loader] : loaders) {
            auto& metadata = package_tlvs[index];
            const auto missing = [&](u16 type) {
                return std::ranges::none_of(metadata,
                                            [type](const auto& tlv) { return tlv.first == type; });
            };
            NACP control;
            if ((plan.packages[index].kind != KindUpdate || !missing(TlvNacp)) &&
                loader->ReadControlData(control) == Loader::ResultStatus::Success) {
                if (missing(TlvNacp)) {
                    metadata.emplace_back(TlvNacp, control.GetRawBytes());
                }
                if (const auto name = control.GetApplicationName();
                    !name.empty() && missing(TlvTitleName)) {
                    metadata.emplace_back(TlvTitleName, StringBytes(name));
                }
                if (const auto publisher = control.GetDeveloperName();
                    !publisher.empty() && missing(TlvPublisher)) {
                    metadata.emplace_back(TlvPublisher, StringBytes(publisher));
                }
            }
            std::vector<u8> icon;
            if (missing(TlvIcon) && loader->ReadIcon(icon) == Loader::ResultStatus::Success &&
                !icon.empty()) {
                metadata.emplace_back(TlvIcon, std::move(icon));
            }
        }

        // What ExtractNup stored: the name, icon and display version win over the dump's own,
        // as the overrides below do (they may have been edited in the archive); anything else
        // only fills what the dump does not supply.
        for (size_t i = 0; i < package_dirs.size(); ++i) {
            const auto sidecar = package_dirs[i] / MetaSidecar;
            if (!IsFile(sidecar)) {
                continue;
            }
            for (auto& [type, payload] : ParseTlvs(ReadWholeFile(sidecar))) {
                if (type == SidecarBaseVersion) {
                    if (plan.packages[i].kind == KindBase && payload.size() == sizeof(u32)) {
                        std::memcpy(&plan.packages[i].version, payload.data(), payload.size());
                    }
                    continue;
                }
                const bool stored_wins =
                    type == TlvTitleName || type == TlvIcon || type == TlvDisplayVersion;
                const bool supplied =
                    std::ranges::find(package_tlvs[i], type,
                                      &std::pair<u16, std::vector<u8>>::first) !=
                    package_tlvs[i].end();
                if (type != TlvSourceDump && type != NupContainer::EditionUpgradeMetadata &&
                    (stored_wins || !supplied)) {
                    SetTlv(package_tlvs[i], type, std::move(payload));
                }
            }
        }

        auto& tlvs = package_tlvs[target];
        if (!overrides.title_name.empty()) {
            SetTlv(tlvs, TlvTitleName, StringBytes(overrides.title_name));
        }
        if (!overrides.icon.empty()) {
            SetTlv(tlvs, TlvIcon, overrides.icon);
        }
        if (!overrides.display_version.empty()) {
            // The loader reports the newest update's version when there is one.
            SetTlv(tlvs, TlvDisplayVersion, StringBytes(overrides.display_version));
            std::optional<u32> newest;
            for (u32 i = 0; i < plan.packages.size(); ++i) {
                if (plan.packages[i].kind == KindUpdate &&
                    (!newest || plan.packages[i].version >= plan.packages[*newest].version)) {
                    newest = i;
                }
            }
            if (newest && *newest != target) {
                SetTlv(package_tlvs[*newest], TlvDisplayVersion,
                       StringBytes(overrides.display_version));
            }
        }
    }

    bool IsExcluded(const fs::path& path) const {
        const auto normal = fs::absolute(path).lexically_normal();
        return std::ranges::find(excluded, normal) != excluded.end();
    }

    void AddFile(u32 package, const fs::directory_entry& entry, const std::string& path) {
        std::error_code ec;
        if (entry.is_symlink(ec)) {
            throw PackError(PackResult::InvalidSource,
                            "symlinks are not supported: " + ToUtf8(entry.path()));
        }
        if (!entry.is_regular_file(ec)) {
            throw PackError(PackResult::InvalidSource,
                            "unsupported file type: " + ToUtf8(entry.path()));
        }
        // Dump-tool listings are excluded by the spec.
        if (entry.path().filename() == ".listing" || IsExcluded(entry.path())) {
            return;
        }
        plan.entries.push_back({package, path, Relative(entry.path()), false});
    }

    void CollectTree(u32 package, const fs::path& root, const std::string& prefix) {
        plan.entries.push_back({package, prefix, Relative(root), true});
        for (auto it = fs::recursive_directory_iterator(root);
             it != fs::recursive_directory_iterator(); ++it) {
            const auto& entry = *it;
            const auto path = prefix + "/" + ToUtf8(fs::relative(entry.path(), root));
            if (!entry.is_symlink() && entry.is_directory()) {
                plan.entries.push_back({package, path, Relative(entry.path()), true});
            } else {
                AddFile(package, entry, path);
            }
        }
    }

    std::string Relative(const fs::path& path) const {
        return ToUtf8(fs::relative(path, dump_root));
    }

    fs::path dump_root;
    std::vector<fs::path> excluded;
    Metadata overrides;
    RealVfsFilesystem vfs;
    Plan plan;
    std::vector<std::vector<std::pair<u16, std::vector<u8>>>> package_tlvs;
    std::vector<fs::path> package_dirs;
    std::vector<std::pair<u32, std::unique_ptr<Loader::AppLoader_DeconstructedRomDirectory>>>
        loaders;
};

Json PlanToJson(const Plan& plan) {
    Json packages = Json::array();
    for (const auto& package : plan.packages) {
        packages.push_back(Json{{"kind", package.kind},
                                {"flags", package.flags},
                                {"title_id", package.title_id},
                                {"version", package.version},
                                {"meta", ToHex(package.meta)}});
    }
    Json entries = Json::array();
    for (const auto& entry : plan.entries) {
        entries.push_back(Json{{"package", entry.package},
                               {"path", entry.path},
                               {"source", entry.source},
                               {"directory", entry.directory}});
    }
    return Json{{"format", "nup-journal"},
                {"version", JournalVersion},
                {"packages", packages},
                {"entries", entries}};
}

Plan PlanFromJson(const Json& json) {
    if (json.at("format") != "nup-journal" || json.at("version") != JournalVersion) {
        throw PackError(PackResult::IoError, "unsupported journal");
    }
    Plan plan;
    for (const auto& package : json.at("packages")) {
        plan.packages.push_back({package.at("kind").get<u8>(), package.at("flags").get<u8>(),
                                 package.at("title_id").get<u64>(),
                                 package.at("version").get<u32>(),
                                 FromHex(package.at("meta").get<std::string>())});
    }
    for (const auto& entry : json.at("entries")) {
        plan.entries.push_back({entry.at("package").get<u32>(), entry.at("path").get<std::string>(),
                                entry.at("source").get<std::string>(),
                                entry.at("directory").get<bool>()});
    }
    return plan;
}

void RemoveFile(const fs::path& path) {
    std::error_code ec;
    fs::remove(path, ec);
}

bool IsEmptyDirectory(const fs::path& path) {
    std::error_code ec;
    return fs::is_directory(path, ec) && fs::is_empty(path, ec) && !ec;
}

void RemoveEmptyTree(const fs::path& root) {
    std::error_code ec;
    std::vector<fs::path> directories;
    for (auto it = fs::recursive_directory_iterator(root, ec);
         !ec && it != fs::recursive_directory_iterator(); it.increment(ec)) {
        if (it->is_directory(ec)) {
            directories.push_back(it->path());
        }
    }
    for (auto it = directories.rbegin(); it != directories.rend(); ++it) {
        if (IsEmptyDirectory(*it)) {
            fs::remove(*it, ec);
        }
    }
    if (IsEmptyDirectory(root)) {
        fs::remove(root, ec);
    }
}

void RemoveEmptyParents(fs::path path, const fs::path& dump_root) {
    while (!path.empty() && path.has_relative_path()) {
        std::error_code ec;
        if (fs::equivalent(path, dump_root, ec) || ec || !IsEmptyDirectory(path)) {
            break;
        }
        fs::remove(path, ec);
        path = path.parent_path();
    }
}

template <typename Feed, typename Emit, typename WriteTable>
bool EncodeChunked(ZstdContext& zstd, u64 size, Feed&& feed, Emit&& emit, WriteTable&& write_table,
                   u64& stored) {
    const u64 blocks = (size + ChunkSize - 1) / ChunkSize;
    const u64 table_bytes = blocks * sizeof(u32);
    if (table_bytes >= size) {
        return false;
    }
    std::vector<u8> table(static_cast<size_t>(table_bytes));
    std::vector<u8> pending;
    pending.reserve(ChunkSize);
    std::vector<u8> packed(ZSTD_compressBound(ChunkSize));
    emit(table.data(), table.size());
    stored = table_bytes;
    const u64 limit = size - size / ChunkMinGainDivisor;
    u64 block = 0;
    bool fits = true;
    const auto flush = [&] {
        const size_t n = ZSTD_compress2(zstd.get(), packed.data(), packed.size(), pending.data(),
                                        pending.size());
        if (ZSTD_isError(n)) {
            throw PackError(PackResult::IoError, std::string{"zstd: "} + ZSTD_getErrorName(n));
        }
        const bool raw = n >= pending.size();
        const size_t len = raw ? pending.size() : n;
        const u32 entry = static_cast<u32>(len) | (raw ? ChunkRawFlag : 0);
        std::memcpy(table.data() + block * sizeof(u32), &entry, sizeof(entry));
        emit(raw ? pending.data() : packed.data(), len);
        stored += len;
        ++block;
        pending.clear();
        const u64 consumed = block * ChunkSize;
        const bool hopeless =
            block >= ChunkProbeBlocks && stored - table_bytes > consumed - consumed / ChunkMinGainDivisor;
        return stored < limit && !hopeless;
    };
    feed([&](const u8* data, size_t n) {
        while (n > 0) {
            const size_t take = std::min(n, ChunkSize - pending.size());
            pending.insert(pending.end(), data, data + take);
            data += take;
            n -= take;
            if (pending.size() == ChunkSize && !(fits = flush())) {
                return false;
            }
        }
        return true;
    });
    if (fits && !pending.empty()) {
        fits = flush();
    }
    if (!fits) {
        return false;
    }
    write_table(table);
    return true;
}

class Packer {
public:
    Packer(const fs::path& dump_root_, const fs::path& archive_, const PackOptions& options_,
           const std::function<void(const PackProgress&)>& progress_,
           const std::atomic_bool* cancel_)
        : dump_root{dump_root_}, archive{archive_}, part{WithSuffix(archive_, ".part")},
          journal{WithSuffix(archive_, ".journal")}, options{options_}, progress_cb{progress_},
          cancel{cancel_} {}

    PackResult Run() {
        std::error_code ec;
        if (fs::exists(archive, ec)) {
            throw PackError(PackResult::IoError, "archive already exists: " + ToUtf8(archive));
        }
        // A journal without a complete plan line was cut short before anything was deleted.
        const bool resume =
            options.delete_sources && HasResumableJournal(archive) && LoadJournal();
        if (resume) {
            OpenForResume();
        } else {
            if (const auto unversioned = FindUnversionedUpdate(dump_root)) {
                ThrowUnversionedUpdate(dump_root, *unversioned);
            }
            if (!IsLooseDump(dump_root)) {
                throw PackError(PackResult::InvalidSource,
                                "expected exefs/main, exefs/main.npdm and a romfs folder");
            }
            std::vector<fs::path> excluded;
            for (const auto& path : {archive, part, journal}) {
                excluded.push_back(fs::absolute(path).lexically_normal());
            }
            plan = Discovery{dump_root, std::move(excluded), options.metadata}.Run();
            layout = BuildLayout(plan);
            OpenNew();
        }
        extents.resize(layout.files.size());
        done.resize(layout.files.size());
        for (const auto& [index, extent] : journaled) {
            extents[index] = extent;
            done[index] = true;
            Remember(extent);
        }
        CountTotals();
        Report();

        for (size_t i = 0; i < layout.files.size(); ++i) {
            if (done[i]) {
                continue;
            }
            PackFile(i);
            if (options.delete_sources &&
                (chunk_bytes >= options.chunk_bytes || chunk.size() >= MaxChunkFiles)) {
                Checkpoint();
            }
        }
        if (options.delete_sources) {
            Checkpoint();
        }

        Finish();
        out.Close();
        fs::rename(part, archive, ec);
        if (ec) {
            throw PackError(PackResult::IoError, "cannot rename archive: " + ec.message());
        }

        if (options.delete_sources) {
            RemoveFile(journal);
            RemoveSourceFolders();
        }
        return PackResult::Success;
    }

    void Abort() {
        out.Close();
        if (!options.delete_sources) {
            RemoveFile(part);
        }
    }

private:
    void OpenNew() {
        RemoveFile(journal);
        out.Open(part, Common::FS::FileAccessMode::Write);
        if (!out.IsOpen()) {
            throw PackError(PackResult::IoError, "cannot create " + ToUtf8(part));
        }
        WriteZeros(layout.blob_offset);
        cursor = layout.blob_offset;
        if (options.delete_sources) {
            AppendJournal(PlanToJson(plan).dump() + '\n');
        }
    }

    bool LoadJournal() {
        const auto contents =
            Common::FS::ReadStringFromFile(journal, Common::FS::FileType::BinaryFile);
        size_t start = 0;
        bool have_plan = false;
        while (start < contents.size()) {
            const auto line_end = contents.find('\n', start);
            if (line_end == std::string::npos) {
                break;
            }
            const auto line = std::string_view{contents}.substr(start, line_end - start);
            start = line_end + 1;
            Json json;
            try {
                json = Json::parse(line);
            } catch (const Json::exception&) {
                // Only the tail can be torn: the journal is synced before sources are deleted.
                break;
            }
            if (!have_plan) {
                plan = PlanFromJson(json);
                layout = BuildLayout(plan);
                resume_end = layout.blob_offset;
                have_plan = true;
                continue;
            }
            const auto index = json.at("file").get<size_t>();
            const auto sha = FromHex(json.at("sha256").get<std::string>());
            if (index >= layout.files.size() || sha.size() != 32) {
                throw PackError(PackResult::IoError, "malformed journal");
            }
            Extent extent{json.at("size").get<u64>(), {}, json.at("offset").get<u64>(),
                          json.at("stored_size").get<u64>(), json.at("codec").get<u8>()};
            std::ranges::copy(sha, extent.sha256.begin());
            resume_end = std::max(resume_end, extent.offset + extent.stored_size);
            journaled.emplace_back(index, extent);
        }
        return have_plan;
    }

    void OpenForResume() {
        const u64 end = resume_end;
        out.Open(part, Common::FS::FileAccessMode::ReadWrite);
        if (!out.IsOpen()) {
            throw PackError(PackResult::IoError, "cannot open " + ToUtf8(part));
        }
        if (out.GetSize() < end) {
            throw PackError(PackResult::IoError, "partial archive is shorter than its journal; "
                                                 "delete " +
                                                     ToUtf8(part) + " and " + ToUtf8(journal) +
                                                     " to start over");
        }
        if (!out.SetSize(end) || !out.Seek(static_cast<s64>(end))) {
            throw PackError(PackResult::IoError, "cannot truncate " + ToUtf8(part));
        }
        cursor = end;

        // Journaled before an interruption, but the delete never happened.
        for (const auto& [index, extent] : journaled) {
            RemoveFile(SourceOf(index));
        }
    }

    fs::path SourceOf(size_t file_index) const {
        return dump_root / FromUtf8(plan.entries[layout.files[file_index].entry].source);
    }

    void CountTotals() {
        for (size_t i = 0; i < layout.files.size(); ++i) {
            ++progress.files_total;
            if (done[i]) {
                progress.bytes_total += extents[i].size;
                progress.bytes_done += extents[i].size;
                ++progress.files_done;
            } else {
                std::error_code ec;
                const auto size = fs::file_size(SourceOf(i), ec);
                if (ec) {
                    throw PackError(PackResult::InvalidSource,
                                    "missing source file: " + ToUtf8(SourceOf(i)));
                }
                progress.bytes_total += size;
            }
        }
    }

    void Remember(const Extent& extent) {
        if (extent.size == 0) {
            return;
        }
        sizes_seen.insert(extent.size);
        by_hash.try_emplace(extent.sha256, extent);
    }

    bool Cancelled() const {
        return cancel && cancel->load();
    }

    void WriteZeros(u64 count) {
        static constexpr std::array<u8, 4096> zeros{};
        while (count > 0) {
            const auto n = static_cast<size_t>(std::min<u64>(count, zeros.size()));
            Write(zeros.data(), n);
            count -= n;
        }
    }

    void Write(const u8* data, size_t size) {
        if (out.WriteSpan(std::span<const u8>{data, size}) != size) {
            throw PackError(PackResult::IoError, "write failed, the disk may be full");
        }
    }

    void AddProgress(u64 bytes) {
        progress.bytes_done += bytes;
        if (progress.bytes_done - last_report >= ProgressStep) {
            Report();
        }
    }

    // Reads the whole source through `sink`, checking that it still has the expected size. A file
    // read more than once (hashed for dedup, or compressed and then stored raw) counts once.
    template <typename Sink>
    void ReadSource(Common::FS::IOFile& in, u64 size, Sink&& sink) {
        if (!in.Seek(0)) {
            throw PackError(PackResult::IoError, "cannot seek source");
        }
        buffer.resize(ReadBufferSize);
        u64 total = 0;
        while (true) {
            if (Cancelled()) {
                throw PackError(PackResult::Cancelled, "cancelled");
            }
            const auto read = in.ReadSpan(std::span{buffer});
            if (read == 0) {
                break;
            }
            total += read;
            if (total > size) {
                break;
            }
            if (total > file_counted) {
                AddProgress(total - file_counted);
                file_counted = total;
            }
            if (!sink(buffer.data(), read)) {
                return;
            }
        }
        if (total != size) {
            throw PackError(PackResult::IoError, "a source file changed while packing");
        }
    }

    Digest HashSource(Common::FS::IOFile& in, u64 size) {
        hash.Reset();
        ReadSource(in, size, [this](const u8* data, size_t n) {
            hash.Update(data, n);
            return true;
        });
        return hash.Final();
    }

    ZstdContext& Compressor() {
        if (!compressor) {
            compressor = std::make_unique<ZstdContext>(options.zstd_level);
        }
        return *compressor;
    }

    // Streams one zstd frame into the archive. Gives up (returns false) as soon as the output is
    // no smaller than the input.
    bool WriteCompressed(Common::FS::IOFile& in, u64 size, u64& stored) {
        auto& zstd = Compressor();
        zstd.Begin(size);
        out_buffer.resize(ZSTD_CStreamOutSize());
        stored = 0;
        bool fits = true;
        const auto drain = [&](ZSTD_inBuffer& input, ZSTD_EndDirective mode) {
            while (true) {
                ZSTD_outBuffer output{out_buffer.data(), out_buffer.size(), 0};
                const size_t remaining = ZSTD_compressStream2(zstd.get(), &output, &input, mode);
                if (ZSTD_isError(remaining)) {
                    throw PackError(PackResult::IoError,
                                    std::string{"zstd: "} + ZSTD_getErrorName(remaining));
                }
                stored += output.pos;
                if (stored >= size) {
                    return false;
                }
                Write(out_buffer.data(), output.pos);
                const bool finished = mode == ZSTD_e_end ? remaining == 0
                                                         : input.pos == input.size;
                if (finished) {
                    return true;
                }
            }
        };
        hash.Reset();
        ReadSource(in, size, [&](const u8* data, size_t n) {
            hash.Update(data, n);
            ZSTD_inBuffer input{data, n, 0};
            fits = drain(input, ZSTD_e_continue);
            return fits;
        });
        if (!fits) {
            return false;
        }
        ZSTD_inBuffer empty{nullptr, 0, 0};
        return drain(empty, ZSTD_e_end);
    }

    bool WriteChunked(Common::FS::IOFile& in, u64 size, u64 start, u64& stored) {
        hash.Reset();
        return EncodeChunked(
            Compressor(), size,
            [&](const auto& sink) {
                ReadSource(in, size, [&](const u8* data, size_t n) {
                    hash.Update(data, n);
                    return sink(data, n);
                });
            },
            [&](const u8* data, size_t n) { Write(data, n); },
            [&](const std::vector<u8>& table) {
                Seek(start);
                Write(table.data(), table.size());
            },
            stored);
    }

    void PackFile(size_t index) {
        const auto source = SourceOf(index);
        Common::FS::IOFile in{source, Common::FS::FileAccessMode::Read};
        if (!in.IsOpen()) {
            throw PackError(PackResult::IoError, "cannot read " + ToUtf8(source));
        }
        Extent extent;
        extent.size = in.GetSize();
        file_counted = 0;

        std::optional<Digest> known_hash;
        if (extent.size == 0) {
            known_hash = HashSource(in, 0);
        } else if (sizes_seen.contains(extent.size)) {
            // Only a file whose size matches an earlier extent can be a duplicate; hash it before
            // writing anything so the shared extent costs no output.
            known_hash = HashSource(in, extent.size);
            if (const auto it = by_hash.find(*known_hash);
                it != by_hash.end() && it->second.size == extent.size) {
                extent = it->second;
                Complete(index, extent);
                return;
            }
        }

        if (extent.size == 0) {
            extent.sha256 = *known_hash;
            Complete(index, extent);
            return;
        }

        const u64 start = AlignUp(cursor, ExtentAlignment);
        Seek(cursor);
        WriteZeros(start - cursor);
        extent.offset = start;

        bool compressed = false;
        const bool as_chunks = options.chunked && extent.size > options.chunk_min_size;
        if ((as_chunks || extent.size <= options.raw_threshold) && options.zstd_level > 0) {
            u64 stored = 0;
            compressed = as_chunks ? WriteChunked(in, extent.size, start, stored)
                               : WriteCompressed(in, extent.size, stored);
            if (compressed) {
                extent.codec = as_chunks ? CodecChunked : CodecZstd;
                extent.stored_size = stored;
                extent.sha256 = hash.Final();
            }
        }
        if (!compressed) {
            Seek(start);
            hash.Reset();
            ReadSource(in, extent.size, [this](const u8* data, size_t n) {
                hash.Update(data, n);
                Write(data, n);
                return true;
            });
            extent.codec = CodecRaw;
            extent.stored_size = extent.size;
            extent.sha256 = hash.Final();
        }
        cursor = start + extent.stored_size;
        Remember(extent);
        Complete(index, extent);
    }

    void Seek(u64 offset) {
        if (!out.Seek(static_cast<s64>(offset))) {
            throw PackError(PackResult::IoError, "cannot seek " + ToUtf8(part));
        }
    }

    void Complete(size_t index, const Extent& extent) {
        extents[index] = extent;
        done[index] = true;
        if (options.delete_sources) {
            chunk.push_back(index);
            chunk_bytes += extent.size;
        }
        ++progress.files_done;
        Report();
    }

    void AppendJournal(const std::string& lines) {
        Common::FS::IOFile log{journal, Common::FS::FileAccessMode::Append};
        if (!log.IsOpen() || log.WriteString(lines) != lines.size() || !log.Commit()) {
            throw PackError(PackResult::IoError, "cannot write " + ToUtf8(journal));
        }
    }

    // Archive data first, then the journal, then the deletes, so an interruption loses nothing.
    void Checkpoint() {
        if (chunk.empty()) {
            return;
        }
        if (!out.Commit()) {
            throw PackError(PackResult::IoError, "cannot sync " + ToUtf8(part));
        }
        std::string lines;
        for (const auto index : chunk) {
            const auto& extent = extents[index];
            lines += Json{{"file", index},
                          {"size", extent.size},
                          {"sha256", ToHex(extent.sha256)},
                          {"offset", extent.offset},
                          {"stored_size", extent.stored_size},
                          {"codec", extent.codec}}
                         .dump();
            lines += '\n';
        }
        AppendJournal(lines);
        for (const auto index : chunk) {
            RemoveFile(SourceOf(index));
        }
        chunk.clear();
        chunk_bytes = 0;
    }

    void Finish() {
        // Meta blocks follow the last extent, as pack.py writes them.
        Seek(cursor);
        std::vector<std::pair<u64, u32>> meta;
        for (const auto& package : plan.packages) {
            if (package.meta.size() > std::numeric_limits<u32>::max()) {
                throw PackError(PackResult::IoError, "package metadata is too large");
            }
            meta.emplace_back(package.meta.empty() ? 0 : cursor,
                              static_cast<u32>(package.meta.size()));
            Write(package.meta.data(), package.meta.size());
            cursor += package.meta.size();
        }
        const u64 file_size = cursor;

        const auto toc = BuildToc(meta);
        std::array<u8, 32> toc_hash{};
        unsigned int hash_length{};
        EVP_Digest(toc.data(), toc.size(), toc_hash.data(), &hash_length, EVP_sha256(), nullptr);

        // UUID: SHA-256 over title_id (u64), version (u32) and kind (u8) of each package.
        Sha256 uuid_hash;
        for (const auto& package : plan.packages) {
            std::vector<u8> identity(13);
            PutLE(identity, 0, package.title_id, 8);
            PutLE(identity, 8, package.version, 4);
            identity[12] = package.kind;
            uuid_hash.Update(identity.data(), identity.size());
        }
        const auto uuid = uuid_hash.Final();

        std::vector<u8> super(SuperblockSize);
        PutBytes(super, 0x00, Magic);
        PutLE(super, 0x04, SuperblockSize, 2);
        PutLE(super, 0x06, 1, 2);
        PutLE(super, 0x08, SuperblockSize, 8);
        PutLE(super, 0x10, toc.size(), 8);
        PutBytes(super, 0x18, toc_hash);
        PutLE(super, 0x38, layout.blob_offset, 8);
        PutLE(super, 0x40, file_size, 8);
        PutLE(super, 0x48, plan.packages.size(), 4);
        PutBytes(super, 0x50, std::span{uuid}.first(16));

        Seek(0);
        Write(super.data(), super.size());
        Write(toc.data(), toc.size());
        if (!out.SetSize(file_size) || !out.Commit()) {
            throw PackError(PackResult::IoError, "cannot finish " + ToUtf8(part));
        }
    }

    // Every field is written little-endian at its documented offset. The package record is
    // 0x40 bytes with 20 reserved bytes at 0x2C, as NupContainer reads it.
    std::vector<u8> BuildToc(const std::vector<std::pair<u64, u32>>& meta) const {
        std::vector<u8> toc(layout.toc_size);
        const u64 dir_count = layout.dirs.size();
        PutBytes(toc, 0x00, TocMagic);
        PutLE(toc, 0x04, plan.packages.size(), 4);
        PutLE(toc, 0x08, dir_count, 8);
        PutLE(toc, 0x10, layout.files.size(), 8);

        size_t pos = TocHeaderSize;
        for (size_t i = 0; i < plan.packages.size(); ++i) {
            const auto& package = plan.packages[i];
            const auto& record = layout.packages[i];
            PutLE(toc, pos + 0x00, package.title_id, 8);
            PutLE(toc, pos + 0x08, record.root_dir, 4);
            PutLE(toc, pos + 0x0C, record.exefs_dir, 4);
            PutLE(toc, pos + 0x10, record.romfs_dir, 4);
            PutLE(toc, pos + 0x14, package.version, 4);
            toc[pos + 0x18] = package.kind;
            toc[pos + 0x19] = package.flags;
            PutLE(toc, pos + 0x20, meta[i].first, 8);
            PutLE(toc, pos + 0x28, meta[i].second, 4);
            pos += PackageRecordSize;
        }
        for (const auto& dir : layout.dirs) {
            PutLE(toc, pos + 0x00, layout.pool_index.at(dir.name), 4);
            PutLE(toc, pos + 0x04, dir.name.size(), 4);
            PutLE(toc, pos + 0x08, dir.first_child, 4);
            PutLE(toc, pos + 0x0C, dir.child_count, 4);
            pos += DirRecordSize;
        }
        for (size_t i = 0; i < layout.files.size(); ++i) {
            const auto& file = layout.files[i];
            const auto& extent = extents[i];
            PutLE(toc, pos + 0x00, layout.pool_index.at(file.name), 4);
            PutLE(toc, pos + 0x04, file.name.size(), 4);
            PutLE(toc, pos + 0x08, extent.size, 8);
            // Empty files have no extent: offset, size and codec are all zero.
            if (extent.size != 0) {
                PutLE(toc, pos + 0x10, extent.offset, 8);
                PutLE(toc, pos + 0x18, extent.stored_size, 8);
                toc[pos + 0x40] = extent.codec;
            }
            PutBytes(toc, pos + 0x20, extent.sha256);
            pos += FileRecordSize;
        }
        for (const u64 child : layout.children) {
            const u64 id = (child & Layout::FileTag) ? dir_count + static_cast<u32>(child) : child;
            PutLE(toc, pos, id, 4);
            pos += sizeof(u32);
        }
        PutLE(toc, 0x18, pos, 8);
        PutLE(toc, 0x20, layout.pool.size(), 8);
        std::memcpy(toc.data() + pos, layout.pool.data(), layout.pool.size());
        return toc;
    }

    void RemoveSourceFolders() {
        for (const auto& entry : plan.entries) {
            const auto depth = std::ranges::count(entry.path, '/');
            const bool top = entry.directory &&
                             (depth == 0 || (depth == 1 && entry.path.starts_with("data/")));
            if (top) {
                const auto source = dump_root / FromUtf8(entry.source);
                RemoveFile(source.parent_path() / MetaSidecar);
                RemoveEmptyTree(source);
                RemoveEmptyParents(source.parent_path(), dump_root);
            }
        }
    }

    void Report() {
        last_report = progress.bytes_done;
        if (progress_cb) {
            progress_cb(progress);
        }
    }

    fs::path dump_root;
    fs::path archive;
    fs::path part;
    fs::path journal;
    PackOptions options;
    std::function<void(const PackProgress&)> progress_cb;
    const std::atomic_bool* cancel;

    Plan plan;
    Layout layout;
    std::vector<Extent> extents;
    std::vector<bool> done;
    std::vector<std::pair<size_t, Extent>> journaled;

    struct DigestHash {
        size_t operator()(const Digest& digest) const {
            size_t value;
            std::memcpy(&value, digest.data(), sizeof(value));
            return value;
        }
    };
    std::unordered_map<Digest, Extent, DigestHash> by_hash;
    std::unordered_set<u64> sizes_seen;

    Common::FS::IOFile out;
    u64 cursor = 0;
    u64 resume_end = 0;
    std::vector<size_t> chunk;
    u64 chunk_bytes = 0;
    std::vector<u8> buffer;
    std::vector<u8> out_buffer;
    Sha256 hash;
    std::unique_ptr<ZstdContext> compressor;
    PackProgress progress{};
    u64 last_report = 0;
    u64 file_counted = 0;
};

} // namespace

bool IsLooseDump(const fs::path& dir) {
    return HasBootableExeFS(dir);
}

std::optional<fs::path> DumpRootFromMain(const fs::path& main) {
    // The Qt game list stores the exefs folder rather than exefs/main.
    std::error_code ec;
    const auto exefs = fs::is_directory(main, ec) ? main : main.parent_path();
    if (Lower(ToUtf8(exefs.filename())) != "exefs") {
        return std::nullopt;
    }
    const auto root = Loader::LooseGameRootFromMain(exefs / "main");
    if (!root || !(IsLooseDump(*root) || FindUnversionedUpdate(*root))) {
        return std::nullopt;
    }
    return *root;
}

Metadata ProbeMetadata(const fs::path& dump_root) {
    RealVfsFilesystem vfs;
    const auto base = FindDirectory(dump_root, "base");
    const auto updates = FindDirectory(dump_root, "updates");
    const auto selected = Loader::ResolveLooseProgramPath(dump_root);

    // Newest update first, then the base (or a bare dump's root).
    std::vector<std::pair<u64, fs::path>> update_dirs;
    std::error_code ec;
    if (!updates.empty()) {
        for (const auto& entry : fs::directory_iterator(updates, ec)) {
            const auto version = ParseDecimal(ToUtf8(entry.path().filename()));
            if (version && entry.is_directory(ec)) {
                update_dirs.emplace_back(*version, entry.path());
            }
        }
    }
    std::ranges::sort(update_dirs, std::greater<>{});
    const fs::path base_dir = !base.empty() ? base : (updates.empty() ? dump_root : fs::path{});

    Metadata result;
    const auto probe = [&](const fs::path& dir, const std::string& label, bool names) {
        // What ExtractNup stored wins over the dump's own, as it does when packing.
        if (const auto sidecar = dir / MetaSidecar; IsFile(sidecar)) {
            try {
                for (auto& [type, payload] : ParseTlvs(ReadWholeFile(sidecar))) {
                    if (type == TlvDisplayVersion && result.display_version.empty()) {
                        result.display_version.assign(payload.begin(), payload.end());
                        result.version_source = label;
                    } else if (type == TlvTitleName && names && result.title_name.empty()) {
                        result.title_name.assign(payload.begin(), payload.end());
                    } else if (type == TlvIcon && names && result.icon.empty()) {
                        result.icon = std::move(payload);
                    }
                }
            } catch (const PackError&) {
                // PackDump reports a damaged file; probing shows what the dump has.
            }
        }
        const auto loader = OpenLoader(vfs, dir);
        if (!loader) {
            return;
        }
        if (result.display_version.empty()) {
            std::string version;
            if (loader->ReadDisplayVersion(version) == Loader::ResultStatus::Success &&
                !version.empty()) {
                result.display_version = version;
                result.version_source = label;
            }
        }
        if (names) {
            NACP control;
            if (result.title_name.empty() &&
                loader->ReadControlData(control) == Loader::ResultStatus::Success) {
                result.title_name = control.GetApplicationName();
            }
            std::vector<u8> icon;
            if (result.icon.empty() &&
                loader->ReadIcon(icon) == Loader::ResultStatus::Success) {
                result.icon = std::move(icon);
            }
        }
    };
    if (selected && IsProgramVariant(*selected)) {
        probe(selected->parent_path().parent_path(),
              "program " + ToUtf8(selected->parent_path().parent_path().filename()), true);
        return result;
    }
    if (selected && IsConsolidatedProgram(*selected)) {
        const auto program = selected->parent_path().parent_path();
        const auto version = ParseDecimal(ToUtf8(program.parent_path().filename()));
        probe(program, version ? "update " + std::to_string(*version) : "update", true);
    }
    for (const auto& [version, dir] : update_dirs) {
        probe(dir, "update " + std::to_string(version), false);
    }
    if (!base_dir.empty()) {
        probe(base_dir, "base", true);
    }
    // Names and icons fall back to the updates when the base has none.
    for (const auto& [version, dir] : update_dirs) {
        if (!result.title_name.empty() && !result.icon.empty()) {
            break;
        }
        probe(dir, "update " + std::to_string(version), true);
    }
    return result;
}

fs::path DefaultArchivePath(const fs::path& dump_root) {
    auto root = dump_root;
    if (!root.has_filename()) {
        root = root.parent_path();
    }
    return root.parent_path() / (root.filename().u8string() + u8".nup");
}

bool HasResumableJournal(const fs::path& archive) {
    std::error_code ec;
    return fs::exists(WithSuffix(archive, ".part"), ec) &&
           fs::exists(WithSuffix(archive, ".journal"), ec);
}

namespace {

u64 GetLE(std::span<const u8> buffer, size_t offset, size_t bytes) {
    u64 value = 0;
    for (size_t i = 0; i < bytes; ++i) {
        value |= static_cast<u64>(buffer[offset + i]) << (8 * i);
    }
    return value;
}

// A name from the archive becomes a path below the output folder, so it must be one plain
// component.
bool IsPlainName(std::string_view name) {
#ifdef _WIN32
    constexpr std::string_view forbidden{"/\\:\0", 4};
#else
    constexpr std::string_view forbidden{"/\\\0", 3};
#endif
    return !name.empty() && name != "." && name != ".." &&
           name.find_first_of(forbidden) == std::string_view::npos;
}

// Every component of `path` was a node name checked here when it was visited, so the path
// cannot reach outside the package folder.
fs::path MemberPath(const std::string& path, const std::string& name) {
    if (!IsPlainName(name)) {
        throw PackError(PackResult::InvalidSource, "unsafe name in the archive: " + path);
    }
    return FromUtf8(path);
}

// The folder Discovery reads the package back from. An archive with several base packages is a
// multi-program dump (a Switch 2 Edition next to the original game's program): each one goes to
// program/<index>, the index being the low bits of its title ID.
fs::path PackageFolder(const NupContainer::PackageInfo& package, bool multi_program) {
    switch (package.kind) {
    case NupContainer::PackageKind::Base:
        if (multi_program) {
            return fs::path{"program"} /
                   std::to_string(package.title_id - GetBaseTitleID(package.title_id));
        }
        return "base";
    case NupContainer::PackageKind::Update:
        return fs::path{package.edition_upgrade ? "upgrade" : "updates"} /
               std::to_string(package.version);
    case NupContainer::PackageKind::Addon:
        break;
    }
    return fs::path{"dlc"} / fmt::format("{:016X}", package.title_id) /
           std::to_string(package.version);
}

class Extractor {
public:
    Extractor(const fs::path& archive_, const fs::path& output_,
              const std::function<void(const PackProgress&)>& progress_,
              const std::atomic_bool* cancel_)
        : archive{archive_}, output{output_}, progress_cb{progress_}, cancel{cancel_},
          buffer(ReadBufferSize) {}

    void Run() {
        std::error_code ec;
        const bool existed = fs::exists(output, ec);
        if (existed && !IsEmptyDirectory(output)) {
            throw PackError(PackResult::InvalidSource,
                            "the target folder is not empty: " + ToUtf8(output));
        }
        RealVfsFilesystem vfs;
        auto file = vfs.OpenFile(Common::FS::PathToUTF8String(archive), OpenMode::Read);
        if (!file) {
            throw PackError(PackResult::IoError, "cannot open " + ToUtf8(archive));
        }
        NupContainer nup{file};
        if (nup.GetStatus() != Loader::ResultStatus::Success) {
            throw PackError(PackResult::InvalidSource, "not a valid NUP file: " + ToUtf8(archive));
        }

        const auto& packages = nup.GetPackages();
        const bool multi_program =
            std::ranges::count(packages, NupContainer::PackageKind::Base,
                               &NupContainer::PackageInfo::kind) > 1;
        std::vector<fs::path> folders;
        for (size_t i = 0; i < packages.size(); ++i) {
            auto folder = PackageFolder(packages[i], multi_program);
            if (std::ranges::find(folders, folder) != folders.end()) {
                throw PackError(PackResult::InvalidSource,
                                "two packages belong in " + ToUtf8(folder));
            }
            folders.push_back(std::move(folder));
            nup.ForEachMember(i, [this](const std::string&, const std::string&,
                                        const VirtualFile& member,
                                        const std::array<u8, 0x20>&) {
                if (member) {
                    ++progress.files_total;
                    progress.bytes_total += member->GetSize();
                }
                return true;
            });
        }

        fs::create_directories(output, ec);
        if (ec) {
            throw PackError(PackResult::IoError, "cannot create " + ToUtf8(output));
        }
        remove_on_failure = existed ? RemoveContents : RemoveFolder;
        Report();
        for (size_t i = 0; i < packages.size(); ++i) {
            const auto root = output / folders[i];
            CreateDirectory(root);
            nup.ForEachMember(i, [&](const std::string& path, const std::string& name,
                                     const VirtualFile& member,
                                     const std::array<u8, 0x20>& sha256) {
                const auto target = root / MemberPath(path, name);
                if (member) {
                    WriteMember(*member, target, sha256, path);
                } else {
                    CreateDirectory(target);
                }
                return true;
            });
            auto meta = file->ReadBytes(packages[i].meta_size,
                                        static_cast<size_t>(packages[i].meta_offset));
            if (packages[i].kind == NupContainer::PackageKind::Base && packages[i].version != 0) {
                std::vector<u8> version(sizeof(u32));
                std::memcpy(version.data(), &packages[i].version, version.size());
                const auto record = SerializeTlvs({{SidecarBaseVersion, std::move(version)}});
                meta.insert(meta.end(), record.begin(), record.end());
            }
            const auto sidecar = root / MetaSidecar;
            if (!meta.empty() && !fs::exists(sidecar, ec) &&
                Common::FS::IOFile{sidecar, Common::FS::FileAccessMode::Write}.WriteSpan(
                    std::span<const u8>{meta}) != meta.size()) {
                throw PackError(PackResult::IoError, "cannot write " + ToUtf8(sidecar));
            }
        }
    }

    // Leaves the output as it was before the run: missing, or empty.
    void Abort() {
        std::error_code ec;
        if (remove_on_failure == RemoveFolder) {
            fs::remove_all(output, ec);
        } else if (remove_on_failure == RemoveContents) {
            for (const auto& entry : fs::directory_iterator(output, ec)) {
                fs::remove_all(entry.path(), ec);
            }
        }
    }

private:
    void CreateDirectory(const fs::path& path) {
        std::error_code ec;
        fs::create_directories(path, ec);
        if (ec) {
            throw PackError(PackResult::IoError, "cannot create " + ToUtf8(path));
        }
    }

    void WriteMember(const VfsFile& member, const fs::path& target,
                     const std::array<u8, 0x20>& expected, const std::string& path) {
        std::error_code ec;
        // Also catches names that only differ in case on a case-insensitive filesystem.
        if (fs::exists(target, ec)) {
            throw PackError(PackResult::InvalidSource, "the archive lists " + path + " twice");
        }
        Common::FS::IOFile out{target, Common::FS::FileAccessMode::Write};
        if (!out.IsOpen()) {
            throw PackError(PackResult::IoError, "cannot create " + ToUtf8(target));
        }
        Sha256 hash;
        const u64 size = member.GetSize();
        for (u64 offset = 0; offset < size;) {
            if (cancel && cancel->load()) {
                throw PackError(PackResult::Cancelled, "cancelled");
            }
            const auto n = static_cast<size_t>(std::min<u64>(buffer.size(), size - offset));
            if (member.Read(buffer.data(), n, static_cast<size_t>(offset)) != n) {
                throw PackError(PackResult::InvalidSource, "cannot read " + path);
            }
            hash.Update(buffer.data(), n);
            if (out.WriteSpan(std::span<const u8>{buffer.data(), n}) != n) {
                throw PackError(PackResult::IoError, "write failed, the disk may be full");
            }
            offset += n;
            progress.bytes_done += n;
            Report();
        }
        if (hash.Final() != expected) {
            throw PackError(PackResult::InvalidSource,
                            path + " is damaged: its SHA-256 does not match the archive");
        }
        ++progress.files_done;
        Report();
    }

    void Report() {
        if (progress_cb) {
            progress_cb(progress);
        }
    }

    enum Cleanup { Nothing, RemoveFolder, RemoveContents };

    fs::path archive;
    fs::path output;
    std::function<void(const PackProgress&)> progress_cb;
    const std::atomic_bool* cancel;
    std::vector<u8> buffer;
    PackProgress progress{};
    Cleanup remove_on_failure = Nothing;
};

// Clones the file's extents instead of copying its data where the filesystem allows it (btrfs,
// XFS), which makes rewriting a large archive instant.
bool Reflink(const fs::path& from, const fs::path& to) {
#ifdef __linux__
    const int in = open(from.c_str(), O_RDONLY | O_CLOEXEC);
    if (in < 0) {
        return false;
    }
    const int out = open(to.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0644);
    const bool cloned = out >= 0 && ioctl(out, FICLONE, in) == 0;
    if (out >= 0) {
        close(out);
        if (!cloned) {
            RemoveFile(to);
        }
    }
    close(in);
    return cloned;
#else
    return false;
#endif
}

class MetadataEditor {
public:
    MetadataEditor(const fs::path& archive_, const Metadata& metadata_,
                   const std::function<void(const PackProgress&)>& progress_,
                   const std::atomic_bool* cancel_)
        : archive{archive_}, part{WithSuffix(archive_, ".part")}, metadata{metadata_},
          progress_cb{progress_}, cancel{cancel_} {}

    void Run() {
        if (metadata.title_name.empty() && metadata.icon.empty() &&
            metadata.display_version.empty()) {
            return;
        }
        std::error_code ec;
        if (fs::exists(part, ec)) {
            throw PackError(PackResult::IoError,
                            "a leftover " + ToUtf8(part) + " is in the way; remove it first");
        }
        Rewrite();
        RealVfsFilesystem vfs;
        if (NupContainer{vfs.OpenFile(Common::FS::PathToUTF8String(part), OpenMode::Read)}
                .GetStatus() != Loader::ResultStatus::Success) {
            throw PackError(PackResult::IoError, "the rewritten archive does not parse");
        }
        fs::rename(part, archive, ec);
        if (ec) {
            throw PackError(PackResult::IoError, "cannot replace the archive: " + ec.message());
        }
    }

    void Abort() {
        out.Close();
        RemoveFile(part);
    }

private:
    void Rewrite() {
        RealVfsFilesystem vfs;
        const auto file = vfs.OpenFile(Common::FS::PathToUTF8String(archive), OpenMode::Read);
        if (!file) {
            throw PackError(PackResult::IoError, "cannot open " + ToUtf8(archive));
        }
        NupContainer nup{file};
        if (nup.GetStatus() != Loader::ResultStatus::Success) {
            throw PackError(PackResult::InvalidSource, "not a valid NUP file: " + ToUtf8(archive));
        }
        const auto& packages = nup.GetPackages();

        // NupContainer validated both, so the offsets below are in range.
        auto super = file->ReadBytes(SuperblockSize, 0);
        const u64 toc_offset = GetLE(super, 0x08, 8);
        auto toc = file->ReadBytes(static_cast<size_t>(GetLE(super, 0x10, 8)),
                                   static_cast<size_t>(toc_offset));
        const u64 blob_offset = GetLE(super, 0x38, 8);
        const u64 file_size = GetLE(super, 0x40, 8);

        // Metadata that follows every file extent (where the packer puts it) is replaced;
        // anything else stays where it is and the new blocks are appended.
        const u64 files_at = TocHeaderSize + packages.size() * PackageRecordSize +
                             GetLE(toc, 0x08, 8) * DirRecordSize;
        u64 data_end = blob_offset;
        for (u64 i = 0; i < GetLE(toc, 0x10, 8); ++i) {
            const u64 record = files_at + i * FileRecordSize;
            data_end = std::max(data_end, GetLE(toc, record + 0x10, 8) + GetLE(toc, record + 0x18, 8));
        }
        u64 first_meta = file_size;
        for (const auto& package : packages) {
            if (package.meta_size != 0) {
                first_meta = std::min(first_meta, package.meta_offset);
            }
        }
        const u64 keep = first_meta >= data_end ? first_meta : file_size;

        // Same targets as packing: the base (else the program package the loader boots), and
        // the newest update for the version.
        const auto newest = nup.FindBestUpdatePackage();
        const size_t target = nup.FindBasePackage().value_or(newest.value_or(0));
        std::vector<std::vector<u8>> metas;
        for (size_t i = 0; i < packages.size(); ++i) {
            auto block = file->ReadBytes(packages[i].meta_size,
                                         static_cast<size_t>(packages[i].meta_offset));
            auto tlvs = ParseTlvs(block);
            const bool set_version = !metadata.display_version.empty() &&
                                     (i == target || (newest && i == *newest));
            if (i == target && !metadata.title_name.empty()) {
                SetTlv(tlvs, TlvTitleName, StringBytes(metadata.title_name));
            }
            if (i == target && !metadata.icon.empty()) {
                SetTlv(tlvs, TlvIcon, metadata.icon);
            }
            if (set_version) {
                SetTlv(tlvs, TlvDisplayVersion, StringBytes(metadata.display_version));
            }
            const bool changed = i == target || set_version;
            metas.push_back(changed ? SerializeTlvs(std::move(tlvs)) : std::move(block));
            if (metas.back().size() > std::numeric_limits<u32>::max()) {
                throw PackError(PackResult::IoError, "package metadata is too large");
            }
        }

        u64 cursor = keep;
        for (size_t i = 0; i < metas.size(); ++i) {
            const size_t record = TocHeaderSize + i * PackageRecordSize;
            PutLE(toc, record + 0x20, metas[i].empty() ? 0 : cursor, 8);
            PutLE(toc, record + 0x28, metas[i].size(), 4);
            cursor += metas[i].size();
        }
        std::array<u8, 32> toc_hash{};
        unsigned int hash_length{};
        EVP_Digest(toc.data(), toc.size(), toc_hash.data(), &hash_length, EVP_sha256(), nullptr);
        PutBytes(super, 0x18, toc_hash);
        PutLE(super, 0x40, cursor, 8);

        progress.bytes_total = keep;
        if (Reflink(archive, part)) {
            out.Open(part, Common::FS::FileAccessMode::ReadWrite);
            progress.bytes_done = keep;
        } else {
            CopyPrefix(keep);
        }
        if (!out.IsOpen()) {
            throw PackError(PackResult::IoError, "cannot create " + ToUtf8(part));
        }
        Report();
        WriteAt(0, super);
        WriteAt(toc_offset, toc);
        if (!out.SetSize(keep)) {
            throw PackError(PackResult::IoError, "cannot resize " + ToUtf8(part));
        }
        u64 at = keep;
        for (const auto& meta : metas) {
            WriteAt(at, meta);
            at += meta.size();
        }
        if (!out.Commit()) {
            throw PackError(PackResult::IoError, "cannot sync " + ToUtf8(part));
        }
        out.Close();
    }

    void CopyPrefix(u64 size) {
        Common::FS::IOFile in{archive, Common::FS::FileAccessMode::Read};
        out.Open(part, Common::FS::FileAccessMode::Write);
        if (!in.IsOpen() || !out.IsOpen()) {
            throw PackError(PackResult::IoError, "cannot copy " + ToUtf8(archive));
        }
        std::vector<u8> buffer(ReadBufferSize);
        while (progress.bytes_done < size) {
            if (cancel && cancel->load()) {
                throw PackError(PackResult::Cancelled, "cancelled");
            }
            const auto n =
                static_cast<size_t>(std::min<u64>(buffer.size(), size - progress.bytes_done));
            if (in.ReadSpan(std::span{buffer.data(), n}) != n) {
                throw PackError(PackResult::IoError, "cannot read " + ToUtf8(archive));
            }
            if (out.WriteSpan(std::span<const u8>{buffer.data(), n}) != n) {
                throw PackError(PackResult::IoError, "write failed, the disk may be full");
            }
            progress.bytes_done += n;
            Report();
        }
    }

    void WriteAt(u64 offset, std::span<const u8> data) {
        if (!out.Seek(static_cast<s64>(offset)) || out.WriteSpan(data) != data.size()) {
            throw PackError(PackResult::IoError, "write failed, the disk may be full");
        }
    }

    void Report() {
        if (progress_cb) {
            progress_cb(progress);
        }
    }

    fs::path archive;
    fs::path part;
    Metadata metadata;
    std::function<void(const PackProgress&)> progress_cb;
    const std::atomic_bool* cancel;
    Common::FS::IOFile out;
    PackProgress progress{};
};

class Recoder {
public:
    Recoder(const fs::path& archive_, const fs::path& output_, const PackOptions& options_,
            const std::function<void(const PackProgress&)>& progress_,
            const std::atomic_bool* cancel_)
        : archive{archive_}, output{output_}, part{WithSuffix(output_, ".part")},
          options{options_}, progress_cb{progress_}, cancel{cancel_} {}

    void Run() {
        std::error_code ec;
        if (fs::exists(output, ec) || fs::exists(part, ec)) {
            throw PackError(PackResult::InvalidSource,
                            ToUtf8(output) + " or its .part already exists");
        }
        RealVfsFilesystem vfs;
        const auto file = vfs.OpenFile(Common::FS::PathToUTF8String(archive), OpenMode::Read);
        if (!file) {
            throw PackError(PackResult::IoError, "cannot open " + ToUtf8(archive));
        }
        NupContainer nup{file};
        if (nup.GetStatus() != Loader::ResultStatus::Success) {
            throw PackError(PackResult::InvalidSource, "not a valid NUP file: " + ToUtf8(archive));
        }
        const auto& packages = nup.GetPackages();
        auto super = file->ReadBytes(SuperblockSize, 0);
        const u64 toc_offset = GetLE(super, 0x08, 8);
        auto toc = file->ReadBytes(static_cast<size_t>(GetLE(super, 0x10, 8)),
                                   static_cast<size_t>(toc_offset));
        const u64 blob_offset = GetLE(super, 0x38, 8);
        const u64 dir_count = GetLE(toc, 0x08, 8);
        const u64 file_count = GetLE(toc, 0x10, 8);
        const u64 files_at =
            TocHeaderSize + packages.size() * PackageRecordSize + dir_count * DirRecordSize;

        struct Item {
            u64 content_size{};
            size_t first{};
            std::vector<size_t> users;
        };
        std::map<std::pair<u64, u64>, Item> items;
        for (u64 i = 0; i < file_count; ++i) {
            const u64 record = files_at + i * FileRecordSize;
            const u64 content_size = GetLE(toc, record + 0x08, 8);
            if (content_size == 0) {
                continue;
            }
            const u64 extent_offset = GetLE(toc, record + 0x10, 8);
            const u64 extent_size = GetLE(toc, record + 0x18, 8);
            auto& item = items[{extent_offset, extent_size}];
            if (item.users.empty()) {
                item.content_size = content_size;
                item.first = static_cast<size_t>(i);
                progress.bytes_total += content_size;
            }
            item.users.push_back(static_cast<size_t>(i));
        }
        out.Open(part, Common::FS::FileAccessMode::Write);
        if (!out.IsOpen()) {
            throw PackError(PackResult::IoError, "cannot create " + ToUtf8(part));
        }
        Report();
        WriteZeros(blob_offset);
        ZstdContext zstd{options.zstd_level};
        std::vector<u8> buffer(ReadBufferSize);
        u64 cursor = blob_offset;
        for (auto& [key, item] : items) {
            if (cancel && cancel->load()) {
                throw PackError(PackResult::Cancelled, "cancelled");
            }
            const auto content = nup.OpenFile(item.first);
            if (!content || content->GetSize() != item.content_size) {
                throw PackError(PackResult::IoError, "cannot read a member of " + ToUtf8(archive));
            }
            const u64 start = AlignUp(cursor, ExtentAlignment);
            Seek(cursor);
            WriteZeros(start - cursor);
            const u8 old_codec = toc[files_at + item.first * FileRecordSize + 0x40];
            u64 stored = 0;
            u8 codec = old_codec;
            if (item.content_size <= options.chunk_min_size) {
                stored = key.second;
                for (u64 at = 0; at < stored;) {
                    const auto n = static_cast<size_t>(std::min<u64>(buffer.size(), stored - at));
                    if (file->Read(buffer.data(), n, static_cast<size_t>(key.first + at)) != n) {
                        throw PackError(PackResult::IoError, "cannot read " + ToUtf8(archive));
                    }
                    Emit({buffer.data(), n});
                    at += n;
                }
            } else {
                const auto feed = [&](const auto& sink) {
                    for (u64 at = 0; at < item.content_size;) {
                        const auto n = static_cast<size_t>(
                            std::min<u64>(buffer.size(), item.content_size - at));
                        if (content->Read(buffer.data(), n, static_cast<size_t>(at)) != n) {
                            throw PackError(PackResult::IoError,
                                            "cannot decode a member of " + ToUtf8(archive));
                        }
                        at += n;
                        if (!sink(buffer.data(), n)) {
                            return;
                        }
                    }
                };
                codec = CodecChunked;
                const bool chunked =
                    options.zstd_level > 0 &&
                    EncodeChunked(
                        zstd, item.content_size, feed,
                        [&](const u8* data, size_t n) { Emit({data, n}); },
                        [&](const std::vector<u8>& table) {
                            Seek(start);
                            Emit(table);
                        },
                        stored);
                if (!chunked) {
                    Seek(start);
                    feed([&](const u8* data, size_t n) {
                        Emit({data, n});
                        return true;
                    });
                    codec = CodecRaw;
                    stored = item.content_size;
                }
            }
            for (const size_t user : item.users) {
                const u64 record = files_at + user * FileRecordSize;
                PutLE(toc, record + 0x10, start, 8);
                PutLE(toc, record + 0x18, stored, 8);
                PutLE(toc, record + 0x40, codec, 1);
            }
            cursor = start + stored;
            progress.bytes_done += item.content_size;
            Report();
        }

        Seek(cursor);
        for (size_t i = 0; i < packages.size(); ++i) {
            if (packages[i].meta_size == 0) {
                continue;
            }
            const auto block = file->ReadBytes(packages[i].meta_size,
                                               static_cast<size_t>(packages[i].meta_offset));
            PutLE(toc, TocHeaderSize + i * PackageRecordSize + 0x20, cursor, 8);
            Emit(block);
            cursor += block.size();
        }
        Sha256 toc_hash;
        toc_hash.Update(toc.data(), toc.size());
        PutBytes(super, 0x18, toc_hash.Final());
        PutLE(super, 0x40, cursor, 8);
        Seek(0);
        Emit(super);
        Seek(toc_offset);
        Emit(toc);
        if (!out.Commit()) {
            throw PackError(PackResult::IoError, "cannot sync " + ToUtf8(part));
        }
        out.Close();
        NupContainer written{vfs.OpenFile(Common::FS::PathToUTF8String(part), OpenMode::Read)};
        if (written.GetStatus() != Loader::ResultStatus::Success) {
            throw PackError(PackResult::IoError, "the recoded archive does not parse");
        }
        if (written.VerifyIntegrity([&](size_t, size_t) {
                return !(cancel && cancel->load());
            }) != Loader::ResultStatus::Success) {
            if (cancel && cancel->load()) {
                throw PackError(PackResult::Cancelled, "cancelled");
            }
            throw PackError(PackResult::IoError,
                            "the recoded archive does not match the stored SHA-256 of its members");
        }
        fs::rename(part, output, ec);
        if (ec) {
            throw PackError(PackResult::IoError, "cannot move the archive: " + ec.message());
        }
    }

    void Abort() {
        out.Close();
        RemoveFile(part);
    }

private:
    void Seek(u64 offset) {
        if (!out.Seek(static_cast<s64>(offset))) {
            throw PackError(PackResult::IoError, "cannot seek " + ToUtf8(part));
        }
    }

    void Emit(std::span<const u8> data) {
        if (out.WriteSpan(data) != data.size()) {
            throw PackError(PackResult::IoError, "write failed, the disk may be full");
        }
    }

    void WriteZeros(u64 count) {
        const std::vector<u8> zeros(static_cast<size_t>(count));
        Emit(zeros);
    }

    void Report() {
        if (progress_cb) {
            progress_cb(progress);
        }
    }

    fs::path archive;
    fs::path output;
    fs::path part;
    PackOptions options;
    std::function<void(const PackProgress&)> progress_cb;
    const std::atomic_bool* cancel;
    Common::FS::IOFile out;
    PackProgress progress{};
};

// Runs a job and turns its exceptions into a result, letting the job clean up first.
template <typename Job>
PackResult RunJob(Job& job, std::string* error_out) {
    try {
        job.Run();
        return PackResult::Success;
    } catch (const PackError& e) {
        job.Abort();
        if (error_out) {
            *error_out = e.what();
        }
        return e.result;
    } catch (const std::exception& e) {
        job.Abort();
        if (error_out) {
            *error_out = e.what();
        }
        return PackResult::IoError;
    }
}

} // namespace

PackResult ExtractNup(const fs::path& archive, const fs::path& output,
                      const std::function<void(const PackProgress&)>& progress,
                      const std::atomic_bool* cancel, std::string* error_out) {
    Extractor extractor{archive, output, progress, cancel};
    return RunJob(extractor, error_out);
}

fs::path DefaultExtractPath(const fs::path& archive) {
    return archive.parent_path() / archive.stem();
}

std::optional<Metadata> ReadNupMetadata(const fs::path& archive) {
    RealVfsFilesystem vfs;
    const auto file = vfs.OpenFile(Common::FS::PathToUTF8String(archive), OpenMode::Read);
    if (!file || NupContainer{file}.GetStatus() != Loader::ResultStatus::Success) {
        return std::nullopt;
    }
    Loader::AppLoader_NUP loader{file};
    Metadata result;
    // Whatever the loader cannot report stays empty.
    (void)loader.ReadTitle(result.title_name);
    (void)loader.ReadIcon(result.icon);
    (void)loader.ReadDisplayVersion(result.display_version);
    return result;
}

PackResult EditNupMetadata(const fs::path& archive, const Metadata& metadata,
                           const std::function<void(const PackProgress&)>& progress,
                           const std::atomic_bool* cancel, std::string* error_out) {
    MetadataEditor editor{archive, metadata, progress, cancel};
    return RunJob(editor, error_out);
}

PackResult ChunkNup(const fs::path& archive, const fs::path& output, const PackOptions& options,
                    const std::function<void(const PackProgress&)>& progress,
                    const std::atomic_bool* cancel, std::string* error_out) {
    Recoder recoder{archive, output, options, progress, cancel};
    return RunJob(recoder, error_out);
}

PackResult PackDump(const fs::path& dump_root, const fs::path& archive, const PackOptions& options,
                    const std::function<void(const PackProgress&)>& progress,
                    const std::atomic_bool* cancel, std::string* error_out) {
    Packer packer{dump_root, archive, options, progress, cancel};
    try {
        return packer.Run();
    } catch (const PackError& e) {
        packer.Abort();
        if (error_out) {
            *error_out = e.what();
        }
        return e.result;
    } catch (const std::exception& e) {
        packer.Abort();
        if (error_out) {
            *error_out = e.what();
        }
        return PackResult::IoError;
    }
}

} // namespace FileSys::Nup

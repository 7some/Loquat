// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include "core/file_sys/nup_container.h"

#include <algorithm>
#include <cctype>
#include <charconv>
#include <chrono>
#include <cstddef>
#include <cstring>
#include <limits>
#include <list>
#include <map>
#include <mutex>
#include <random>
#include <set>
#include <span>
#include <unordered_map>

#include <fmt/format.h>
#include <openssl/evp.h>
#include <zstd.h>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <cerrno>
#include <csignal>
#include <unistd.h>
#endif

#include "common/fs/path_util.h"
#include "common/logging.h"
#include "common/settings.h"
#include "common/swap.h"
#include "core/file_sys/common_funcs.h"
#include "core/file_sys/program_metadata.h"
#include "core/file_sys/romfs.h"
#include "core/file_sys/vfs/vfs_offset.h"

namespace FileSys {

std::vector<std::size_t> NupContainer::FindAddonPackages(u64 program_id) const {
    std::map<u64, std::size_t> selected;
    for (std::size_t i = 0; i < packages.size(); ++i) {
        const auto& package = packages[i];
        const u64 title_id = WithPlatformOf(package.title_id, program_id);
        if (package.kind != PackageKind::Addon ||
            GetBaseTitleID(title_id) != GetBaseTitleID(program_id) ||
            title_id < GetAOCBaseTitleID(program_id) || package.romfs_dir == 0xFFFFFFFF) {
            continue;
        }
        const auto it = selected.find(package.title_id);
        if (it == selected.end() || package.version > packages[it->second].version) {
            selected[package.title_id] = i;
        }
    }
    std::vector<std::size_t> indices;
    for (const auto& entry : selected) {
        indices.push_back(entry.second);
    }
    return indices;
}

std::vector<std::pair<u64, VirtualDir>> NupContainer::GetAddonRomFS(u64 program_id) {
    std::vector<std::pair<u64, VirtualDir>> entries;
    for (const auto index : FindAddonPackages(program_id)) {
        const auto title_id = WithPlatformOf(packages[index].title_id, program_id);
        if (auto romfs = GetRomFSDir(index)) {
            LOG_INFO(Loader, "NUP add-on content {:016X} (v{}) mounted", title_id,
                     packages[index].version);
            entries.emplace_back(title_id, std::move(romfs));
        }
    }
    return entries;
}

std::vector<std::pair<u64, VirtualDir>> NupContainer::GetSiblingProgramRomFS(
    std::optional<std::size_t> running_base) {
    std::vector<std::pair<u64, VirtualDir>> entries;
    const auto main = running_base ? running_base : FindBasePackage();
    if (!main || *main >= packages.size()) {
        return entries;
    }
    const u64 running = packages[*main].title_id;
    for (std::size_t i = 0; i < packages.size(); ++i) {
        const u64 program = WithPlatformOf(packages[i].title_id, running);
        if (i == *main || packages[i].kind != PackageKind::Base ||
            GetBaseTitleID(program) != GetBaseTitleID(running) || program == running) {
            continue;
        }
        if (auto romfs = GetRomFSDir(i)) {
            entries.emplace_back(program, std::move(romfs));
        }
    }
    return entries;
}

namespace {

constexpr u32 NoDir = 0xFFFFFFFF;
u64 CurrentProcessId() {
#ifdef _WIN32
    return GetCurrentProcessId();
#else
    return static_cast<u64>(getpid());
#endif
}

bool ProcessAlive(u64 pid) {
#ifdef _WIN32
    if (pid == 0 || pid > std::numeric_limits<DWORD>::max()) {
        return false;
    }
    const HANDLE process =
        OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, static_cast<DWORD>(pid));
    if (process == nullptr) {
        return GetLastError() == ERROR_ACCESS_DENIED;
    }
    DWORD code = 0;
    const bool alive = GetExitCodeProcess(process, &code) && code == STILL_ACTIVE;
    CloseHandle(process);
    return alive;
#else
    if (pid == 0 || pid > static_cast<u64>(std::numeric_limits<pid_t>::max())) {
        return false;
    }
    return kill(static_cast<pid_t>(pid), 0) == 0 || errno == EPERM;
#endif
}

bool IsAllDigits(std::string_view text) {
    return !text.empty() && std::ranges::all_of(text, [](char c) { return c >= '0' && c <= '9'; });
}

bool IsLowerHex16(std::string_view text) {
    return text.size() == 16 && std::ranges::all_of(text, [](char c) {
        return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
    });
}

void RemoveSpillsOfEndedRuns(const std::filesystem::path& dir) {
    std::error_code ec;
    u64 removed = 0;
    u64 bytes = 0;
    const auto now = std::filesystem::file_time_type::clock::now();
    for (const auto& entry : std::filesystem::directory_iterator(dir, ec)) {
        std::error_code entry_ec;
        const auto st = entry.symlink_status(entry_ec);
        if (entry_ec || !std::filesystem::is_regular_file(st)) {
            continue;
        }
        const auto name = entry.path().filename().string();
        if (!name.ends_with(".tmp")) {
            continue;
        }
        const std::string_view stem{name.data(), name.size() - 4};
        const auto first_dash = stem.find('-');
        if (first_dash == std::string_view::npos) {
            continue;
        }
        const auto second_dash = stem.find('-', first_dash + 1);
        bool leftover = false;
        if (second_dash != std::string_view::npos) {
            if (stem.find('-', second_dash + 1) != std::string_view::npos) {
                continue;
            }
            const auto owner = stem.substr(0, first_dash);
            const auto random_hex = stem.substr(first_dash + 1, second_dash - first_dash - 1);
            const auto index = stem.substr(second_dash + 1);
            if (!owner.empty() && owner.size() <= 10 && owner[0] != '0' && IsAllDigits(owner) &&
                IsLowerHex16(random_hex) && IsAllDigits(index)) {
                u64 pid = 0;
                const auto [ptr, parse_ec] =
                    std::from_chars(owner.data(), owner.data() + owner.size(), pid);
                if (parse_ec == std::errc{} && ptr == owner.data() + owner.size()) {
                    leftover = pid != CurrentProcessId() && !ProcessAlive(pid);
                }
            }
        } else {
            const auto random_hex = stem.substr(0, first_dash);
            const auto index = stem.substr(first_dash + 1);
            if (IsLowerHex16(random_hex) && IsAllDigits(index)) {
                const auto written = entry.last_write_time(entry_ec);
                leftover = !entry_ec && now - written > std::chrono::hours{1};
            }
        }
        if (!leftover) {
            continue;
        }
        std::error_code size_ec;
        const auto size = entry.file_size(size_ec);
        if (std::filesystem::remove(entry.path(), entry_ec)) {
            ++removed;
            bytes += size_ec ? 0 : size;
        }
    }
    if (removed != 0) {
        LOG_INFO(Loader, "Removed {} NUP temporary files ({} MiB) left by earlier runs", removed,
                 bytes >> 20);
    }
}

constexpr std::size_t SuperblockSize = 0x80;
constexpr std::size_t PackageRecordSize = 0x40;
constexpr std::size_t DirRecordSize = 0x18;
constexpr std::size_t FileRecordSize = 0x50;
constexpr std::size_t TocHeaderSize = 0x30;
constexpr std::size_t TlvHeaderSize = 0x8;
constexpr u32 TocMagic = 0x01434F54; // "TOC\x01" little-endian
constexpr u8 CodecRaw = 0;
constexpr u8 CodecZstd = 1;
constexpr u8 CodecChunked = 3;
constexpr std::size_t ChunkSize = 64 * 1024;
constexpr u32 ChunkRawFlag = 0x80000000;
constexpr u8 PackageFlagStandaloneUpdate = 0x01;
constexpr u32 MaxDirDepth = 128;

#pragma pack(push, 1)
struct Superblock {
    std::array<u8, 4> magic;
    u16_le header_size;
    u16_le header_version;
    u64_le toc_offset;
    u64_le toc_size;
    std::array<u8, 0x20> toc_sha256;
    u64_le blob_offset;
    u64_le file_size;
    u32_le package_count;
    u32_le flags;
    std::array<u8, 0x10> uuid;
    std::array<u8, 0x20> reserved;
};
static_assert(sizeof(Superblock) == SuperblockSize);

struct TocHeader {
    u32_le magic;
    u32_le package_count;
    u64_le dir_count;
    u64_le file_count;
    u64_le pool_offset;
    u64_le pool_size;
    u64_le reserved;
};
static_assert(sizeof(TocHeader) == TocHeaderSize);

struct PackageRecord {
    u64_le title_id; // 0x00
    u32_le root_dir; // 0x08
    u32_le exefs_dir; // 0x0C
    u32_le romfs_dir; // 0x10
    u32_le version; // 0x14
    u8 kind; // 0x18
    u8 flags; // 0x19
    u16_le reserved; // 0x1A
    u32_le reserved2; // 0x1C
    u64_le meta_offset; // 0x20
    u32_le meta_size; // 0x28
    std::array<u8, 20> reserved3; // 0x2C
};
static_assert(sizeof(PackageRecord) == PackageRecordSize);
static_assert(offsetof(PackageRecord, title_id) == 0x00);
static_assert(offsetof(PackageRecord, root_dir) == 0x08);
static_assert(offsetof(PackageRecord, exefs_dir) == 0x0C);
static_assert(offsetof(PackageRecord, romfs_dir) == 0x10);
static_assert(offsetof(PackageRecord, version) == 0x14);
static_assert(offsetof(PackageRecord, kind) == 0x18);
static_assert(offsetof(PackageRecord, flags) == 0x19);
static_assert(offsetof(PackageRecord, reserved) == 0x1A);
static_assert(offsetof(PackageRecord, reserved2) == 0x1C);
static_assert(offsetof(PackageRecord, meta_offset) == 0x20);
static_assert(offsetof(PackageRecord, meta_size) == 0x28);

struct DirRecord {
    u32_le name_offset;
    u32_le name_length;
    u32_le first_child;
    u32_le child_count;
    u64_le reserved;
};
static_assert(sizeof(DirRecord) == DirRecordSize);

struct FileRecord {
    u32_le name_offset; // 0x00
    u32_le name_length; // 0x04
    u64_le size; // 0x08
    u64_le extent_offset; // 0x10
    u64_le extent_size; // 0x18
    std::array<u8, 0x20> sha256; // 0x20
    u8 codec; // 0x40
    u8 codec_flags; // 0x41
    u16_le reserved2; // 0x42
    std::array<u8, 12> reserved3; // 0x44
};
static_assert(sizeof(FileRecord) == FileRecordSize);
static_assert(offsetof(FileRecord, name_offset) == 0x00);
static_assert(offsetof(FileRecord, name_length) == 0x04);
static_assert(offsetof(FileRecord, size) == 0x08);
static_assert(offsetof(FileRecord, extent_offset) == 0x10);
static_assert(offsetof(FileRecord, extent_size) == 0x18);
static_assert(offsetof(FileRecord, sha256) == 0x20);
static_assert(offsetof(FileRecord, codec) == 0x40);
static_assert(offsetof(FileRecord, codec_flags) == 0x41);
static_assert(offsetof(FileRecord, reserved2) == 0x42);

struct TlvHeader {
    u16_le type;
    u16_le reserved;
    u32_le size;
};
static_assert(sizeof(TlvHeader) == TlvHeaderSize);
#pragma pack(pop)

enum MetaType : u16 {
    MetaNpdm = 0x0001,
    MetaNacp = 0x0002,
    MetaIcon = 0x0003,
    MetaDisplayVersion = 0x0004,
    MetaTitleName = 0x0005,
    MetaPublisher = 0x0006,
    MetaSourceDump = 0x0008,
    MetaLocalizedTitles = 0x0009,
    MetaLocalizedIcons = 0x000A,
};

bool Sha256(const u8* data, std::size_t size, std::array<u8, 0x20>& out) {
    unsigned int length = 0;
    EVP_Digest(data, size, out.data(), &length, EVP_sha256(), nullptr);
    return length == out.size();
}

/// A member file whose extent is zstd-compressed. Decompresses on first read and caches the
/// result (LRU-evicted); a file over half the cache cap is decompressed once to a temporary file.
class NupVfsFile final : public VfsFile {
public:
    NupVfsFile(VirtualFile backing_, u64 extent_offset_, u64 extent_size_, u64 uncompressed_size_,
               std::string name_, std::shared_ptr<NupDecompressCache> cache_,
               std::size_t cache_index_)
        : backing(std::move(backing_)), extent_offset(extent_offset_), extent_size(extent_size_),
          uncompressed_size(uncompressed_size_), name(std::move(name_)), cache(std::move(cache_)),
          cache_index(cache_index_), cache_enabled(uncompressed_size <= cache->cap / 2) {}

    std::string GetName() const override {
        return name;
    }

    std::size_t GetSize() const override {
        return static_cast<std::size_t>(uncompressed_size);
    }

    bool Resize(std::size_t) override {
        return false;
    }

    VirtualDir GetContainingDirectory() const override {
        return nullptr;
    }

    bool IsWritable() const override {
        return false;
    }

    bool IsReadable() const override {
        return true;
    }

    std::size_t Read(u8* data, std::size_t length, std::size_t offset) const override {
        if (offset >= uncompressed_size) {
            return 0;
        }
        length = std::min(length, static_cast<std::size_t>(uncompressed_size) - offset);

        if (!cache_enabled) {
            return ReadSpilled(data, length, offset);
        }

        {
            std::scoped_lock lock{cache->mutex};
            if (const auto* cached = cache->Find(cache_index)) {
                std::memcpy(data, cached->data() + offset, length);
                return length;
            }
        }

        // Miss: decompress without holding the lock, then publish and copy.
        std::vector<u8> scratch = Decompress();
        if (scratch.empty()) {
            return 0;
        }
        {
            std::scoped_lock lock{cache->mutex};
            cache->Insert(cache_index, scratch);
            if (const auto* cached = cache->Find(cache_index)) {
                std::memcpy(data, cached->data() + offset, length);
                return length;
            }
        }
        std::memcpy(data, scratch.data() + offset, length);
        return length;
    }

    std::size_t Write(const u8*, std::size_t, std::size_t) override {
        return 0;
    }

    bool Rename(std::string_view new_name) override {
        name = std::string(new_name);
        return true;
    }

private:
    std::size_t ReadSpilled(u8* data, std::size_t length, std::size_t offset) const {
        std::shared_ptr<NupSpillFile> spill;
        {
            std::scoped_lock lock{cache->mutex};
            spill = cache->GetSpill(cache_index);
        }
        std::scoped_lock lock{spill->mutex};
        if (!spill->attempted) {
            spill->attempted = true;
            DecompressToFile(*spill);
        }
        if (!spill->file.IsOpen() || !spill->file.Seek(static_cast<s64>(offset))) {
            return 0;
        }
        return spill->file.ReadSpan(std::span{data, length});
    }

    void DecompressToFile(NupSpillFile& spill) const {
        const auto fail = [&](const char* reason) {
            LOG_ERROR(Loader, "NUP zstd decompression of {} to a temporary file failed: {}", name,
                      reason);
            spill.file.Close();
            if (!spill.path.empty()) {
                std::error_code ec;
                std::filesystem::remove(spill.path, ec);
                spill.path.clear();
            }
        };
        if (extent_size > backing->GetSize() || extent_offset > backing->GetSize() - extent_size) {
            return fail("extent out of range");
        }

        std::random_device random;
        std::error_code ec;
        std::filesystem::create_directories(cache->spill_dir, ec);
        spill.path = cache->spill_dir / fmt::format("{}-{:08x}{:08x}-{}.tmp", CurrentProcessId(),
                                                    random(), random(), cache_index);
        spill.file.Open(spill.path, Common::FS::FileAccessMode::Write);
        spill.file.Close();
        spill.file.Open(spill.path, Common::FS::FileAccessMode::ReadWrite);
        if (!spill.file.IsOpen()) {
            return fail("cannot create the temporary file");
        }
#ifndef _WIN32
        std::filesystem::remove(spill.path, ec);
        spill.path.clear();
#endif

        std::unique_ptr<ZSTD_DCtx, decltype(&ZSTD_freeDCtx)> dctx{ZSTD_createDCtx(),
                                                                  &ZSTD_freeDCtx};
        std::vector<u8> in_buffer(ZSTD_DStreamInSize());
        std::vector<u8> out_buffer(ZSTD_DStreamOutSize());
        u64 read = 0;
        u64 written = 0;
        bool frame_done = false;
        while (!frame_done && read < extent_size) {
            const auto chunk =
                static_cast<std::size_t>(std::min<u64>(in_buffer.size(), extent_size - read));
            if (backing->Read(in_buffer.data(), chunk,
                              static_cast<std::size_t>(extent_offset + read)) != chunk) {
                return fail("short read of the compressed data");
            }
            read += chunk;
            ZSTD_inBuffer input{in_buffer.data(), chunk, 0};
            ZSTD_outBuffer output{};
            do {
                output = {out_buffer.data(), out_buffer.size(), 0};
                const std::size_t result = ZSTD_decompressStream(dctx.get(), &output, &input);
                if (ZSTD_isError(result) || output.pos > uncompressed_size - written) {
                    return fail("corrupt or oversized data");
                }
                if (spill.file.WriteSpan(std::span<const u8>{out_buffer.data(), output.pos}) !=
                    output.pos) {
                    return fail("cannot write the temporary file");
                }
                written += output.pos;
                frame_done = result == 0;
            } while (!frame_done && (input.pos < input.size || output.pos == output.size));
        }
        if (!frame_done || written != uncompressed_size) {
            return fail("size mismatch");
        }
        if (!spill.file.Flush()) {
            return fail("cannot flush the temporary file");
        }
    }

    std::vector<u8> Decompress() const {
        if (extent_size > backing->GetSize() || extent_offset > backing->GetSize() - extent_size) {
            return {};
        }
        const auto compressed = backing->ReadBytes(static_cast<std::size_t>(extent_size),
                                                   static_cast<std::size_t>(extent_offset));
        if (compressed.size() != extent_size) {
            return {};
        }
        std::vector<u8> out(static_cast<std::size_t>(uncompressed_size));
        const std::size_t result =
            ZSTD_decompress(out.data(), out.size(), compressed.data(), compressed.size());
        if (ZSTD_isError(result) || result != out.size()) {
            LOG_ERROR(Loader, "NUP zstd decompression failed for {}", name);
            return {};
        }
        return out;
    }

    VirtualFile backing;
    u64 extent_offset;
    u64 extent_size;
    u64 uncompressed_size;
    std::string name;
    std::shared_ptr<NupDecompressCache> cache;
    std::size_t cache_index;
    bool cache_enabled;
};

class NupChunkedVfsFile final : public VfsFile {
public:
    NupChunkedVfsFile(VirtualFile backing_, u64 extent_offset_, u64 extent_size_,
                      u64 uncompressed_size_, std::string name_,
                      std::shared_ptr<NupDecompressCache> cache_)
        : backing(std::move(backing_)), extent_offset(extent_offset_), extent_size(extent_size_),
          uncompressed_size(uncompressed_size_), name(std::move(name_)),
          cache(std::move(cache_)) {}

    std::string GetName() const override {
        std::scoped_lock lock{mutex};
        return name;
    }

    std::size_t GetSize() const override {
        return static_cast<std::size_t>(uncompressed_size);
    }

    bool Resize(std::size_t) override {
        return false;
    }

    VirtualDir GetContainingDirectory() const override {
        return nullptr;
    }

    bool IsWritable() const override {
        return false;
    }

    bool IsReadable() const override {
        return true;
    }

    std::size_t Read(u8* data, std::size_t length, std::size_t offset) const override {
        if (offset >= uncompressed_size) {
            return 0;
        }
        length = std::min(length, static_cast<std::size_t>(uncompressed_size) - offset);
        std::scoped_lock lock{mutex};
        if (!LoadTable()) {
            return 0;
        }
        std::size_t done = 0;
        while (done < length) {
            const std::size_t pos = offset + done;
            const std::size_t block = pos / ChunkSize;
            const std::size_t in_block = pos % ChunkSize;
            const std::size_t block_len = BlockLength(block);
            const std::size_t count = std::min(length - done, block_len - in_block);
            if (in_block == 0 && count == block_len) {
                if (!DecodeBlock(block, data + done)) {
                    return done;
                }
            } else {
                if (!ReadPartialBlock(block, in_block, count, data + done)) {
                    return done;
                }
            }
            done += count;
        }
        return done;
    }

    std::size_t Write(const u8*, std::size_t, std::size_t) override {
        return 0;
    }

    bool Rename(std::string_view new_name) override {
        std::scoped_lock lock{mutex};
        name = std::string(new_name);
        return true;
    }

private:
    u64 BlockCount() const {
        return uncompressed_size / ChunkSize + (uncompressed_size % ChunkSize != 0 ? 1 : 0);
    }

    std::size_t BlockLength(std::size_t block) const {
        return static_cast<std::size_t>(
            std::min<u64>(ChunkSize, uncompressed_size - static_cast<u64>(block) * ChunkSize));
    }

    bool LoadTable() const {
        if (table_state != 0) {
            return table_state > 0;
        }
        table_state = -1;
        const u64 block_count = BlockCount();
        if (extent_size > backing->GetSize() || extent_offset > backing->GetSize() - extent_size ||
            block_count >= extent_size / sizeof(u32)) {
            LOG_ERROR(Loader, "NUP chunk table of {} is out of range", name);
            return false;
        }
        const auto blocks = static_cast<std::size_t>(block_count);
        const u64 table_bytes = block_count * sizeof(u32);
        std::vector<u32_le> sizes(blocks);
        if (backing->Read(reinterpret_cast<u8*>(sizes.data()), table_bytes,
                          static_cast<std::size_t>(extent_offset)) != table_bytes) {
            LOG_ERROR(Loader, "NUP chunk table of {} cannot be read", name);
            return false;
        }
        block_offsets.resize(blocks + 1);
        block_flags.resize(blocks);
        u64 at = table_bytes;
        for (std::size_t i = 0; i < blocks; ++i) {
            const u32 entry = sizes[i];
            const std::size_t stored = entry & ~ChunkRawFlag;
            const bool raw = (entry & ChunkRawFlag) != 0;
            if (stored == 0 || stored > ZSTD_compressBound(ChunkSize) ||
                (raw && stored != BlockLength(i))) {
                LOG_ERROR(Loader, "NUP chunk table of {} is corrupt", name);
                return false;
            }
            block_offsets[i] = at;
            block_flags[i] = raw;
            at += stored;
        }
        block_offsets[blocks] = at;
        if (at != extent_size) {
            LOG_ERROR(Loader, "NUP chunk table of {} does not match its extent", name);
            return false;
        }
        table_state = 1;
        return true;
    }

    bool DecodeBlock(std::size_t block, u8* out) const {
        const std::size_t stored = static_cast<std::size_t>(block_offsets[block + 1] -
                                                            block_offsets[block]);
        const std::size_t want = BlockLength(block);
        const auto at = static_cast<std::size_t>(extent_offset + block_offsets[block]);
        if (block_flags[block]) {
            return backing->Read(out, want, at) == want;
        }
        compressed.resize(stored);
        if (backing->Read(compressed.data(), stored, at) != stored) {
            return false;
        }
        if (!dctx) {
            dctx.reset(ZSTD_createDCtx());
        }
        const std::size_t result =
            ZSTD_decompressDCtx(dctx.get(), out, want, compressed.data(), stored);
        if (ZSTD_isError(result) || result != want) {
            LOG_ERROR(Loader, "NUP zstd decompression failed for block {} of {}", block, name);
            return false;
        }
        return true;
    }

    std::size_t CacheKey(std::size_t block) const {
        return (std::size_t{1} << 63) | static_cast<std::size_t>((extent_offset >> 4) << 20) |
               block;
    }

    bool ReadPartialBlock(std::size_t block, std::size_t in_block, std::size_t count,
                          u8* out) const {
        const std::size_t key = CacheKey(block);
        {
            std::scoped_lock lock{cache->mutex};
            if (const auto* cached = cache->Find(key)) {
                std::memcpy(out, cached->data() + in_block, count);
                return true;
            }
        }
        std::vector<u8> decoded(BlockLength(block));
        if (!DecodeBlock(block, decoded.data())) {
            return false;
        }
        std::memcpy(out, decoded.data() + in_block, count);
        std::scoped_lock lock{cache->mutex};
        cache->Insert(key, decoded);
        return true;
    }

    VirtualFile backing;
    u64 extent_offset;
    u64 extent_size;
    u64 uncompressed_size;
    std::string name;
    std::shared_ptr<NupDecompressCache> cache;

    mutable std::mutex mutex;
    mutable int table_state{};
    mutable std::vector<u64> block_offsets;
    mutable std::vector<bool> block_flags;
    mutable std::vector<u8> compressed;
    mutable std::unique_ptr<ZSTD_DCtx, decltype(&ZSTD_freeDCtx)> dctx{nullptr, &ZSTD_freeDCtx};
};

} // namespace

NupSpillFile::~NupSpillFile() {
    file.Close();
    if (!path.empty()) {
        std::error_code ec;
        std::filesystem::remove(path, ec);
    }
}

void NupContainer::RemoveLeftoverSpills(const std::filesystem::path& dir) {
    RemoveSpillsOfEndedRuns(dir);
}

u64 NupContainer::CurrentProcessIdForSpills() {
    return CurrentProcessId();
}

bool NupContainer::IsNupFile(const VirtualFile& file) {
    if (file == nullptr || file->GetSize() < SuperblockSize) {
        return false;
    }
    std::array<u8, 4> magic{};
    file->ReadObject(&magic, 0);
    return magic == HeaderMagic;
}

NupContainer::NupContainer(VirtualFile file_, std::size_t memory_cache_cap,
                           std::filesystem::path spill_dir_)
    : file(std::move(file_)), cache(std::make_shared<NupDecompressCache>()) {
    cache->cap = memory_cache_cap;
    const bool default_spill_dir = spill_dir_.empty();
    cache->spill_dir = default_spill_dir
                           ? Common::FS::GetEdenPath(Common::FS::EdenPath::CacheDir) / "nup"
                           : std::move(spill_dir_);
    if (default_spill_dir) {
        static std::once_flag sweep;
        std::call_once(sweep, [dir = cache->spill_dir] { RemoveSpillsOfEndedRuns(dir); });
    }
    if (file == nullptr) {
        return;
    }
    if (Parse()) {
        status = Loader::ResultStatus::Success;
    } else if (status == Loader::ResultStatus::ErrorNullFile) {
        status = Loader::ResultStatus::ErrorNUPBadFormat;
    }
}

NupContainer::~NupContainer() = default;

bool NupContainer::Parse() {
    if (file->GetSize() < SuperblockSize) {
        status = Loader::ResultStatus::ErrorNUPBadFormat;
        return false;
    }
    Superblock super{};
    if (file->ReadObject(&super, 0) != sizeof(Superblock)) {
        status = Loader::ResultStatus::ErrorNUPBadFormat;
        return false;
    }
    if (super.magic != HeaderMagic || super.header_size < SuperblockSize || super.flags != 0) {
        status = Loader::ResultStatus::ErrorNUPBadFormat;
        return false;
    }
    toc_offset = super.toc_offset;
    toc_size = super.toc_size;
    blob_offset = super.blob_offset;
    file_size = super.file_size;
    if (file_size != file->GetSize() || toc_offset < SuperblockSize || blob_offset > file_size ||
        toc_offset > blob_offset || toc_size > blob_offset - toc_offset ||
        blob_offset % 0x10 != 0) {
        status = Loader::ResultStatus::ErrorNUPBadFormat;
        return false;
    }

    const auto toc = file->ReadBytes(static_cast<std::size_t>(toc_size),
                                     static_cast<std::size_t>(toc_offset));
    if (toc.size() != toc_size) {
        status = Loader::ResultStatus::ErrorNUPBadFormat;
        return false;
    }
    std::array<u8, 0x20> toc_hash{};
    if (!Sha256(toc.data(), toc.size(), toc_hash) || toc_hash != super.toc_sha256) {
        LOG_ERROR(Loader, "NUP TOC SHA-256 mismatch, the file is corrupt or was modified");
        status = Loader::ResultStatus::ErrorNUPBadFormat;
        return false;
    }

    TocHeader header{};
    if (toc.size() < sizeof(header)) {
        status = Loader::ResultStatus::ErrorNUPBadFormat;
        return false;
    }
    std::memcpy(&header, toc.data(), sizeof(header));
    if (header.magic != TocMagic || header.package_count == 0 ||
        static_cast<u32>(header.package_count) != super.package_count) {
        status = Loader::ResultStatus::ErrorNUPBadFormat;
        return false;
    }

    // The counts come from the file, so bound them by the TOC size before multiplying.
    if (header.dir_count > toc.size() / DirRecordSize ||
        header.file_count > toc.size() / FileRecordSize) {
        status = Loader::ResultStatus::ErrorNUPBadFormat;
        return false;
    }
    const u64 needed = TocHeaderSize + static_cast<u64>(header.package_count) * PackageRecordSize +
                       header.dir_count * DirRecordSize + header.file_count * FileRecordSize;
    if (needed > toc.size() || header.pool_offset < needed || header.pool_offset > toc.size() ||
        header.pool_size > toc.size() - header.pool_offset ||
        (header.pool_offset - needed) % sizeof(u32) != 0) {
        status = Loader::ResultStatus::ErrorNUPBadFormat;
        return false;
    }
    const u64 children_offset = needed;
    const u64 children_bytes = header.pool_offset - needed;
    const u8* base = toc.data();

    std::size_t pos = TocHeaderSize;
    packages.reserve(header.package_count);
    for (u32 i = 0; i < header.package_count; ++i) {
        PackageRecord record{};
        std::memcpy(&record, base + pos, sizeof(record));
        pos += PackageRecordSize;
        if (record.kind > static_cast<u8>(PackageKind::Addon) ||
            (record.flags & ~PackageFlagStandaloneUpdate) != 0 ||
            record.root_dir >= header.dir_count ||
            (record.exefs_dir != NoDir && record.exefs_dir >= header.dir_count) ||
            (record.romfs_dir != NoDir && record.romfs_dir >= header.dir_count)) {
            status = Loader::ResultStatus::ErrorNUPBadFormat;
            return false;
        }
        PackageInfo package;
        package.title_id = record.title_id;
        package.version = record.version;
        package.kind = static_cast<PackageKind>(record.kind);
        package.standalone_update = (record.flags & PackageFlagStandaloneUpdate) != 0;
        package.root_dir = record.root_dir;
        package.exefs_dir = record.exefs_dir;
        package.romfs_dir = record.romfs_dir;
        if (record.meta_size > 0 && record.meta_offset != 0 && record.meta_offset <= file_size &&
            record.meta_size <= file_size - record.meta_offset) {
            package.meta_offset = record.meta_offset;
            package.meta_size = record.meta_size;
        }
        packages.push_back(std::move(package));
    }

    dirs.resize(header.dir_count);
    for (u64 i = 0; i < header.dir_count; ++i) {
        DirRecord record{};
        std::memcpy(&record, base + pos, sizeof(record));
        pos += DirRecordSize;
        if (static_cast<u64>(record.first_child) + record.child_count >
                children_bytes / sizeof(u32) ||
            static_cast<u64>(record.name_offset) + record.name_length > header.pool_size) {
            status = Loader::ResultStatus::ErrorNUPBadFormat;
            return false;
        }
        dirs[i].name = std::string(reinterpret_cast<const char*>(base) + header.pool_offset +
                                       record.name_offset,
                                   record.name_length);
        dirs[i].first_child = record.first_child;
        dirs[i].child_count = record.child_count;
    }

    files.resize(header.file_count);
    for (u64 i = 0; i < header.file_count; ++i) {
        FileRecord record{};
        std::memcpy(&record, base + pos, sizeof(record));
        pos += FileRecordSize;
        if (record.codec > CodecChunked || record.codec == 2 || record.codec_flags != 0 ||
            (record.size == 0 && (record.extent_offset != 0 || record.extent_size != 0)) ||
            (record.size != 0 &&
             (record.extent_size == 0 || record.extent_offset < blob_offset ||
              record.extent_offset % 0x10 != 0 || record.extent_offset > file_size ||
              record.extent_size > file_size - record.extent_offset)) ||
            static_cast<u64>(record.name_offset) + record.name_length > header.pool_size) {
            status = Loader::ResultStatus::ErrorNUPBadFormat;
            return false;
        }
        files[i].name = std::string(reinterpret_cast<const char*>(base) + header.pool_offset +
                                        record.name_offset,
                                    record.name_length);
        files[i].size = record.size;
        files[i].sha256 = record.sha256;
        files[i].extent_offset = record.extent_offset;
        files[i].extent_size = record.extent_size;
        files[i].codec = record.codec;
    }

    children.resize(children_bytes / sizeof(u32));
    std::memcpy(children.data(), base + children_offset, children_bytes);
    for (const u32 child : children) {
        if (child >= header.dir_count + header.file_count) {
            status = Loader::ResultStatus::ErrorNUPBadFormat;
            return false;
        }
    }

    if (!ValidateDirTree()) {
        status = Loader::ResultStatus::ErrorNUPBadFormat;
        return false;
    }

    for (auto& package : packages) {
        if (!ParseMeta(package)) {
            status = Loader::ResultStatus::ErrorNUPBadFormat;
            return false;
        }
        if (package.kind == PackageKind::Addon && package.romfs_dir == NoDir) {
            package.romfs_dir = FindNestedAddonRomFS(package.root_dir);
        }
    }
    return true;
}

u32 NupContainer::FindChildDir(u32 dir_index, std::string_view name) const {
    if (dir_index == NoDir) {
        return NoDir;
    }
    const DirNode& node = dirs[dir_index];
    const u64 end = static_cast<u64>(node.first_child) + node.child_count;
    for (u64 slot = node.first_child; slot < end; ++slot) {
        const u32 child = children[slot];
        if (child < dirs.size() && dirs[child].name.size() == name.size() &&
            std::equal(name.begin(), name.end(), dirs[child].name.begin(), [](char a, char b) {
                return std::tolower(static_cast<unsigned char>(a)) ==
                       std::tolower(static_cast<unsigned char>(b));
            })) {
            return child;
        }
    }
    return NoDir;
}

u32 NupContainer::FindNestedAddonRomFS(u32 root_dir) const {
    const auto program_romfs = [this](u32 package) {
        if (package == NoDir) {
            return NoDir;
        }
        if (const u32 direct = FindChildDir(package, "romfs"); direct != NoDir) {
            return direct;
        }
        const u32 programs = FindChildDir(package, "program");
        const u32 zero = programs != NoDir ? FindChildDir(programs, "0") : NoDir;
        return zero != NoDir ? FindChildDir(zero, "romfs") : NoDir;
    };
    if (const u32 updates = FindChildDir(root_dir, "updates"); updates != NoDir) {
        u32 best = NoDir;
        u64 best_version = 0;
        const DirNode& node = dirs[updates];
        const u64 end = static_cast<u64>(node.first_child) + node.child_count;
        for (u64 slot = node.first_child; slot < end; ++slot) {
            const u32 child = children[slot];
            if (child >= dirs.size()) {
                continue;
            }
            const auto& name = dirs[child].name;
            u64 version{};
            const auto parsed = std::from_chars(name.data(), name.data() + name.size(), version);
            if (name.empty() || parsed.ec != std::errc{} || parsed.ptr != name.data() + name.size()) {
                continue;
            }
            if (const u32 romfs = program_romfs(child);
                romfs != NoDir && (best == NoDir || version >= best_version)) {
                best = romfs;
                best_version = version;
            }
        }
        if (best != NoDir) {
            return best;
        }
    }
    return program_romfs(FindChildDir(root_dir, "base"));
}

bool NupContainer::ValidateDirTree() const {
    enum : u8 { Unvisited, InProgress, Done };
    struct Frame {
        u32 dir;
        u32 next;
    };
    // BuildDirTree expands every reference to a directory, so a directory listed by two parents
    // (or twice by one) lets a chain of them grow exponentially. Each one may have one parent.
    std::vector<bool> reachable(dirs.size(), false);
    std::vector<u32> pending;
    for (const auto& package : packages) {
        for (const u32 dir : {package.root_dir, package.exefs_dir, package.romfs_dir}) {
            if (dir != NoDir) {
                pending.push_back(dir);
            }
        }
    }
    while (!pending.empty()) {
        const u32 dir = pending.back();
        pending.pop_back();
        if (reachable[dir]) {
            continue;
        }
        reachable[dir] = true;
        const DirNode& node = dirs[dir];
        for (u32 slot = 0; slot < node.child_count; ++slot) {
            const u32 child = children[static_cast<std::size_t>(node.first_child) + slot];
            if (child < dirs.size()) {
                pending.push_back(child);
            }
        }
    }

    std::vector<bool> listed(dirs.size(), false);
    for (u32 dir = 0; dir < dirs.size(); ++dir) {
        if (!reachable[dir]) {
            continue;
        }
        const DirNode& node = dirs[dir];
        for (u32 slot = 0; slot < node.child_count; ++slot) {
            const u32 child = children[static_cast<std::size_t>(node.first_child) + slot];
            if (child >= dirs.size()) {
                continue;
            }
            if (listed[child]) {
                LOG_ERROR(Loader, "NUP directory is listed more than once");
                return false;
            }
            listed[child] = true;
        }
    }

    std::vector<u8> state(dirs.size(), Unvisited);
    std::vector<u32> height(dirs.size(), 0);
    std::vector<Frame> stack;
    for (u32 start = 0; start < dirs.size(); ++start) {
        if (state[start] != Unvisited) {
            continue;
        }
        state[start] = InProgress;
        stack.push_back({start, 0});
        while (!stack.empty()) {
            const Frame frame = stack.back();
            const DirNode& node = dirs[frame.dir];
            if (frame.next == node.child_count) {
                state[frame.dir] = Done;
                stack.pop_back();
                if (!stack.empty()) {
                    u32& parent_height = height[stack.back().dir];
                    parent_height = std::max(parent_height, height[frame.dir] + 1);
                }
                continue;
            }
            ++stack.back().next;
            const u32 child = children[static_cast<std::size_t>(node.first_child) + frame.next];
            if (child >= dirs.size()) {
                continue;
            }
            if (state[child] == InProgress) {
                LOG_ERROR(Loader, "NUP directory tree contains a cycle");
                return false;
            }
            if (state[child] == Done) {
                height[frame.dir] = std::max(height[frame.dir], height[child] + 1);
            } else {
                state[child] = InProgress;
                stack.push_back({child, 0});
            }
            if (stack.size() + height[child] > MaxDirDepth) {
                LOG_ERROR(Loader, "NUP directory tree is nested too deeply");
                return false;
            }
        }
    }
    return true;
}

bool NupContainer::ParseMeta(PackageInfo& package) {
    if (package.meta_offset == 0) {
        return true;
    }
    const auto block = file->ReadBytes(static_cast<std::size_t>(package.meta_size),
                                       static_cast<std::size_t>(package.meta_offset));
    if (block.size() != package.meta_size) {
        return false;
    }
    std::size_t pos = 0;
    while (pos + TlvHeaderSize <= block.size()) {
        TlvHeader header{};
        std::memcpy(&header, block.data() + pos, sizeof(header));
        pos += TlvHeaderSize;
        if (pos + header.size > block.size()) {
            return false;
        }
        const u8* payload = block.data() + pos;
        pos += header.size;
        switch (header.type) {
        case MetaNpdm:
            package.npdm.assign(payload, payload + header.size);
            break;
        case MetaNacp:
            // Raw NACP carries edition launch metadata and legacy save/DLC ownership.
            if (header.size != 0x4000) {
                return false;
            }
            package.nacp.assign(payload, payload + header.size);
            break;
        case MetaIcon:
            package.icon.assign(payload, payload + header.size);
            break;
        case MetaTitleName:
            package.title_name = std::string(reinterpret_cast<const char*>(payload), header.size);
            break;
        case MetaPublisher:
            package.publisher = std::string(reinterpret_cast<const char*>(payload), header.size);
            break;
        case EditionUpgradeMetadata:
            package.edition_upgrade = package.kind == PackageKind::Update && header.size == 0;
            break;
        case MetaSourceDump:
            package.source_dump = std::string(reinterpret_cast<const char*>(payload), header.size);
            break;
        case MetaDisplayVersion:
            package.display_version =
                std::string(reinterpret_cast<const char*>(payload), header.size);
            break;
        case MetaLocalizedTitles:
        case MetaLocalizedIcons: {
            const bool is_title = header.type == MetaLocalizedTitles;
            std::size_t record_pos = 0;
            while (record_pos < header.size) {
                const u8 lang_length = payload[record_pos++];
                if (record_pos + lang_length + sizeof(u32) > header.size) {
                    return false;
                }
                const std::string lang(reinterpret_cast<const char*>(payload) + record_pos,
                                       lang_length);
                record_pos += lang_length;
                u32 data_length = 0;
                std::memcpy(&data_length, payload + record_pos, sizeof(data_length));
                record_pos += sizeof(data_length);
                if (record_pos + data_length > header.size) {
                    return false;
                }
                if (is_title) {
                    package.localized_titles.emplace_back(
                        lang, std::string(reinterpret_cast<const char*>(payload) + record_pos,
                                          data_length));
                } else {
                    package.localized_icons.emplace_back(
                        lang, std::vector<u8>(payload + record_pos,
                                              payload + record_pos + data_length));
                }
                record_pos += data_length;
            }
            break;
        }
        default:
            break;
        }
    }
    return true;
}

std::optional<std::size_t> NupContainer::FindPackage(PackageKind kind,
                                                     std::optional<u64> title_id) const {
    for (std::size_t i = 0; i < packages.size(); ++i) {
        if (packages[i].kind != kind) {
            continue;
        }
        if (title_id && packages[i].title_id != *title_id) {
            continue;
        }
        return i;
    }
    return std::nullopt;
}

std::optional<std::size_t> NupContainer::FindBasePackage() const {
    return FindPackage(PackageKind::Base);
}

std::optional<std::size_t> NupContainer::FindBestUpdatePackage() const {
    std::optional<std::size_t> best;
    for (std::size_t i = 0; i < packages.size(); ++i) {
        if (packages[i].kind != PackageKind::Update) {
            continue;
        }
        if (!best || packages[i].version > packages[*best].version) {
            best = i;
        }
    }
    return best;
}

bool NupContainer::HasUpgradePackMarker(u32 dir_index) const {
    if (dir_index >= dirs.size()) {
        return false;
    }
    const DirNode& node = dirs[dir_index];
    const u64 end = static_cast<u64>(node.first_child) + node.child_count;
    for (u64 slot = node.first_child; slot < end; ++slot) {
        const u32 child = children[slot];
        if (child >= dirs.size()) {
            const std::string& name = files[child - dirs.size()].name;
            if (name == "AoCUpgradeVersion.txt" || name.find(".Nin_Ounce") != std::string::npos) {
                return true;
            }
        } else if (HasUpgradePackMarker(child)) {
            return true;
        }
    }
    return false;
}

std::optional<std::size_t> NupContainer::FindUpgradePack(u64 program_id) const {
    const u64 own_base = GetBaseTitleID(program_id);
    const u64 switch1_base = GetSwitch1ApplicationID(own_base);
    if (switch1_base == own_base) {
        return std::nullopt;
    }

    std::optional<std::size_t> pack;
    for (std::size_t i = 0; i < packages.size(); ++i) {
        const auto& package = packages[i];
        if (package.kind != PackageKind::Addon ||
            GetBaseTitleID(package.title_id) != switch1_base) {
            continue;
        }
        if (pack && package.version <= packages[*pack].version) {
            continue;
        }
        if (HasUpgradePackMarker(package.romfs_dir)) {
            pack = i;
        }
    }
    return pack;
}

bool IsAddonDisabled(u64 title_id, std::string_view key) {
    const auto it = Settings::values.disabled_addons.find(title_id);
    return it != Settings::values.disabled_addons.end() &&
           std::find(it->second.begin(), it->second.end(), key) != it->second.end();
}

static auto AddonBuckets(u64 title_id) {
    const auto legacy = GetBaseTitleID(GetSwitch1ApplicationID(title_id));
    const auto native = WithPlatformOf(legacy, 0x0400000000000000ULL);
    return std::array<u64, 5>{legacy, native, native + 1, legacy + 1, title_id};
}

bool IsFamilyAddonDisabled(u64 title_id, std::string_view key) {
    return std::ranges::any_of(AddonBuckets(title_id),
                               [&](u64 bucket) { return IsAddonDisabled(bucket, key); });
}

bool IsUpdateDisabled(u64 title_id, std::string_view source, u32 version) {
    const auto disabled = [&](std::string_view prefix) {
        return IsFamilyAddonDisabled(title_id, fmt::format("{}@{}", prefix, version));
    };
    return disabled(source) || disabled("Update") ||
           (source != "ExternalUpdate" && disabled("LegacyEmbeddedUpdate")) ||
           (source == "ExternalUpdate" && IsAddonDisabled(title_id, "Update"));
}

static bool IsVersionSetting(std::string_view key) {
    return key.starts_with("Edition@") || key.starts_with("EmbeddedUpdate@") ||
           key.starts_with("ExternalUpdate@") || key.starts_with("LegacyEmbeddedUpdate@") ||
           key.starts_with("Update@");
}

void StoreAddonSelection(u64 title_id, const std::vector<std::string>& disabled,
                         const std::vector<std::string>& managed) {
    auto& settings = Settings::values.disabled_addons;
    const auto buckets = AddonBuckets(title_id);
    std::set<std::string> canonical;
    for (const auto id : buckets) {
        const auto it = settings.find(id);
        if (it == settings.end())
            continue;
        std::erase_if(it->second, [&](const std::string& key) {
            if (!IsVersionSetting(key))
                return false;
            if (key.starts_with("Update@") || key.starts_with("LegacyEmbeddedUpdate@")) {
                const auto suffix = key.substr(key.find('@'));
                canonical.insert("EmbeddedUpdate" + suffix);
                canonical.insert("Edition" + suffix);
                if (key.starts_with("Update@"))
                    canonical.insert("ExternalUpdate" + suffix);
            } else {
                canonical.insert(key);
            }
            return true;
        });
    }
    for (const auto& key : managed) {
        canonical.erase(key);
    }
    auto& local = settings[title_id];
    local.clear();
    for (const auto& key : disabled) {
        if (IsVersionSetting(key))
            canonical.insert(key);
        else
            local.push_back(key);
    }
    auto& destination = settings[buckets.front()];
    destination.insert(destination.end(), canonical.begin(), canonical.end());
    for (const auto id : buckets) {
        const auto it = settings.find(id);
        if (it != settings.end() && it->second.empty())
            settings.erase(it);
    }
}

bool NupContainer::HasProgramExeFS(std::size_t index) {
    const auto dir = GetExeFSDir(index);
    return dir && dir->GetFile("main") && dir->GetFile("main.npdm");
}

bool NupContainer::IsEditionUpdate(std::size_t index) {
    const auto& p = packages[index];
    if (p.kind != PackageKind::Update) {
        return false;
    }
    if (p.edition_upgrade || EditionDirectory(index) != NoDir) {
        return true;
    }
    const auto base = FindBasePackage();
    if (!base || !packages[*base].title_id || p.exefs_dir == NoDir) {
        return false;
    }
    edition_update_cache.resize(packages.size());
    auto& cached = edition_update_cache[index];
    if (!cached) {
        auto id = p.title_id & ~u64{0x800};
        const auto dir = GetExeFSDir(index);
        const auto npdm = dir ? dir->GetFile("main.npdm") : nullptr;
        ProgramMetadata metadata;
        if (npdm && metadata.Load(npdm) == Loader::ResultStatus::Success) {
            id = metadata.GetTitleID();
        }
        cached =
            (id >> 56) == 4 && ((packages[*base].title_id >> 56) == 1 || id != GetBaseTitleID(id));
    }
    return *cached;
}

std::optional<std::size_t> NupContainer::RequiredUpdatePackage() {
    std::optional<std::size_t> required;
    for (std::size_t i = 0; i < packages.size(); ++i) {
        if (packages[i].kind == PackageKind::Addon || !HasProgramExeFS(i))
            continue;
        if (packages[i].kind == PackageKind::Base || required)
            return std::nullopt;
        required = i;
    }
    return required;
}

std::vector<std::size_t> NupContainer::EnabledUpdatePackages() {
    const auto base = FindBasePackage();
    std::vector<std::size_t> updates;
    for (std::size_t i = 0; i < packages.size(); ++i) {
        const auto& p = packages[i];
        if (p.kind != PackageKind::Update)
            continue;
        const u64 id = base && packages[*base].title_id ? packages[*base].title_id : p.title_id;
        const bool edition = IsEditionUpdate(i);
        if (IsUpdateDisabled(id, edition ? "Edition" : "EmbeddedUpdate", p.version))
            continue;
        updates.push_back(i);
    }
    std::ranges::stable_sort(updates, [&](auto a, auto b) {
        return std::pair{IsEditionUpdate(a), packages[a].version} >
               std::pair{IsEditionUpdate(b), packages[b].version};
    });
    return updates;
}

std::optional<std::size_t> NupContainer::FindEnabledUpdatePackage() {
    const auto updates = EnabledUpdatePackages();
    return updates.empty() ? std::nullopt : std::optional{updates.front()};
}

VirtualFile NupContainer::OpenFile(std::size_t file_index) {
    if (file_index >= files.size()) {
        return nullptr;
    }
    const FileNode& node = files[file_index];
    if (node.size == 0) {
        return std::make_shared<VectorVfsFile>(std::vector<u8>{}, node.name);
    }
    if (node.codec == CodecRaw) {
        return std::make_shared<OffsetVfsFile>(
            file, static_cast<std::size_t>(node.extent_size),
            static_cast<std::size_t>(node.extent_offset), node.name);
    }
    if (node.codec == CodecChunked) {
        return std::make_shared<NupChunkedVfsFile>(file, node.extent_offset, node.extent_size,
                                                   node.size, node.name, cache);
    }
    return std::make_shared<NupVfsFile>(file, node.extent_offset, node.extent_size, node.size,
                                        node.name, cache, file_index);
}

void NupContainer::BuildDirTree(u32 dir_index, VectorVfsDirectory& out) {
    const DirNode& node = dirs[dir_index];
    const u64 end = static_cast<u64>(node.first_child) + node.child_count;
    for (u64 slot = node.first_child; slot < end; ++slot) {
        const u32 child = children[slot];
        if (child >= dirs.size()) {
            out.AddFile(OpenFile(child - static_cast<u32>(dirs.size())));
        } else {
            auto sub = std::make_shared<VectorVfsDirectory>(std::vector<VirtualFile>{},
                                                            std::vector<VirtualDir>{},
                                                            dirs[child].name);
            BuildDirTree(child, *sub);
            out.AddDirectory(sub);
        }
    }
}

bool NupContainer::ForEachMember(
    std::size_t package_index,
    const std::function<bool(const std::string&, const std::string&, const VirtualFile&,
                             const std::array<u8, 0x20>&)>& visit) {
    if (package_index >= packages.size()) {
        return false;
    }
    static constexpr std::array<u8, 0x20> NoHash{};
    // ValidateDirTree bounds the depth, so recursion is safe.
    const std::function<bool(u32, const std::string&)> walk = [&](u32 dir_index,
                                                                  const std::string& prefix) {
        const DirNode& node = dirs[dir_index];
        const u64 end = static_cast<u64>(node.first_child) + node.child_count;
        for (u64 slot = node.first_child; slot < end; ++slot) {
            const u32 child = children[slot];
            if (child >= dirs.size()) {
                const std::size_t index = child - dirs.size();
                const auto& name = files[index].name;
                if (!visit(prefix + name, name, OpenFile(index), files[index].sha256)) {
                    return false;
                }
            } else {
                const auto path = prefix + dirs[child].name;
                if (!visit(path, dirs[child].name, nullptr, NoHash) || !walk(child, path + "/")) {
                    return false;
                }
            }
        }
        return true;
    };
    return walk(packages[package_index].root_dir, "");
}

VirtualDir NupContainer::BuildPackageDir(u32 dir_index) {
    auto out = std::make_shared<VectorVfsDirectory>(std::vector<VirtualFile>{},
                                                    std::vector<VirtualDir>{}, dirs[dir_index].name);
    BuildDirTree(dir_index, *out);
    return out;
}

VirtualDir NupContainer::GetPackageSubdirectory(std::size_t package_index, std::string_view name) {
    if (package_index >= packages.size()) {
        return nullptr;
    }
    const auto& root = dirs[packages[package_index].root_dir];
    const u64 end = static_cast<u64>(root.first_child) + root.child_count;
    for (u64 slot = root.first_child; slot < end; ++slot) {
        const u32 child = children[slot];
        if (child < dirs.size() && dirs[child].name == name) {
            return BuildPackageDir(child);
        }
    }
    return nullptr;
}

VirtualDir NupContainer::GetExeFSDir(std::size_t package_index) {
    if (package_index >= packages.size() || packages[package_index].exefs_dir == NoDir) {
        return nullptr;
    }
    if (exefs_dir_cache.size() <= package_index) {
        exefs_dir_cache.resize(packages.size());
    }
    if (exefs_dir_cache[package_index] == nullptr) {
        auto dir = BuildPackageDir(packages[package_index].exefs_dir);
        if (dir->GetFiles().empty() && dir->GetSubdirectories().empty()) {
            return nullptr;
        }
        exefs_dir_cache[package_index] = std::move(dir);
    }
    return exefs_dir_cache[package_index];
}

VirtualDir NupContainer::GetRomFSDir(std::size_t package_index) {
    if (package_index >= packages.size() || packages[package_index].romfs_dir == NoDir) {
        return nullptr;
    }
    if (romfs_dir_cache.size() <= package_index) {
        romfs_dir_cache.resize(packages.size());
    }
    if (romfs_dir_cache[package_index] == nullptr) {
        romfs_dir_cache[package_index] = BuildPackageDir(packages[package_index].romfs_dir);
    }
    return romfs_dir_cache[package_index];
}

u32 NupContainer::EditionDirectory(std::size_t index) const {
    if (index >= packages.size()) {
        return NoDir;
    }
    const auto& package = packages[index];
    const auto wrapper = FindChildDir(package.root_dir, "program");
    for (const auto edition : {FindChildDir(package.root_dir, "program1"),
                               FindChildDir(wrapper, "program1"), FindChildDir(wrapper, "1")}) {
        if (edition != NoDir &&
            (FindChildDir(edition, "exefs") == package.exefs_dir || package.edition_upgrade)) {
            return edition;
        }
    }
    return NoDir;
}

bool NupContainer::IsEditionProgram(std::size_t index) const {
    const auto edition = EditionDirectory(index);
    return edition != NoDir && packages[index].exefs_dir != NoDir &&
           FindChildDir(edition, "exefs") == packages[index].exefs_dir;
}

VirtualDir NupContainer::GetEditionRomFSDir(std::size_t index) {
    const auto romfs = FindChildDir(EditionDirectory(index), "romfs");
    return romfs != NoDir ? BuildPackageDir(romfs) : nullptr;
}

VirtualFile NupContainer::GetLegacyControl(std::size_t index) {
    if (index >= packages.size()) {
        return nullptr;
    }
    const auto root = packages[index].root_dir;
    const auto zero = FindChildDir(FindChildDir(root, "program"), "0");
    for (const auto parent : {zero, root}) {
        const auto control = FindChildDir(parent, "control");
        for (const auto dir :
             {FindChildDir(parent, "exefs"), control, FindChildDir(control, "Acd_0"), parent}) {
            if (dir == NoDir) {
                continue;
            }
            const auto& node = dirs[dir];
            const auto end = static_cast<u64>(node.first_child) + node.child_count;
            for (u64 slot = node.first_child; slot < end; ++slot) {
                const auto child = children[slot];
                if (child >= dirs.size()) {
                    const auto file_index = child - dirs.size();
                    if (files[file_index].name == "control.nacp" && files[file_index].size == 0x4000) {
                        return OpenFile(file_index);
                    }
                }
            }
        }
    }
    return nullptr;
}

VirtualDir NupContainer::GetLegacyExeFSDir(std::size_t index) {
    if (!IsEditionProgram(index)) {
        return nullptr;
    }
    const auto root = packages[index].root_dir;
    const auto zero = FindChildDir(FindChildDir(root, "program"), "0");
    auto legacy = FindChildDir(zero, "exefs");
    if (legacy == NoDir) {
        legacy = FindChildDir(root, "exefs");
    }
    if (legacy == NoDir) {
        return nullptr;
    }
    auto dir = BuildPackageDir(legacy);
    return dir->GetFile("main") != nullptr && dir->GetFile("main.npdm") != nullptr ? dir : nullptr;
}

VirtualDir NupContainer::MergeShadowDirs(const VirtualDir& base, const VirtualDir& overlay) {
    if (base == nullptr) {
        return overlay;
    }
    if (overlay == nullptr) {
        return base;
    }

    std::map<std::string, VirtualFile, std::less<>> file_map;
    for (const auto& entry : base->GetFiles()) {
        file_map.insert_or_assign(entry->GetName(), entry);
    }
    for (const auto& entry : overlay->GetFiles()) {
        file_map.insert_or_assign(entry->GetName(), entry);
    }

    std::map<std::string, VirtualDir, std::less<>> dir_map;
    for (const auto& entry : base->GetSubdirectories()) {
        dir_map.insert_or_assign(entry->GetName(), entry);
    }
    for (const auto& entry : overlay->GetSubdirectories()) {
        const auto it = dir_map.find(entry->GetName());
        if (it != dir_map.end()) {
            dir_map.insert_or_assign(entry->GetName(), MergeShadowDirs(it->second, entry));
        } else {
            dir_map.insert_or_assign(entry->GetName(), entry);
        }
    }

    std::vector<VirtualFile> merged_files;
    merged_files.reserve(file_map.size());
    for (const auto& [_, entry] : file_map) {
        merged_files.push_back(entry);
    }
    std::vector<VirtualDir> merged_dirs;
    merged_dirs.reserve(dir_map.size());
    for (const auto& [_, entry] : dir_map) {
        merged_dirs.push_back(entry);
    }
    return std::make_shared<VectorVfsDirectory>(std::move(merged_files), std::move(merged_dirs),
                                                base->GetName());
}

std::vector<u8> NupContainer::ReadExtentRaw(const FileNode& node) const {
    return file->ReadBytes(static_cast<std::size_t>(node.extent_size),
                           static_cast<std::size_t>(node.extent_offset));
}

Loader::ResultStatus NupContainer::VerifyIntegrity(
    std::function<bool(std::size_t, std::size_t)> progress_callback) const {
    const std::size_t total = files.size();
    for (std::size_t i = 0; i < total; ++i) {
        const FileNode& node = files[i];
        std::vector<u8> content;
        if (node.size == 0) {
            content = ReadExtentRaw(node);
        } else if (node.codec == CodecRaw) {
            content = ReadExtentRaw(node);
        } else if (node.codec == CodecChunked) {
            NupChunkedVfsFile view(file, node.extent_offset, node.extent_size, node.size,
                                   node.name, cache);
            content = view.ReadAllBytes();
        } else {
            NupVfsFile view(file, node.extent_offset, node.extent_size, node.size, node.name,
                            cache, i);
            content = view.ReadAllBytes();
        }
        if (content.size() != node.size) {
            LOG_ERROR(Loader, "NUP integrity check failed for {}: short read", node.name);
            return Loader::ResultStatus::ErrorIntegrityVerificationFailed;
        }
        std::array<u8, 0x20> hash{};
        if (!Sha256(content.data(), content.size(), hash) || hash != node.sha256) {
            LOG_ERROR(Loader, "NUP integrity check failed for {}: SHA-256 mismatch", node.name);
            return Loader::ResultStatus::ErrorIntegrityVerificationFailed;
        }
        if (progress_callback && !progress_callback(i + 1, total)) {
            return Loader::ResultStatus::ErrorIntegrityVerificationFailed;
        }
    }
    return Loader::ResultStatus::Success;
}

} // namespace FileSys

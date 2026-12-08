# NUP codec 3: zstd in 64 KiB blocks

Status: accepted, 2026-12-08.

## Context

Codec 1 stores one zstd frame per file, so the reader decompresses a whole member on its first read (up to hundreds of MB, cached or spilled). Scattered reads on compressed members were 10-15x slower than raw ones (container-format evaluation, Item 261).

## Decision

- Codec 3 (`zstd-chunked`, reserved in SPEC section 4.1) extent: `ceil(size/64 KiB)` little-endian u32 entries, then the blocks back to back. Entry bit 31 set = block stored raw, low 31 bits = stored size. Every block but the last holds exactly 64 KiB of the file. `codec_flags` stays 0.
- Each block is an independent zstd frame; a read decodes only the blocks it covers (full blocks straight into the caller's buffer, partial ones through an 8-block LRU per open file).
- The writer (`PackOptions::chunked`, `eden-cli --pack-nup --nup-chunked`) falls back to codec 0 when the extent would not be smaller than the file, and then ignores `raw_threshold` because chunked members never spill.
- Existing NUPs stay valid; a codec 1 NUP is converted with `--extract-nup` followed by `--pack-nup --nup-chunked`.

## Consequences

Size is about 0.2 % above codec 1 at 64 KiB blocks; older Orchid versions reject codec 3 archives as unknown codec.

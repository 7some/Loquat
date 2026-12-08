# 0049. NUP codec 3: zstd in 64 KiB blocks

Status: accepted, 2026-12-08.

## Context

Codec 1 stores one zstd frame per file, so the reader decompresses a whole member on its first read (up to hundreds of MB, cached or spilled). Scattered reads on compressed members were 10-15x slower than raw ones (container-format evaluation, Item 261).

## Decision

- Codec 3 (`zstd-chunked`, reserved in SPEC section 4.1) extent: `ceil(size/64 KiB)` little-endian u32 entries, then the blocks back to back. Entry bit 31 set = block stored raw, low 31 bits = stored size. Every block but the last holds exactly 64 KiB of the file. `codec_flags` stays 0.
- Each block is an independent zstd frame. A read decodes only the blocks it covers: full blocks straight into the caller's buffer, partial ones through the container's shared decompression LRU (key = extent offset and block). One DCtx per open file.
- The reader validates the table before use: block count computed without overflow and below `extent_size / 4`, every entry non-zero and at most `ZSTD_compressBound(64 KiB)`, raw entries exactly the block length, entries summing to `extent_size`. A bad table makes every read of that member return 0.
- The writer (`PackOptions::chunked`, `eden-cli --nup-chunked`) writes codec 3 only for members above `chunk_min_size` (default 64 KiB; a one-block member gains nothing from a table; 64 KiB to 1 MiB made no measurable difference on Wonder, 4 MiB was 2.7x slower). Smaller members keep codec 1. A member falls back to codec 0 unless codec 3 saves at least 1/32 of its size, and gives up early when the first 64 blocks save less than that.
- `eden-cli --chunk-nup <in> <out>` rewrites an existing NUP: same TOC, metadata and order, members at or below `chunk_min_size` copied unchanged, the rest re-encoded, then `VerifyIntegrity` on the result before it replaces the `.part`.
- Existing NUPs stay valid; a NUP may mix codecs 0, 1 and 3.

## Consequences

Size grows because every 64 KiB block compresses without the context of the previous ones: +0.1 % (Drag x Drive, Wonder), +0.4 % (Donkey Kong Bananza), about +2 % (KirbySwitch2). Larger blocks would shrink that and slow small reads. Older Orchid versions reject codec 3 archives as unknown codec.

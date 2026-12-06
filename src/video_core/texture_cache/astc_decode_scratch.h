// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <algorithm>
#include <bit>

#include "common/alignment.h"
#include "common/common_types.h"

namespace VideoCommon {

constexpr u64 MaxAstcDecodeBatchBytes = u64{64} << 20;
constexpr u64 MaxPendingAstcDecodeBytes = u64{512} << 20;

[[nodiscard]] constexpr u32 AstcDecodeSizeClass(u32 size) {
    return size <= 512 ? std::bit_ceil((std::max)(size, 4U)) : Common::AlignUp(size, 512U);
}

[[nodiscard]] constexpr u32 AstcDecodeLevels(u32 decode_width, u32 decode_height, u32 levels) {
    return (std::max)(levels,
                      static_cast<u32>(std::bit_width((std::max)(decode_width, decode_height))));
}

[[nodiscard]] constexpr u64 AstcDecodeLayerBytes(u32 width, u32 height, u32 levels) {
    u64 bytes{};
    for (u32 level = 0; level < levels; ++level) {
        bytes += u64{(std::max)(width >> level, 1U)} * (std::max)(height >> level, 1U) * 4;
    }
    return bytes;
}

[[nodiscard]] constexpr u32 AstcDecodeBatchLayers(u64 layer_bytes, u32 layers) {
    if (layers == 0) {
        return 0;
    }
    return static_cast<u32>((std::clamp<u64>)(
        MaxAstcDecodeBatchBytes / (std::max)(layer_bytes, u64{1}), 1, layers));
}

[[nodiscard]] constexpr bool AstcDecodeNeedsWait(u64 pending_bytes, u64 next_bytes) {
    const u64 limit = (std::max)(MaxPendingAstcDecodeBytes, next_bytes);
    return pending_bytes > limit - next_bytes;
}

}

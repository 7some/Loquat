// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <utility>

#include "common/common_types.h"
#include "video_core/texture_cache/astc_decode_scratch.h"

namespace VideoCommon {

constexpr u64 MaxFreeAstcTranscodeBytes = u64{64} << 20;

template <typename SchedulerType, typename PendingQueue, typename FreeList>
void ReapFinishedTranscodes(SchedulerType& scheduler, PendingQueue& pending_transcodes,
                            FreeList& free_transcodes, u64 max_free_bytes) {
    const auto decode_bytes = [](const auto& t) {
        return AstcDecodeLayerBytes(t.width, t.height, t.levels) * t.layers;
    };
    u64 free_bytes{};
    for (const auto& t : free_transcodes) {
        free_bytes += decode_bytes(t);
    }
    bool refreshed = false;
    while (!pending_transcodes.empty()) {
        if (!scheduler.IsFree(pending_transcodes.front().tick)) {
            if (refreshed) {
                break;
            }
            scheduler.GetMasterSemaphore().Refresh();
            refreshed = true;
            if (!scheduler.IsFree(pending_transcodes.front().tick)) {
                break;
            }
        }
        auto& done = pending_transcodes.front();
        const u64 bytes = decode_bytes(done);
        if (free_bytes + bytes <= max_free_bytes) {
            done.unused_frames = 0;
            free_bytes += bytes;
            free_transcodes.push_back(std::move(done));
        }
        pending_transcodes.pop_front();
    }
}

}

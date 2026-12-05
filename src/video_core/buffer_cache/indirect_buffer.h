// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <optional>

#include "video_core/buffer_cache/buffer_cache_base.h"

namespace VideoCommon {
inline constexpr u32 INDIRECT_ARG_BYTES = sizeof(u32) * 3;

template <class Memory>
std::optional<DAddr> IndirectArgumentAddress(Memory& gpu_memory, GPUVAddr address) {
    if (address % sizeof(u32) != 0) {
        return std::nullopt;
    }
    const auto runs = gpu_memory.GetSubmappedDeviceRange(address, INDIRECT_ARG_BYTES);
    if (runs.empty() || runs.front().second < INDIRECT_ARG_BYTES) {
        return std::nullopt;
    }
    return runs.front().first;
}

template <class P>
std::optional<std::pair<typename P::Buffer*, u32>> ObtainIndirectBuffer(BufferCache<P>& cache,
                                                                      GPUVAddr address) {
    const auto device_address = IndirectArgumentAddress(*cache.GpuMemory(), address);
    if (!device_address) {
        return std::nullopt;
    }
    auto result = cache.ObtainCPUBuffer(*device_address, INDIRECT_ARG_BYTES,
                                        ObtainBufferSynchronize::FullSynchronize,
                                        ObtainBufferOperation::DoNothing);
    const u32 offset = result.second;
    if (offset % sizeof(u32) != 0 ||
        static_cast<u64>(offset) + INDIRECT_ARG_BYTES > result.first->SizeBytes()) {
        return std::nullopt;
    }
    return result;
}
}

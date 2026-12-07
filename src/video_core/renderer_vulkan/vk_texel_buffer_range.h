// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <algorithm>
#include <cstdint>

#include "video_core/vulkan_common/vulkan.h"
#include <vulkan/utility/vk_format_utils.h>

#include "video_core/surface.h"

namespace Vulkan {

[[nodiscard]] constexpr std::uint64_t ClampTexelBufferRange(
    std::uint64_t offset, std::uint64_t requested, std::uint64_t buffer_size,
    std::uint64_t alignment, std::uint32_t block_size, std::uint32_t texels_per_block,
    std::uint32_t max_elements) {
    if (offset >= buffer_size || alignment == 0 || offset % alignment != 0 ||
        block_size == 0 || texels_per_block == 0) {
        return 0;
    }
    const auto blocks = (std::min)({requested / block_size, (buffer_size - offset) / block_size,
                                    std::uint64_t{max_elements / texels_per_block}});
    return blocks * block_size;
}

inline constexpr std::uint64_t NullTexelBufferSize = 16;

enum class TexelBufferSource { Guest, NullDescriptor, Dummy, None };

struct TexelBufferRequest {
    bool unmapped;
    bool descriptor_buffer;
    bool null_descriptor;
    bool format_supported;
    std::uint64_t offset;
    std::uint64_t size;
    std::uint64_t buffer_size;
    std::uint64_t address;
    std::uint64_t dummy_address;
    std::uint64_t alignment;
    std::uint32_t block_size;
    std::uint32_t texels_per_block;
    std::uint32_t max_elements;
};

struct TexelBufferDescriptor {
    TexelBufferSource source;
    std::uint64_t offset;
    std::uint64_t range;
};

[[nodiscard]] constexpr TexelBufferDescriptor ChooseTexelBufferDescriptor(
    const TexelBufferRequest& request) {
    const auto legal_range = [&](std::uint64_t offset, std::uint64_t size,
                                 std::uint64_t buffer_size, std::uint64_t address) {
        if (request.descriptor_buffer &&
            (address == 0 || request.alignment == 0 || (address + offset) % request.alignment != 0)) {
            return std::uint64_t{0};
        }
        return ClampTexelBufferRange(offset, size, buffer_size,
                                     request.descriptor_buffer ? 1 : request.alignment,
                                     request.block_size, request.texels_per_block,
                                     request.max_elements);
    };
    if (!request.unmapped && request.format_supported) {
        if (const auto range = legal_range(request.offset, request.size, request.buffer_size,
                                           request.address)) {
            return {TexelBufferSource::Guest, request.offset, range};
        }
    }
    if (request.null_descriptor) {
        return {TexelBufferSource::NullDescriptor, 0, 0};
    }
    if (request.format_supported) {
        if (const auto range = legal_range(0, request.block_size, NullTexelBufferSize,
                                           request.dummy_address)) {
            return {TexelBufferSource::Dummy, 0, range};
        }
    }
    return {TexelBufferSource::None, 0, 0};
}

[[nodiscard]] constexpr VkFormatFeatureFlags TexelBufferFeatures(bool storage, bool atomic,
                                                                 bool inherited_usage) {
    VkFormatFeatureFlags features = 0;
    if (!storage || inherited_usage) {
        features |= VK_FORMAT_FEATURE_UNIFORM_TEXEL_BUFFER_BIT;
    }
    if (storage || inherited_usage) {
        features |= VK_FORMAT_FEATURE_STORAGE_TEXEL_BUFFER_BIT;
    }
    if (storage && atomic) {
        features |= VK_FORMAT_FEATURE_STORAGE_TEXEL_BUFFER_ATOMIC_BIT;
    }
    return features;
}

[[nodiscard]] constexpr VkBufferUsageFlags TexelBufferViewUsage(bool storage) {
    return storage ? VK_BUFFER_USAGE_STORAGE_TEXEL_BUFFER_BIT
                   : VK_BUFFER_USAGE_UNIFORM_TEXEL_BUFFER_BIT;
}

struct TexelBufferProbe {
    bool descriptor_buffer;

    [[nodiscard]] bool UsesDescriptorBuffer() const noexcept {
        return descriptor_buffer;
    }
    void AddTexelBuffer(VkBufferView) noexcept {}
    void AddTexelBuffer(VkBufferView, VkDeviceAddress, VkDeviceSize, VkDeviceSize,
                        VkFormat) noexcept {}
    void RejectTexelBuffer() noexcept {}
};

template <class Host, class Queue, class Buffer, class Use>
TexelBufferSource WriteTexelBufferDescriptor(const Host& host, Queue& queue, Buffer& buffer,
                                             Buffer& dummy, std::uint32_t offset,
                                             std::uint32_t size,
                                             VideoCore::Surface::PixelFormat format,
                                             const Use& use) {
    const bool descriptor_buffer = queue.UsesDescriptorBuffer();
    const bool inherited_usage = !descriptor_buffer && !host.NarrowsTexelBufferViewUsage();
    const VkBufferUsageFlags view_usage = TexelBufferViewUsage(use.storage);
    const auto request_for = [&](VkFormat host_format) {
        const std::uint32_t block_size = vkuFormatTexelBlockSize(host_format);
        return TexelBufferRequest{
            .unmapped = buffer.IsNull(),
            .descriptor_buffer = descriptor_buffer,
            .null_descriptor = host.HasNullDescriptor(),
            .format_supported = host.SupportsTexelBuffer(
                host_format, TexelBufferFeatures(use.storage, use.atomic, inherited_usage)),
            .offset = offset,
            .size = size,
            .buffer_size = buffer.SizeBytes(),
            .address = buffer.DeviceAddress(),
            .dummy_address = dummy.DeviceAddress(),
            .alignment = host.TexelBufferAlignment(block_size),
            .block_size = block_size,
            .texels_per_block = vkuFormatTexelsPerBlock(host_format),
            .max_elements = host.MaxTexelBufferElements(),
        };
    };
    const VkFormat guest_format = host.TexelBufferFormat(
        format == VideoCore::Surface::PixelFormat::Invalid ? use.replacement : format);
    const TexelBufferRequest guest = request_for(guest_format);
    TexelBufferDescriptor choice = ChooseTexelBufferDescriptor(guest);
    if (choice.source == TexelBufferSource::Guest) {
        if (descriptor_buffer) {
            queue.AddTexelBuffer(VK_NULL_HANDLE, guest.address, choice.offset, choice.range,
                                 guest_format);
            return TexelBufferSource::Guest;
        }
        if (const VkBufferView view =
                buffer.View(choice.offset, choice.range, guest_format, view_usage)) {
            queue.AddTexelBuffer(view);
            return TexelBufferSource::Guest;
        }
    }
    const VkFormat fallback_format = host.TexelBufferFormat(use.replacement);
    TexelBufferRequest fallback = request_for(fallback_format);
    fallback.unmapped = true;
    choice = ChooseTexelBufferDescriptor(fallback);
    switch (choice.source) {
    case TexelBufferSource::NullDescriptor:
        queue.AddTexelBuffer(VK_NULL_HANDLE, 0, 0, 0, VK_FORMAT_UNDEFINED);
        return TexelBufferSource::NullDescriptor;
    case TexelBufferSource::Dummy:
        if (descriptor_buffer) {
            queue.AddTexelBuffer(VK_NULL_HANDLE, fallback.dummy_address, 0, choice.range,
                                 fallback_format);
            return TexelBufferSource::Dummy;
        }
        if (const VkBufferView view = dummy.View(0, choice.range, fallback_format, view_usage)) {
            queue.AddTexelBuffer(view);
            return TexelBufferSource::Dummy;
        }
        break;
    case TexelBufferSource::Guest:
    case TexelBufferSource::None:
        break;
    }
    queue.RejectTexelBuffer();
    return TexelBufferSource::None;
}
}

// SPDX-FileCopyrightText: Copyright 2026 Orchid Project
// SPDX-License-Identifier: GPL-3.0-or-later

#ifdef HAS_RESHADE

#include <catch2/catch_test_macros.hpp>

#include "video_core/renderer_vulkan/present/post_process.h"

TEST_CASE("Post-processing uniform buffers request uniform buffer usage and minimum size",
          "[video_core][post_process_uniform_usage]") {
    const VkBufferCreateInfo minimal = Vulkan::PostProcessUniformBufferCreateInfo(0);
    CHECK(minimal.sType == VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO);
    CHECK(minimal.size == 4);
    CHECK((minimal.usage & VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT) != 0);
    CHECK(minimal.sharingMode == VK_SHARING_MODE_EXCLUSIVE);

    const VkBufferCreateInfo sized = Vulkan::PostProcessUniformBufferCreateInfo(128);
    CHECK(sized.size == 128);
    CHECK((sized.usage & VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT) != 0);
}

#endif

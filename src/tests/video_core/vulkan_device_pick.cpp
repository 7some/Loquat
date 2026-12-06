// SPDX-FileCopyrightText: Copyright 2026 Orchid Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <array>
#include <cstring>
#include <string>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "video_core/vulkan_common/vulkan_device.h"

namespace {

constexpr u64 GiB = u64{1} << 30;

struct FakePhysicalDevice {
    std::string name;
    VkPhysicalDeviceType type{};
    std::vector<VkMemoryHeap> heaps;
};

std::vector<FakePhysicalDevice> g_fake_devices;

const FakePhysicalDevice& DeviceFor(VkPhysicalDevice handle) {
    const auto index = static_cast<size_t>(reinterpret_cast<uintptr_t>(handle) - 0x100);
    return g_fake_devices.at(index);
}

VKAPI_ATTR void VKAPI_CALL FakeGetProperties(VkPhysicalDevice device,
                                             VkPhysicalDeviceProperties* properties) {
    *properties = {};
    const auto& fake = DeviceFor(device);
    std::strncpy(properties->deviceName, fake.name.c_str(), sizeof(properties->deviceName) - 1);
    properties->deviceType = fake.type;
}

VKAPI_ATTR void VKAPI_CALL FakeGetMemoryProperties2(VkPhysicalDevice device,
                                                    VkPhysicalDeviceMemoryProperties2* properties) {
    properties->memoryProperties = {};
    const auto& fake = DeviceFor(device);
    properties->memoryProperties.memoryHeapCount = static_cast<u32>(fake.heaps.size());
    for (size_t i = 0; i < fake.heaps.size(); ++i) {
        properties->memoryProperties.memoryHeaps[i] = fake.heaps[i];
    }
}

}

TEST_CASE("Vulkan device pick prefers discrete GPU with most VRAM on default settings",
          "[video_core][vulkan_device_pick]") {
    const std::array devices{
        Vulkan::PhysicalDeviceSummary{"AMD Radeon Graphics (RADV RENOIR)",
                                      VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU, 2 * GiB},
        Vulkan::PhysicalDeviceSummary{"Intel Arc B580", VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU,
                                      12 * GiB},
    };
    const auto pick = Vulkan::PickPhysicalDevice(devices, 0, {});
    CHECK(pick.index == 1);
    CHECK(pick.reason.find("discrete") != std::string_view::npos);

    const std::array two_discrete{
        Vulkan::PhysicalDeviceSummary{"Card A", VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU, 8 * GiB},
        Vulkan::PhysicalDeviceSummary{"Card B", VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU, 16 * GiB},
        Vulkan::PhysicalDeviceSummary{"Card C", VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU, 16 * GiB},
    };
    CHECK(Vulkan::PickPhysicalDevice(two_discrete, 0, {}).index == 1);

    const std::array tier_order{
        Vulkan::PhysicalDeviceSummary{"llvmpipe", VK_PHYSICAL_DEVICE_TYPE_CPU, 32 * GiB},
        Vulkan::PhysicalDeviceSummary{"Virtio-GPU", VK_PHYSICAL_DEVICE_TYPE_VIRTUAL_GPU, 4 * GiB},
        Vulkan::PhysicalDeviceSummary{"iGPU", VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU, 2 * GiB},
    };
    CHECK(Vulkan::PickPhysicalDevice(tier_order, 0, {}).index == 2);

    const std::array virtual_over_cpu{
        Vulkan::PhysicalDeviceSummary{"llvmpipe", VK_PHYSICAL_DEVICE_TYPE_CPU, 32 * GiB},
        Vulkan::PhysicalDeviceSummary{"Virtio-GPU", VK_PHYSICAL_DEVICE_TYPE_VIRTUAL_GPU, 1 * GiB},
    };
    CHECK(Vulkan::PickPhysicalDevice(virtual_over_cpu, 0, {}).index == 1);

    CHECK(Vulkan::PickPhysicalDevice({}, 0, {}).index == 0);
}

TEST_CASE("Vulkan device pick follows saved name across device order changes",
          "[video_core][vulkan_device_pick]") {
    const std::array devices{
        Vulkan::PhysicalDeviceSummary{"AMD Radeon RX 9070 XT",
                                      VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU, 16 * GiB},
        Vulkan::PhysicalDeviceSummary{"AMD Radeon Graphics",
                                      VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU, 2 * GiB},
        Vulkan::PhysicalDeviceSummary{"AMD Radeon RX 9070 XT",
                                      VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU, 16 * GiB},
    };

    const auto exact = Vulkan::PickPhysicalDevice(devices, 2, "AMD Radeon RX 9070 XT");
    CHECK(exact.index == 2);
    CHECK(exact.reason == "the saved choice");

    const auto moved = Vulkan::PickPhysicalDevice(devices, 0, "AMD Radeon Graphics");
    CHECK(moved.index == 1);
    CHECK(moved.reason.find("found by name") != std::string_view::npos);

    CHECK(Vulkan::PickPhysicalDevice(devices, 99, "AMD Radeon Graphics").index == 1);

    const auto gone = Vulkan::PickPhysicalDevice(devices, 1, "Removed Card");
    CHECK(gone.index == 0);
    CHECK(gone.reason.find("not in this PC") != std::string_view::npos);
}

TEST_CASE("Vulkan device pick honours legacy index unless it lands on a software renderer",
          "[video_core][vulkan_device_pick]") {
    const std::array real_gpus{
        Vulkan::PhysicalDeviceSummary{"AMD Radeon RX 9070 XT",
                                      VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU, 16 * GiB},
        Vulkan::PhysicalDeviceSummary{"AMD Radeon Graphics",
                                      VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU, 2 * GiB},
    };
    const auto legacy = Vulkan::PickPhysicalDevice(real_gpus, 1, {});
    CHECK(legacy.index == 1);
    CHECK(legacy.reason.find("before names") != std::string_view::npos);

    const auto past = Vulkan::PickPhysicalDevice(real_gpus, 5, {});
    CHECK(past.index == 0);
    CHECK(past.reason.find("past the device list") != std::string_view::npos);

    const std::array with_cpu{
        Vulkan::PhysicalDeviceSummary{"AMD Radeon RX 9070 XT",
                                      VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU, 16 * GiB},
        Vulkan::PhysicalDeviceSummary{"llvmpipe", VK_PHYSICAL_DEVICE_TYPE_CPU, 32 * GiB},
    };
    const auto software = Vulkan::PickPhysicalDevice(with_cpu, 1, {});
    CHECK(software.index == 0);
    CHECK(software.reason.find("software renderer") != std::string_view::npos);
    CHECK(Vulkan::PickPhysicalDevice(with_cpu, 1, "llvmpipe").index == 1);

    const std::array cpu_first{
        Vulkan::PhysicalDeviceSummary{"llvmpipe", VK_PHYSICAL_DEVICE_TYPE_CPU, 32 * GiB},
        Vulkan::PhysicalDeviceSummary{"AMD Radeon RX 9070 XT",
                                      VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU, 16 * GiB},
    };
    const auto default_over_cpu = Vulkan::PickPhysicalDevice(cpu_first, 0, {});
    CHECK(default_over_cpu.index == 1);
    CHECK(default_over_cpu.reason.find("discrete") != std::string_view::npos);
}

TEST_CASE("SummarizePhysicalDevices reads device type and largest device-local heap",
          "[video_core][vulkan_device_pick]") {
    g_fake_devices = {
        {"Renoir iGPU",
         VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU,
         {{16 * GiB, 0},
          {32 * GiB, VK_MEMORY_HEAP_MULTI_INSTANCE_BIT},
          {512ULL << 20, VK_MEMORY_HEAP_DEVICE_LOCAL_BIT},
          {2 * GiB, VK_MEMORY_HEAP_DEVICE_LOCAL_BIT}}},
        {"Arc B580",
         VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU,
         {{24 * GiB, 0},
          {12 * GiB, VK_MEMORY_HEAP_DEVICE_LOCAL_BIT},
          {4 * GiB, VK_MEMORY_HEAP_DEVICE_LOCAL_BIT}}},
    };
    Vulkan::vk::InstanceDispatch dld{};
    dld.vkGetPhysicalDeviceProperties = FakeGetProperties;
    dld.vkGetPhysicalDeviceMemoryProperties2 = FakeGetMemoryProperties2;
    const std::array handles{
        reinterpret_cast<VkPhysicalDevice>(uintptr_t{0x100}),
        reinterpret_cast<VkPhysicalDevice>(uintptr_t{0x101}),
    };

    const auto summaries = Vulkan::SummarizePhysicalDevices(dld, handles);
    REQUIRE(summaries.size() == 2);
    CHECK(summaries[0].name == "Renoir iGPU");
    CHECK(summaries[0].type == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU);
    CHECK(summaries[0].local_memory == 2 * GiB);
    CHECK(summaries[1].name == "Arc B580");
    CHECK(summaries[1].type == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU);
    CHECK(summaries[1].local_memory == 12 * GiB);
    CHECK(Vulkan::PickPhysicalDevice(summaries, 0, {}).index == 1);
}

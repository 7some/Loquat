// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <array>
#include <barrier>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <future>
#include <iterator>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <vector>
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include "common/fs/path_util.h"
#include "common/logging.h"
#include "common/scope_exit.h"
#include "core/core.h"
#include "core/device_memory.h"
#include "core/hle/kernel/k_page_table.h"
#include "core/hle/kernel/k_process.h"
#include "core/memory.h"
#include "tests/core/system_test_context.h"
#include "shader_recompiler/exception.h"
#include "video_core/buffer_cache/buffer_cache.h"
#include "video_core/buffer_cache/indirect_buffer.h"
#include "video_core/buffer_cache/memory_tracker_base.h"
#include "video_core/compute_binding_diagnostic.h"
#include "video_core/control/channel_state.h"
#include "video_core/engines/kepler_compute.h"
#include "video_core/engines/maxwell_3d.h"
#include "video_core/gpu.h"
#include "video_core/host1x/gpu_device_memory_manager.h"
#include "video_core/memory_manager.h"
#include "video_core/nx2.h"
#include "video_core/renderer_null/null_rasterizer.h"
#include "video_core/renderer_vulkan/vk_descriptor_buffer.h"
#include "video_core/renderer_vulkan/vk_update_descriptor.h"

#include "tests/video_core/buffer_cache_fixture.h"

TEST_CASE("BufferCache: storage bindings follow device remaps and guest descriptor writes",
          "[video_core][buffer_cache][storage_binding]") {
    const bool old_multi_core = Settings::values.use_multi_core.GetValue();
    SCOPE_EXIT { Settings::values.use_multi_core.SetValue(old_multi_core); };
    Settings::values.use_multi_core.SetValue(false);
    Core::System system;
    system.Initialize();
    Kernel::KProcess process(system.Kernel());
    SCOPE_EXIT { system.Kernel().UnregisterKernelObject(&process); };
    auto& cpu = process.GetMemory();
    auto& table = process.GetPageTable().GetImpl();
    table.Resize(32, 12);
    cpu.SetCurrentPageTable(process);
    constexpr u64 phys = 0x80000, guest = 0x200000, device = 0x100000;
    constexpr u64 extent = 0x60000;
    system.DeviceMemory().buffer.ClearBackingRegion(phys, extent, 0);
    cpu.MapMemoryRegion(table, Common::ProcessAddress{guest}, extent,
                        Common::PhysicalAddress{Core::DramMemoryMap::Base + phys},
                        Common::MemoryPermission::ReadWrite, false);
    Tegra::MaxwellDeviceMemoryManager manager(system.DeviceMemory());
    manager.Map(device, guest, extent, manager.RegisterProcess(&cpu));
    Tegra::GPU gpu(system, false, false);
    BindingRasterizer rasterizer(gpu);
    Tegra::MemoryManager address_space(system, manager);
    address_space.BindRasterizer(&rasterizer);
    FixtureRuntime runtime;
    auto cache = std::make_unique<NativeFixtureCache>(manager, runtime);
    cache->SetAddressSpace(address_space);

    const bool big_pages = GENERATE(false, true);
    CAPTURE(big_pages);
    const u32 page = big_pages ? 0x10000 : 0x1000;
    constexpr GPUVAddr descriptor = 0x300000, target = 0x400000;
    constexpr DAddr new_device = device + 0x30000;
    address_space.Map(descriptor, device + 0x50000, page, Tegra::PTEKind::PITCH, big_pages);
    address_space.Map(target, device, 2 * page, Tegra::PTEKind::PITCH, big_pages);
    address_space.Write<u64>(descriptor, target);
    address_space.Write<u64>(descriptor + 8, 128);
    const auto dlss = [&] { return cache->StorageBufferBinding(descriptor, 0, true, true, true); };
    const auto native = [&] { return cache->StorageBufferBinding(descriptor, 0, true, true, false); };
    const auto graphics = [&] { return cache->StorageBufferBinding(descriptor, 0, true); };
    CHECK(graphics().size == 128);
    address_space.Write<u64>(descriptor + 8, 512);
    CHECK(graphics().size == 512);
    CHECK(native().size == 512);
    CHECK(native().physical_size == 512);
    const auto initial = dlss();
    REQUIRE(initial.device_addr == device);
    REQUIRE(initial.size == 2 * page);
    REQUIRE(initial.physical_size == 2 * page);

    // The callback runs after the first page points at its new backing, before Map returns.
    // The same bare pointer now spans two adjacent GPU pages at disjoint device addresses.
    const auto initial_generation = address_space.StableMappingGeneration();
    REQUIRE(initial_generation.has_value());
    std::optional<VideoCommon::Binding> during_remap;
    rasterizer.on_mapping_change = [&] {
        CHECK_FALSE(address_space.StableMappingGeneration().has_value());
        during_remap = dlss();
    };
    address_space.Map(target, new_device, page, Tegra::PTEKind::PITCH, big_pages);
    const auto next_generation = address_space.StableMappingGeneration();
    REQUIRE(next_generation.has_value());
    CHECK(*next_generation != *initial_generation);
    REQUIRE(during_remap.has_value());
    CHECK(during_remap->device_addr == new_device);
    CHECK(during_remap->size == 2 * page);
    CHECK(during_remap->physical_size == page);
    const auto after = dlss();
    CHECK(after.device_addr == new_device);
    CHECK(after.size == 2 * page);
    CHECK(after.physical_size == page);
    address_space.Write<u64>(descriptor + 8, 2 * page);
    CHECK(native().size == 2 * page);
    CHECK(native().physical_size == page);

    VideoCommon::ComputeBindingDiagnostic::Record diag_rec;
    {
        VideoCommon::ComputeBindingDiagnostic::Scope diag_scope{diag_rec};
        CHECK(cache->StorageBufferBinding(descriptor, 0, true, true, false, true).size ==
              2 * page);
    }
    CHECK(diag_rec.layout_size == 2 * page);
    CHECK(diag_rec.selected_size == 2 * page);

    const auto native_ro = [&] {
        return cache->StorageBufferBinding(descriptor, 0, false, true, false);
    };
    address_space.Write<u64>(descriptor + 8, 512);
    CHECK(native_ro().size == 512);
    CHECK(cache->StorageBufferBinding(descriptor, 0, false).size == 0x1000U);
    address_space.Write<u64>(descriptor + 8, 2 * page);

    // Unmap writes entries before kinds: the callback sees an unmapped page with the old extent.
    std::optional<VideoCommon::Binding> unmapped_dlss, unmapped_native;
    rasterizer.on_mapping_change = [&] {
        CHECK_FALSE(address_space.StableMappingGeneration().has_value());
        unmapped_dlss = dlss();
        unmapped_native = native();
    };
    address_space.Unmap(target + page, page);
    REQUIRE(unmapped_dlss.has_value());
    CHECK(unmapped_dlss->size == page);
    CHECK(unmapped_dlss->physical_size == page);
    REQUIRE(unmapped_native.has_value());
    CHECK(unmapped_native->size == page);
    CHECK(unmapped_native->physical_size == page);
    rasterizer.on_mapping_change = nullptr;
    CHECK(dlss().size == page);
    CHECK(dlss().physical_size == page);
    CHECK(native().size == page);
    CHECK(native().physical_size == page);

    constexpr GPUVAddr big_descriptor = 0x700000, big_target = 0x800000;
    constexpr u64 big_extent = 256 * 1024 * 1024, big_limit = 128 * 1024 * 1024;
    address_space.Map(big_descriptor, device + 0x58000, page, Tegra::PTEKind::PITCH, big_pages);
    address_space.Map(big_target, device + 0x80000, big_extent, Tegra::PTEKind::PITCH, big_pages);
    address_space.Write<u64>(big_descriptor, big_target);
    address_space.Write<u64>(big_descriptor + 8, big_extent);
    runtime.storage_buffer_range = big_limit;
    CHECK_THROWS_AS(cache->StorageBufferBinding(big_descriptor, 0, true, true, false),
                    Shader::RuntimeError);
    address_space.Write<u64>(big_descriptor + 8, big_limit);
    const auto big_binding = cache->StorageBufferBinding(big_descriptor, 0, true, true, false);
    CHECK(big_binding.size == big_limit);
    CHECK(big_binding.physical_size == big_limit);
    CHECK(cache->StorageBufferBinding(big_descriptor, 0, true).size == big_limit);
    address_space.Write<u64>(big_descriptor + 8, big_extent);
    const auto gfx_big = cache->StorageBufferBinding(big_descriptor, 0, true);
    CHECK(gfx_big.size == big_extent);
    CHECK(gfx_big.physical_size == 0);
    CHECK(cache->StorageBufferBinding(big_descriptor, 0, false).size == big_extent);
    address_space.Write<u64>(big_descriptor + 8, big_limit);

    constexpr GPUVAddr glasm_descriptor = 0xa00000, glasm_target = 0xb00000;
    constexpr u64 glasm_extent = 2ULL * 1024 * 1024 * 1024;
    constexpr u64 glasm_limit = std::numeric_limits<s32>::max();
    address_space.Map(glasm_descriptor, device + 0x59000, page, Tegra::PTEKind::PITCH, big_pages);
    address_space.Map(glasm_target, device + 0x200000, glasm_extent, Tegra::PTEKind::PITCH,
                      big_pages);
    address_space.Write<u64>(glasm_descriptor, glasm_target);
    address_space.Write<u64>(glasm_descriptor + 8, glasm_extent);
    runtime.storage_buffer_range = glasm_limit;
    CHECK_THROWS_AS(cache->StorageBufferBinding(glasm_descriptor, 0, true, true, false),
                    Shader::RuntimeError);
    address_space.Write<u64>(glasm_descriptor + 8, glasm_limit);
    CHECK(cache->StorageBufferBinding(glasm_descriptor, 0, true, true, false).size == glasm_limit);

    constexpr u64 mode_extent = 192 * 1024 * 1024;
    address_space.Write<u64>(big_descriptor + 8, mode_extent);
    runtime.storage_buffer_range = std::numeric_limits<u32>::max();
    CHECK(cache->StorageBufferBinding(big_descriptor, 0, true, true, false).size == mode_extent);
    runtime.storage_buffer_range = big_limit;
    CHECK_THROWS_AS(cache->StorageBufferBinding(big_descriptor, 0, true, true, false),
                    Shader::RuntimeError);
    runtime.storage_buffer_range = std::numeric_limits<u32>::max();
    CHECK(cache->StorageBufferBinding(big_descriptor, 0, true, true, false).size == mode_extent);

    constexpr u64 small_extent = 96 * 1024 * 1024;
    address_space.Write<u64>(big_descriptor + 8, small_extent);
    runtime.storage_buffer_range = big_limit;
    CHECK(cache->StorageBufferBinding(big_descriptor, 0, true, true, false).size == small_extent);
    runtime.storage_buffer_range = std::numeric_limits<u32>::max();
    CHECK(cache->StorageBufferBinding(big_descriptor, 0, true, true, false).size == small_extent);
    runtime.storage_buffer_range = big_limit;
}

TEST_CASE("KeplerCompute: DLSS dispatch chain ticks on the native launch path",
          "[video_core][buffer_cache][storage_binding]") {
    const bool old_multi_core = Settings::values.use_multi_core.GetValue();
    SCOPE_EXIT { Settings::values.use_multi_core.SetValue(old_multi_core); };
    Settings::values.use_multi_core.SetValue(false);
    Core::System system;
    system.Initialize();
    Kernel::KProcess process(system.Kernel());
    SCOPE_EXIT { system.Kernel().UnregisterKernelObject(&process); };
    auto& cpu = process.GetMemory();
    auto& table = process.GetPageTable().GetImpl();
    table.Resize(32, 12);
    cpu.SetCurrentPageTable(process);
    constexpr u64 phys = 0x80000, guest = 0x200000, device = 0x100000;
    constexpr u64 extent = 0x60000;
    system.DeviceMemory().buffer.ClearBackingRegion(phys, extent, 0);
    cpu.MapMemoryRegion(table, Common::ProcessAddress{guest}, extent,
                        Common::PhysicalAddress{Core::DramMemoryMap::Base + phys},
                        Common::MemoryPermission::ReadWrite, false);
    Tegra::MaxwellDeviceMemoryManager manager(system.DeviceMemory());
    manager.Map(device, guest, extent, manager.RegisterProcess(&cpu));
    Tegra::GPU gpu(system, false, false);
    BindingRasterizer rasterizer(gpu);
    Tegra::MemoryManager address_space(system, manager);
    address_space.BindRasterizer(&rasterizer);

    Tegra::MacroEngine macro{false};
    Tegra::Engines::KeplerCompute kepler(address_space);
    kepler.BindRasterizer(&rasterizer);
    kepler.SetNativeMacroMode(&macro, {});
    CHECK_FALSE(kepler.IsDlssDispatch());

    constexpr GPUVAddr qmd_address = 0x500000;
    address_space.Map(qmd_address, device + 0x40000, 0x1000, Tegra::PTEKind::PITCH, false);
    Tegra::NativeQmdScheduler::Descriptor qmd{};
    qmd[12] = 1;
    qmd[13] = 1;
    qmd[14] = 1;
    qmd[18] = (1U << 16) | 0x30;
    qmd[19] = (1U << 16) | 1;
    kepler.CallMethod(system, 0xad, u32(qmd_address >> 8), true);
    const auto launch = [&] {
        address_space.WriteBlockUnsafe(qmd_address, qmd.data(), sizeof(qmd));
        kepler.CallMethod(system, 0xb0, 3, true);
    };

    SECTION("the first dispatch after the output pass ends the chain") {
        rasterizer.on_dispatch = [&] { kepler.NoteComputeProgram(0x4cbf6eff32525aecULL); };
        launch();
        CHECK(kepler.IsDlssDispatch());
        rasterizer.on_dispatch = [&] { kepler.NoteComputeProgram(0x14b4222bbe23abeeULL); };
        launch();
        CHECK(kepler.IsDlssDispatch());
        rasterizer.on_dispatch = nullptr;
        launch();
        CHECK_FALSE(kepler.IsDlssDispatch());
    }

    SECTION("launches whose shader is rejected still count toward the bound") {
        rasterizer.on_dispatch = [&] { kepler.NoteComputeProgram(0x4cbf6eff32525aecULL); };
        launch();
        REQUIRE(kepler.IsDlssDispatch());
        rasterizer.on_dispatch = [] { throw Shader::RuntimeError{"rejected"}; };
        for (u32 i = 0; i < 64; ++i) {
            launch();
        }
        CHECK(kepler.IsDlssDispatch());
        launch();
        CHECK_FALSE(kepler.IsDlssDispatch());
    }

    SECTION("an oversized native binding rejects the launch before any enqueue") {
        FixtureRuntime runtime;
        runtime.storage_buffer_range = 128 * 1024 * 1024;
        auto cache = std::make_unique<NativeFixtureCache>(manager, runtime);
        cache->SetAddressSpace(address_space);
        constexpr GPUVAddr big_descriptor = 0x700000, big_target = 0x800000;
        address_space.Map(big_descriptor, device + 0x58000, 0x1000, Tegra::PTEKind::PITCH, false);
        address_space.Map(big_target, device + 0x80000, 256 * 1024 * 1024, Tegra::PTEKind::PITCH,
                          false);
        address_space.Write<u64>(big_descriptor, big_target);
        address_space.Write<u64>(big_descriptor + 8, 256 * 1024 * 1024);
        bool rejected = false, enqueued = false;
        rasterizer.on_dispatch = [&] {
            try {
                const auto binding =
                    cache->StorageBufferBinding(big_descriptor, 0, true, true, false);
                enqueued = binding.buffer_id != VideoCommon::NULL_BUFFER_ID;
            } catch (const Shader::RuntimeError&) {
                rejected = true;
            }
        };
        launch();
        CHECK(rejected);
        CHECK_FALSE(enqueued);
    }

    SECTION("unrepresentable native buffer allocations reject before mutating the cache") {
        FixtureRuntime runtime;
        auto cache = std::make_unique<NativeFixtureCache>(manager, runtime);
        cache->SetKeplerCompute(&kepler);
        cache->EnableChannelState();
        constexpr u64 base = 0x80000000;
        auto& channel = cache->Channel();
        channel.enabled_compute_storage_buffers = 1;
        channel.compute_storage_buffers[0] = VideoCommon::Binding{
            .device_addr = base + 0x1000,
            .size = std::numeric_limits<u32>::max(),
            .native_compute = true,
        };
        CHECK_THROWS_AS(cache->UpdateComputeBuffers(), Shader::RuntimeError);
        FixtureBuffer* const small = cache->Obtain(base, 0x1000);
        REQUIRE(small);
        const u64 small_addr = small->CpuAddr();
        CHECK(cache->Obtain(base + 0x80000000, 0x80000000));
        CHECK(cache->Obtain(base + 0x100000000, 0x80000000));
        channel.compute_storage_buffers[0] = VideoCommon::Binding{
            .device_addr = base + 0xc0000000,
            .size = 0x80000000,
            .native_compute = true,
        };
        CHECK_THROWS_AS(cache->UpdateComputeBuffers(), Shader::RuntimeError);
        CHECK(cache->Obtain(base + 0x100, 0x100)->CpuAddr() == small_addr);
        CHECK(cache->Obtain(base + 0x80000100, 0x100));
        CHECK(cache->Obtain(base + 0x2000, 0x1000));
        const size_t copies_before = runtime.copied.size();
        CHECK(cache->Obtain(base + 0x8000, 0x10000));
        CHECK(runtime.copied.size() > copies_before);
    }

    SECTION("the native reject policy reaches host resolution through the compute binding") {
        FixtureRuntime runtime;
        auto cache = std::make_unique<NativeFixtureCache>(manager, runtime);
        cache->SetKeplerCompute(&kepler);
        cache->EnableChannelState();
        constexpr u64 base = 0x80000000;
        CHECK(cache->Obtain(base + 0x80000000, 0x80000000));
        CHECK(cache->Obtain(base + 0x100000000, 0x80000000));
        auto& channel = cache->Channel();
        channel.enabled_compute_storage_buffers = 1;
        channel.compute_storage_buffers[0] = VideoCommon::Binding{
            .device_addr = base + 0xc0000000,
            .size = 0x80000000,
            .native_compute = true,
        };
        CHECK_THROWS_AS(cache->UpdateComputeBuffers(), Shader::RuntimeError);
        CHECK(cache->Obtain(base + 0x80000000, 0x1000));
        channel.enabled_compute_storage_buffers = 1;
        channel.compute_storage_buffers[0] = VideoCommon::Binding{
            .device_addr = base + 0xc0000000,
            .size = 0x80000000,
        };
        CHECK_NOTHROW(cache->UpdateComputeBuffers());
        channel.compute_storage_buffers[0] = VideoCommon::Binding{
            .device_addr = base + 0x40000,
            .size = 0x1000,
        };
        CHECK_NOTHROW(cache->UpdateComputeBuffers());
        CHECK_FALSE(cache->Obtain(base + 0x40000, 0x100)->sparse);
    }

    SECTION("unrepresentable native buffer allocations stay silent for graphics callers") {
        FixtureRuntime runtime;
        auto cache = std::make_unique<NativeFixtureCache>(manager, runtime);
        cache->SetKeplerCompute(&kepler);
        cache->EnableChannelState();
        constexpr u64 base = 0x80000000;
        CHECK(cache->Obtain(base + 0x1000, std::numeric_limits<u32>::max()));
    }

    SECTION("a storage buffer behind a disabled const buffer warns once, not on every bind") {
        namespace fs = std::filesystem;
        const auto previous_log_dir = Common::FS::GetEdenPath(Common::FS::EdenPath::LogDir);
        SCOPE_EXIT {
            Common::FS::SetEdenPath(Common::FS::EdenPath::LogDir, previous_log_dir);
        };
        static const auto log_dir = [] {
            const auto logs = fs::temp_directory_path() / "orchid-buffer-cache-logs";
            fs::create_directories(logs);
            auto count = std::chrono::system_clock::now().time_since_epoch().count();
            while (!fs::create_directory(logs / std::to_string(count))) {
                ++count;
            }
            return logs / std::to_string(count);
        }();
        static const bool cleanup_registered = std::atexit([] {
            std::error_code ignored;
            fs::remove_all(log_dir, ignored);
        }) == 0;
        REQUIRE(cleanup_registered);
        Common::FS::SetEdenPath(Common::FS::EdenPath::LogDir, log_dir);
        Common::Log::Initialize();
        const auto occurrences = [](std::string_view needle) {
            Common::Log::Flush();
            std::ifstream file{Common::Log::GetLogFilePath(), std::ios::binary};
            const std::string text{std::istreambuf_iterator<char>{file}, {}};
            size_t count = 0;
            for (auto at = text.find(needle); at != std::string::npos;
                 at = text.find(needle, at + needle.size())) {
                ++count;
            }
            return count;
        };
        LOG_WARNING(HW_GPU, "buffer cache warning probe");
        REQUIRE(occurrences("buffer cache warning probe") >= 1);

        FixtureRuntime runtime;
        auto cache = std::make_unique<NativeFixtureCache>(manager, runtime);
        cache->SetKeplerCompute(&kepler);
        cache->EnableChannelState();
        kepler.launch_description.const_buffer_enable_mask.Assign(0);
        const auto before = occurrences("Skipped binding SSBO: cbuf index");
        for (int bind = 0; bind < 3; ++bind) {
            cache->BindComputeStorageBuffer(0, 0, 0x50, true);
        }
        CHECK(occurrences("Skipped binding SSBO: cbuf index") - before <= 1);
    }

    SECTION("the DLSS trace records each bound SSBO with its resolved range and raw word") {
        FixtureRuntime runtime;
        auto cache = std::make_unique<NativeFixtureCache>(manager, runtime);
        cache->SetKeplerCompute(&kepler);
        cache->SetAddressSpace(address_space);
        cache->EnableChannelState();
        kepler.DlssTrace().SetTestEnabled(true);
        constexpr GPUVAddr desc = 0x700000, target = 0x800000;
        address_space.Map(desc, device + 0x58000, 0x1000, Tegra::PTEKind::PITCH, false);
        address_space.Map(target, device + 0x80000, 0x8000, Tegra::PTEKind::PITCH, false);
        address_space.Write<u64>(desc, target);
        address_space.Write<u64>(desc + 8, 0x1234);
        qmd[20] = 1;
        qmd[32] = u32(desc);
        qmd[33] = (u32(desc >> 32) & 0xff) | (((0x1000 >> 4) & 0x1fff) << 19);
        const auto bind = [&] { cache->BindComputeStorageBuffer(0, 0, 0, true); };
        rasterizer.on_dispatch = [&] { kepler.NoteComputeProgram(0x4cbf6eff32525aecULL); };
        launch();
        rasterizer.on_dispatch = [&] {
            bind();
            kepler.NoteComputeProgram(0x14b4222bbe23abeeULL);
        };
        launch();
        rasterizer.on_dispatch = [&] {
            namespace diag = VideoCommon::ComputeBindingDiagnostic;
            diag::Record rec;
            rec.phase = diag::Phase::Dispatch;
            diag::Scope scope{rec};
            kepler.launch_description.const_buffer_enable_mask.Assign(0);
            cache->BindComputeStorageBuffer(0, 0, 0x50, true);
            kepler.launch_description.const_buffer_enable_mask.Assign(1);
            cache->BindComputeStorageBuffer(0, 0, 0x50, true);
        };
        launch();

        const auto& sequences = kepler.DlssTrace().Sequences();
        REQUIRE(sequences.size() == 1);
        const auto& entries = sequences.front().entries;
        REQUIRE(entries.size() == 3);
        REQUIRE(entries[1].ssbo_count == 1);
        const auto& record = entries[1].ssbos[0];
        CHECK(record.ssbo_index == 0);
        CHECK(record.declared_word == 0);
        REQUIRE(record.next_word.has_value());
        CHECK(*record.next_word == 0x1234);
        CHECK(record.chosen_size == 0x8000);
        CHECK(record.size_rule == StorageBufferSizeRule::BarePointer);
        CHECK(record.bound);
        CHECK(record.native_compute);
        CHECK(record.dlss_dispatch);
        CHECK(entries[2].Ordinary());
        CHECK(entries[2].outcome == Tegra::Engines::DlssDispatchTrace::Outcome::Keyless);
        REQUIRE(entries[2].ssbo_count == 1);
        CHECK(entries[2].ssbos[0].declared_word == 0);
        CHECK_FALSE(entries[2].ssbos[0].bound);
        CHECK_FALSE(entries[2].ssbos[0].dlss_dispatch);
    }

    SECTION("the trace reports a following word only when its guest pages are mapped") {
        FixtureRuntime runtime;
        auto cache = std::make_unique<NativeFixtureCache>(manager, runtime);
        cache->SetKeplerCompute(&kepler);
        cache->SetAddressSpace(address_space);
        cache->EnableChannelState();
        kepler.DlssTrace().SetTestEnabled(true);
        constexpr GPUVAddr desc = 0x700000, desc2 = 0x900000, target = 0x800000;
        address_space.Map(desc, device + 0x58000, 0x1000, Tegra::PTEKind::PITCH, false);
        address_space.Map(desc + 0x1000, device + 0x59000, 0x1000, Tegra::PTEKind::PITCH, false);
        address_space.Map(desc2, device + 0x5a000, 0x1000, Tegra::PTEKind::PITCH, false);
        address_space.Map(target, device + 0x41000, 0x8000, Tegra::PTEKind::PITCH, false);
        address_space.Write<u64>(desc + 0x50, target);
        address_space.Write<u64>(desc + 0x58, 0x1357);
        address_space.Write<u64>(desc + 0xfc0, target);
        address_space.Write<u64>(desc + 0xfc8, 0x2468);
        address_space.Write<u64>(desc + 0xff4, target);
        address_space.Write<u64>(desc + 0xffc, 0xabcd000000001234ULL);
        address_space.Write<u64>(desc2 + 0xff4, target);
        qmd[20] = 1;
        qmd[32] = u32(desc);
        qmd[33] = (u32(desc >> 32) & 0xff) | (((0x1000 >> 4) & 0x1fff) << 19);
        rasterizer.on_dispatch = [&] { kepler.NoteComputeProgram(0x4cbf6eff32525aecULL); };
        launch();
        rasterizer.on_dispatch = [&] {
            cache->BindComputeStorageBuffer(0, 0, 0xff4, true);
            kepler.NoteComputeProgram(0x14b4222bbe23abeeULL);
        };
        launch();
        rasterizer.on_dispatch = [&] {
            namespace diag = VideoCommon::ComputeBindingDiagnostic;
            cache->BindComputeStorageBuffer(0, 0, 0xfc0, true);
            cache->BindComputeStorageBuffer(0, 0, 0xfc0, true);
            diag::Record rec;
            rec.phase = diag::Phase::Dispatch;
            {
                diag::Scope scope{rec};
                kepler.launch_description.const_buffer_enable_mask.Assign(0);
                cache->BindComputeStorageBuffer(2, 0, 0x50, true);
                kepler.launch_description.const_buffer_enable_mask.Assign(1);
                cache->BindComputeStorageBuffer(2, 0, 0x50, true);
            }
            auto* const saved = diag::current;
            diag::current = nullptr;
            cache->BindComputeStorageBuffer(3, 0, 0x50, true);
            diag::current = saved;
            kepler.launch_description.const_buffer_config[0].address_low = u32(desc2);
            kepler.launch_description.const_buffer_config[0].address_high.Assign(u32(desc2 >> 32));
            cache->BindComputeStorageBuffer(1, 0, 0xff4, true);
        };
        launch();

        const auto& sequences = kepler.DlssTrace().Sequences();
        REQUIRE(sequences.size() == 1);
        const auto& entries = sequences.front().entries;
        REQUIRE(entries.size() == 3);
        REQUIRE(entries[1].ssbo_count == 1);
        const auto& crossing = entries[1].ssbos[0];
        CHECK(crossing.ssbo_index == 0);
        CHECK(crossing.cbuf_offset == 0xff4);
        CHECK(crossing.declared_word == 0);
        CHECK(crossing.dlss_dispatch);
        REQUIRE(crossing.next_word.has_value());
        CHECK(*crossing.next_word == 0xabcd000000001234ULL);
        REQUIRE(entries[2].ssbo_count == 5);
        CHECK(entries[2].ssbos[0].declared_word == 0x2468);
        CHECK(entries[2].ssbos[0].next_word == 0x2468U);
        CHECK(entries[2].ssbos[1].declared_word == 0x2468);
        CHECK(entries[2].ssbos[2].declared_word == 0);
        CHECK(entries[2].ssbos[2].cbuf_offset == 0x50);
        CHECK(entries[2].ssbos[3].declared_word == 0x1357);
        const auto& unmapped = entries[2].ssbos[4];
        CHECK(unmapped.ssbo_index == 1);
        CHECK_FALSE(unmapped.next_word.has_value());
        CHECK(runtime.range_queries == 10);
        Tegra::Engines::KeplerCompute untraced_kepler(address_space);
        untraced_kepler.launch_description.const_buffer_enable_mask.Assign(1);
        cache->SetKeplerCompute(&untraced_kepler);
        cache->BindComputeStorageBuffer(3, 0, 0x50, true);
    }

    SECTION("the trace keeps a cold and a warm sequence and marks each launch's outcome") {
        FixtureRuntime runtime;
        auto cache = std::make_unique<NativeFixtureCache>(manager, runtime);
        cache->SetKeplerCompute(&kepler);
        cache->SetAddressSpace(address_space);
        cache->EnableChannelState();
        kepler.DlssTrace().SetTestEnabled(true);
        using Trace = Tegra::Engines::DlssDispatchTrace;
        constexpr u64 prepass = Tegra::Engines::DlssDispatchChain::fortunes_weave_prepass_key;
        constexpr u64 output = Tegra::Engines::DlssDispatchChain::fortunes_weave_output_key;

        rasterizer.on_dispatch = [&] { kepler.NoteComputeProgram(prepass, false); };
        launch();
        rasterizer.on_dispatch = [&] { kepler.NoteComputeProgram(output, false); };
        launch();
        rasterizer.on_dispatch = [] {};
        launch();
        REQUIRE(kepler.DlssTrace().Sequences().size() == 1);
        const auto& cold = kepler.DlssTrace().Sequences().front();
        REQUIRE(cold.entries.size() == 3);
        CHECK(cold.entries[0].cache_warm == false);
        CHECK(cold.entries[0].outcome == Trace::Outcome::Succeeded);
        CHECK(cold.entries[2].outcome == Trace::Outcome::Keyless);
        CHECK_FALSE(kepler.DlssTrace().Emitted());
        CHECK_FALSE(kepler.DlssTraceCapturing());

        rasterizer.on_dispatch = [&] { kepler.NoteComputeProgram(prepass, true); };
        launch();
        CHECK(kepler.DlssTraceCapturing());
        rasterizer.on_dispatch = [&] { kepler.NoteComputeProgram(output, true); };
        launch();
        rasterizer.on_dispatch = [] { throw Shader::RuntimeError{"rejected"}; };
        launch();

        const auto& sequences = kepler.DlssTrace().Sequences();
        REQUIRE(sequences.size() == 2);
        CHECK(kepler.DlssTrace().Emitted());
        const auto& warm = sequences.back();
        REQUIRE(warm.entries.size() == 3);
        CHECK(warm.entries[0].cache_warm == true);
        CHECK(warm.entries[2].outcome == Trace::Outcome::Rejected);

        rasterizer.on_dispatch = [&] { kepler.NoteComputeProgram(prepass, false); };
        launch();
        rasterizer.on_dispatch = [&] { kepler.NoteComputeProgram(output, false); };
        launch();
        CHECK(kepler.DlssTrace().Sequences().size() == 2);
        CHECK(kepler.DlssTrace().Entries().empty());
    }

    SECTION("the trace records the actual host span of a multi-range binding") {
        FixtureRuntime runtime;
        auto cache = std::make_unique<NativeFixtureCache>(manager, runtime);
        cache->SetKeplerCompute(&kepler);
        cache->SetAddressSpace(address_space);
        cache->EnableChannelState();
        kepler.DlssTrace().SetTestEnabled(true);
        constexpr GPUVAddr desc = 0x700000, t1 = 0x810000;
        CHECK(cache->Obtain(device + 0x40000, 0x2000));
        address_space.Map(desc, device + 0x58000, 0x1000, Tegra::PTEKind::PITCH, false);
        address_space.Map(t1, device + 0x41000, 0x1000, Tegra::PTEKind::PITCH, false);
        address_space.Map(t1 + 0x1000, device + 0x50000, 0x1000, Tegra::PTEKind::PITCH, false);
        address_space.Write<u64>(desc, t1);
        address_space.Write<u64>(desc + 8, 0x2000);
        qmd[20] = 1;
        qmd[32] = u32(desc);
        qmd[33] = (u32(desc >> 32) & 0xff) | (((0x1000 >> 4) & 0x1fff) << 19);
        rasterizer.on_dispatch = [&] {
            kepler.NoteComputeProgram(
                Tegra::Engines::DlssDispatchChain::fortunes_weave_prepass_key, false);
        };
        launch();
        rasterizer.on_dispatch = [&] {
            kepler.NoteComputeProgram(
                Tegra::Engines::DlssDispatchChain::fortunes_weave_output_key, false);
        };
        launch();
        rasterizer.on_dispatch = [&] {
            cache->BindComputeStorageBuffer(0, 0, 0, true);
            cache->UpdateComputeBuffers();
            cache->BindHostComputeBuffers();
        };
        launch();

        const auto& sequences = kepler.DlssTrace().Sequences();
        REQUIRE(sequences.size() == 1);
        const auto& entries = sequences.front().entries;
        REQUIRE(entries.size() == 3);
        REQUIRE(entries[2].ssbo_count == 1);
        const auto& record = entries[2].ssbos[0];
        CHECK(record.ssbo_index == 0);
        CHECK(record.size_rule == StorageBufferSizeRule::Declared);
        CHECK(record.logical_range == 0x2000);
        CHECK(record.chosen_size == 0x1000);
        CHECK(record.bound);
        CHECK(record.host_path == 2);
        CHECK(record.host_segments == 2);
        CHECK(record.host_span == 0x2000);
        CHECK(record.host_offset == 0);
        CHECK(record.source_offset == 0x1000);
        REQUIRE(runtime.multi_range_binds.size() == 1);
        REQUIRE(runtime.multi_range_sources.size() == 2);
        CHECK(std::get<1>(runtime.multi_range_sources[0]) == 0x1000);
        CHECK(std::get<1>(runtime.multi_range_sources[1]) == 0);
    }

    SECTION("the trace reports the single span after an attempted multi-range bind falls back") {
        FixtureRuntime runtime;
        auto cache = std::make_unique<NativeFixtureCache>(manager, runtime);
        cache->SetKeplerCompute(&kepler);
        cache->SetAddressSpace(address_space);
        cache->EnableChannelState();
        kepler.DlssTrace().SetTestEnabled(true);
        runtime.multi_range_fail = true;
        constexpr GPUVAddr desc = 0x700000, t1 = 0x810000;
        address_space.Map(desc, device + 0x58000, 0x1000, Tegra::PTEKind::PITCH, false);
        address_space.Map(t1, device + 0x40000, 0x1000, Tegra::PTEKind::PITCH, false);
        address_space.Map(t1 + 0x1000, device + 0x50000, 0x1000, Tegra::PTEKind::PITCH, false);
        address_space.Write<u64>(desc, t1);
        address_space.Write<u64>(desc + 8, 0x2000);
        qmd[20] = 1;
        qmd[32] = u32(desc);
        qmd[33] = (u32(desc >> 32) & 0xff) | (((0x1000 >> 4) & 0x1fff) << 19);
        rasterizer.on_dispatch = [&] {
            kepler.NoteComputeProgram(
                Tegra::Engines::DlssDispatchChain::fortunes_weave_prepass_key, false);
        };
        launch();
        rasterizer.on_dispatch = [&] {
            kepler.NoteComputeProgram(
                Tegra::Engines::DlssDispatchChain::fortunes_weave_output_key, false);
        };
        launch();
        rasterizer.on_dispatch = [&] {
            cache->BindComputeStorageBuffer(0, 0, 0, true);
            cache->UpdateComputeBuffers();
            auto& channel = cache->Channel();
            channel.compute_storage_buffers[0].physical_size = 0;
            channel.compute_storage_buffers[0].buffer_id = VideoCommon::BufferId{};
            cache->BindHostComputeBuffers();
        };
        launch();

        const auto& sequences = kepler.DlssTrace().Sequences();
        REQUIRE(sequences.size() == 1);
        const auto& entries = sequences.front().entries;
        REQUIRE(entries.size() == 3);
        REQUIRE(entries[2].ssbo_count == 1);
        const auto& record = entries[2].ssbos[0];
        CHECK(record.bound);
        CHECK(record.host_path == 1);
        CHECK(record.host_segments == 1);
        CHECK(record.host_span == 0x2000);
        REQUIRE(runtime.multi_range_binds.size() == 1);
        REQUIRE(runtime.storage_binds.size() == 1);
        const auto& slot = cache->Channel().compute_storage_buffers[0];
        const auto& bound_buffer = cache->BoundBufferById(slot.buffer_id);
        CHECK_FALSE(bound_buffer.sparse);
        REQUIRE_FALSE(bound_buffer.marked.empty());
        CHECK(bound_buffer.marked.back() ==
              std::pair<u64, u64>{bound_buffer.Offset(slot.device_addr),
                                  slot.physical_size ? slot.physical_size : slot.size});
    }

    SECTION("the trace reports a null path for an enabled but unbound storage slot") {
        FixtureRuntime runtime;
        auto cache = std::make_unique<NativeFixtureCache>(manager, runtime);
        cache->SetKeplerCompute(&kepler);
        cache->SetAddressSpace(address_space);
        cache->EnableChannelState();
        kepler.DlssTrace().SetTestEnabled(true);
        constexpr GPUVAddr desc = 0x700000, t1 = 0x810000;
        address_space.Map(desc, device + 0x58000, 0x1000, Tegra::PTEKind::PITCH, false);
        address_space.Map(t1, device + 0x40000, 0x1000, Tegra::PTEKind::PITCH, false);
        address_space.Write<u64>(desc, t1);
        address_space.Write<u64>(desc + 8, 0x1000);
        qmd[20] = 1;
        qmd[32] = u32(desc);
        qmd[33] = (u32(desc >> 32) & 0xff) | (((0x1000 >> 4) & 0x1fff) << 19);
        REQUIRE(cache->Obtain(device + 0x40000, 0x1000));
        rasterizer.on_dispatch = [&] {
            kepler.NoteComputeProgram(
                Tegra::Engines::DlssDispatchChain::fortunes_weave_prepass_key, false);
        };
        launch();
        rasterizer.on_dispatch = [&] {
            kepler.NoteComputeProgram(
                Tegra::Engines::DlssDispatchChain::fortunes_weave_output_key, false);
        };
        launch();
        rasterizer.on_dispatch = [&] {
            cache->BindComputeStorageBuffer(0, 0, 0, true);
            auto& channel = cache->Channel();
            channel.enabled_compute_storage_buffers = 1;
            channel.compute_storage_buffers[0] = VideoCommon::Binding{
                .device_addr = device + 0x40000,
                .size = 0,
                .buffer_id = VideoCommon::BufferId{1},
            };
            cache->BindHostComputeBuffers();
        };
        launch();

        const auto& sequences = kepler.DlssTrace().Sequences();
        REQUIRE(sequences.size() == 1);
        const auto& entries = sequences.front().entries;
        REQUIRE(entries.size() == 3);
        REQUIRE(entries[2].ssbo_count == 1);
        const auto& record = entries[2].ssbos[0];
        CHECK_FALSE(record.bound);
        CHECK(record.host_path == 0);
        CHECK(record.host_offset == 0);
        CHECK(record.host_span == 0);
        CHECK(record.host_segments == 0);
        REQUIRE(runtime.storage_binds.size() == 1);
        CHECK(std::get<2>(runtime.storage_binds[0]) == 0);
    }

    SECTION("the host bind keeps a slot resolved to the null buffer") {
        FixtureRuntime runtime;
        auto cache = std::make_unique<NativeFixtureCache>(manager, runtime);
        cache->SetKeplerCompute(&kepler);
        cache->SetAddressSpace(address_space);
        cache->EnableChannelState();
        kepler.DlssTrace().SetTestEnabled(true);
        constexpr GPUVAddr desc = 0x700000, t1 = 0x810000;
        address_space.Map(desc, device + 0x58000, 0x1000, Tegra::PTEKind::PITCH, false);
        address_space.Map(t1, device + 0x40000, 0x1000, Tegra::PTEKind::PITCH, false);
        address_space.Write<u64>(desc, t1);
        address_space.Write<u64>(desc + 8, 0x1000);
        qmd[20] = 1;
        qmd[32] = u32(desc);
        qmd[33] = (u32(desc >> 32) & 0xff) | (((0x1000 >> 4) & 0x1fff) << 19);
        rasterizer.on_dispatch = [&] {
            kepler.NoteComputeProgram(
                Tegra::Engines::DlssDispatchChain::fortunes_weave_prepass_key, false);
        };
        launch();
        rasterizer.on_dispatch = [&] {
            kepler.NoteComputeProgram(
                Tegra::Engines::DlssDispatchChain::fortunes_weave_output_key, false);
        };
        launch();
        rasterizer.on_dispatch = [&] {
            cache->BindComputeStorageBuffer(0, 0, 0, false);
            cache->Channel().compute_storage_buffers[0].buffer_id =
                VideoCommon::NULL_BUFFER_ID;
            cache->BindHostComputeBuffers();
        };
        launch();

        const auto& sequences = kepler.DlssTrace().Sequences();
        REQUIRE(sequences.size() == 1);
        const auto& entries = sequences.front().entries;
        REQUIRE(entries.size() == 3);
        REQUIRE(entries[2].ssbo_count == 1);
        const auto& record = entries[2].ssbos[0];
        CHECK_FALSE(record.bound);
        CHECK(record.host_path == 0);
        CHECK(record.host_span == 0);
        REQUIRE(runtime.storage_binds.size() == 1);
        CHECK(std::get<0>(runtime.storage_binds[0]) == 0);
    }

    SECTION("the host bind re-resolves written and unwritten slots distinctly") {
        FixtureRuntime runtime;
        auto cache = std::make_unique<NativeFixtureCache>(manager, runtime);
        cache->SetKeplerCompute(&kepler);
        cache->SetAddressSpace(address_space);
        cache->EnableChannelState();
        kepler.DlssTrace().SetTestEnabled(true);
        constexpr GPUVAddr desc = 0x700000, t1 = 0x810000;
        address_space.Map(desc, device + 0x58000, 0x1000, Tegra::PTEKind::PITCH, false);
        address_space.Map(t1, device + 0x40000, 0x1000, Tegra::PTEKind::PITCH, false);
        address_space.Write<u64>(desc, t1);
        address_space.Write<u64>(desc + 8, 0x1000);
        qmd[20] = 1;
        qmd[32] = u32(desc);
        qmd[33] = (u32(desc >> 32) & 0xff) | (((0x1000 >> 4) & 0x1fff) << 19);
        rasterizer.on_dispatch = [&] {
            kepler.NoteComputeProgram(
                Tegra::Engines::DlssDispatchChain::fortunes_weave_prepass_key, false);
        };
        launch();
        rasterizer.on_dispatch = [&] {
            kepler.NoteComputeProgram(
                Tegra::Engines::DlssDispatchChain::fortunes_weave_output_key, false);
        };
        launch();
        rasterizer.on_dispatch = [&] {
            cache->BindComputeStorageBuffer(0, 0, 0, false);
            cache->BindComputeStorageBuffer(1, 0, 0, true);
            cache->UpdateComputeBuffers();
            auto& channel = cache->Channel();
            channel.compute_storage_buffers[0].device_addr = device + 0x90000;
            channel.compute_storage_buffers[0].buffer_id = VideoCommon::BufferId{};
            channel.compute_storage_buffers[1].physical_size = 0;
            channel.compute_storage_buffers[1].size = 5;
            channel.compute_storage_buffers[1].buffer_id = VideoCommon::BufferId{};
            cache->BindHostComputeBuffers();
        };
        launch();

        const auto& sequences = kepler.DlssTrace().Sequences();
        REQUIRE(sequences.size() == 1);
        const auto& entries = sequences.front().entries;
        REQUIRE(entries.size() == 3);
        REQUIRE(entries[2].ssbo_count == 2);
        const auto& record = entries[2].ssbos[0];
        CHECK(record.bound);
        CHECK(record.host_path == 1);
        CHECK(record.host_span != 0);
        REQUIRE(runtime.storage_binds.size() == 2);
        CHECK_FALSE(std::get<3>(runtime.storage_binds[0]));
        CHECK(std::get<3>(runtime.storage_binds[1]));
        CHECK(std::get<2>(runtime.storage_binds[1]) == 5);
        const auto& channel = cache->Channel();
        const auto& slot0 = channel.compute_storage_buffers[0];
        const auto& buf0 = cache->BoundBufferById(slot0.buffer_id);
        CHECK_FALSE(buf0.sparse);
        REQUIRE_FALSE(buf0.marked.empty());
        CHECK(buf0.marked.back() ==
              std::pair<u64, u64>{buf0.Offset(slot0.device_addr),
                                  slot0.physical_size ? slot0.physical_size : slot0.size});
        const auto& slot1 = channel.compute_storage_buffers[1];
        const auto& buf1 = cache->BoundBufferById(slot1.buffer_id);
        REQUIRE_FALSE(buf1.marked.empty());
        CHECK(buf1.marked.back() ==
              std::pair<u64, u64>{buf1.Offset(slot1.device_addr),
                                  slot1.physical_size ? slot1.physical_size : slot1.size});
    }

    SECTION("a host compute bind without a compute engine does no trace work") {
        FixtureRuntime runtime;
        auto cache = std::make_unique<NativeFixtureCache>(manager, runtime);
        cache->SetAddressSpace(address_space);
        cache->EnableChannelState();
        auto& channel = cache->Channel();
        channel.enabled_compute_storage_buffers = 1;
        channel.compute_storage_buffers[0] = VideoCommon::NULL_BINDING;
        CHECK_NOTHROW(cache->BindHostComputeBuffers());
    }

    SECTION("a cached native binding still reports the capped size rule") {
        FixtureRuntime runtime;
        auto cache = std::make_unique<NativeFixtureCache>(manager, runtime);
        cache->SetKeplerCompute(&kepler);
        cache->SetAddressSpace(address_space);
        cache->EnableChannelState();
        kepler.DlssTrace().SetTestEnabled(true);
        constexpr GPUVAddr desc = 0x700000, t1 = 0x810000;
        address_space.Map(desc, device + 0x58000, 0x1000, Tegra::PTEKind::PITCH, false);
        address_space.Map(t1, device + 0x40000, 0x40, Tegra::PTEKind::Z16, false);
        address_space.Map(t1 + 0x40, device + 0x40040, 0x200, Tegra::PTEKind::PITCH, false);
        address_space.Write<u64>(desc, t1 + 0x40);
        address_space.Write<u64>(desc + 8, 520);
        qmd[20] = 1;
        qmd[32] = u32(desc);
        qmd[33] = (u32(desc >> 32) & 0xff) | (((0x1000 >> 4) & 0x1fff) << 19);
        const auto bind = [&] { cache->BindComputeStorageBuffer(0, 0, 0, true); };
        rasterizer.on_dispatch = [&] { kepler.NoteComputeProgram(0x4cbf6eff32525aecULL); };
        launch();
        rasterizer.on_dispatch = [&] { kepler.NoteComputeProgram(0x14b4222bbe23abeeULL); };
        launch();
        rasterizer.on_dispatch = [&] {
            bind();
            bind();
        };
        launch();

        const auto& sequences = kepler.DlssTrace().Sequences();
        REQUIRE(sequences.size() == 1);
        const auto& entries = sequences.front().entries;
        REQUIRE(entries.size() == 3);
        REQUIRE(entries[2].ssbo_count == 2);
        const auto& cold = entries[2].ssbos[0];
        CHECK(cold.bound);
        CHECK(cold.size_rule == StorageBufferSizeRule::FallbackCap);
        CHECK(cold.declared_word == 520);
        CHECK(cold.logical_range == 0x240);
        CHECK(cold.chosen_size == 0x240);
        const auto& warm = entries[2].ssbos[1];
        CHECK(warm.bound);
        CHECK(warm.size_rule == StorageBufferSizeRule::FallbackCap);
        CHECK(warm.declared_word == 520);
        CHECK(warm.logical_range == 0x240);
        CHECK(warm.chosen_size == 0x240);
    }

    SECTION("the trace keeps the declared rule after the mapped prefix shrinks") {
        FixtureRuntime runtime;
        auto cache = std::make_unique<NativeFixtureCache>(manager, runtime);
        cache->SetKeplerCompute(&kepler);
        cache->SetAddressSpace(address_space);
        cache->EnableChannelState();
        kepler.DlssTrace().SetTestEnabled(true);
        constexpr GPUVAddr desc = 0x700000, t1 = 0x810000;
        address_space.Map(desc, device + 0x58000, 0x1000, Tegra::PTEKind::PITCH, false);
        address_space.Map(t1, device + 0x40000, 0x2000, Tegra::PTEKind::PITCH, false);
        address_space.Write<u64>(desc, t1);
        address_space.Write<u64>(desc + 8, 0x2000);
        qmd[20] = 1;
        qmd[32] = u32(desc);
        qmd[33] = (u32(desc >> 32) & 0xff) | (((0x1000 >> 4) & 0x1fff) << 19);
        const auto bind = [&] { cache->BindComputeStorageBuffer(0, 0, 0, true); };
        rasterizer.on_dispatch = [&] { kepler.NoteComputeProgram(0x4cbf6eff32525aecULL); };
        launch();
        rasterizer.on_dispatch = [&] { kepler.NoteComputeProgram(0x14b4222bbe23abeeULL); };
        launch();
        rasterizer.on_dispatch = [&] {
            bind();
            bind();
            rasterizer.on_mapping_change = [&] { bind(); };
            address_space.Map(t1, device + 0x70000, 0x1000, Tegra::PTEKind::PITCH, false);
            rasterizer.on_mapping_change = nullptr;
        };
        launch();

        const auto& sequences = kepler.DlssTrace().Sequences();
        REQUIRE(sequences.size() == 1);
        const auto& entries = sequences.front().entries;
        REQUIRE(entries.size() == 3);
        REQUIRE(entries[2].ssbo_count == 3);
        const auto& contiguous = entries[2].ssbos[0];
        CHECK(contiguous.bound);
        CHECK(contiguous.size_rule == StorageBufferSizeRule::Declared);
        CHECK(contiguous.logical_range == 0x2000);
        CHECK(contiguous.chosen_size == 0x2000);
        const auto& cached = entries[2].ssbos[1];
        CHECK(cached.bound);
        CHECK(cached.size_rule == StorageBufferSizeRule::Declared);
        CHECK(cached.declared_word == 0x2000);
        CHECK(cached.logical_range == 0x2000);
        CHECK(cached.chosen_size == 0x2000);
        const auto& shrunk = entries[2].ssbos[2];
        CHECK(shrunk.bound);
        CHECK(shrunk.size_rule == StorageBufferSizeRule::Declared);
        CHECK(shrunk.declared_word == 0x2000);
        CHECK(shrunk.logical_range == 0x2000);
        CHECK(shrunk.chosen_size == 0x1000);
    }

    SECTION("a null SSBO inside a DLSS chain reports the none rule") {
        FixtureRuntime runtime;
        auto cache = std::make_unique<NativeFixtureCache>(manager, runtime);
        cache->SetKeplerCompute(&kepler);
        cache->SetAddressSpace(address_space);
        cache->EnableChannelState();
        kepler.DlssTrace().SetTestEnabled(true);
        constexpr GPUVAddr desc = 0x700000;
        address_space.Map(desc, device + 0x58000, 0x1000, Tegra::PTEKind::PITCH, false);
        address_space.Write<u64>(desc, 0);
        address_space.Write<u64>(desc + 8, 0x1000);
        qmd[20] = 1;
        qmd[32] = u32(desc);
        qmd[33] = (u32(desc >> 32) & 0xff) | (((0x1000 >> 4) & 0x1fff) << 19);
        rasterizer.on_dispatch = [&] {
            kepler.NoteComputeProgram(
                Tegra::Engines::DlssDispatchChain::fortunes_weave_prepass_key, false);
        };
        launch();
        rasterizer.on_dispatch = [&] {
            kepler.NoteComputeProgram(
                Tegra::Engines::DlssDispatchChain::fortunes_weave_output_key, false);
        };
        launch();
        rasterizer.on_dispatch = [&] {
            cache->BindComputeStorageBuffer(0, 0, 0, true);
        };
        launch();

        const auto& sequences = kepler.DlssTrace().Sequences();
        REQUIRE(sequences.size() == 1);
        const auto& entries = sequences.front().entries;
        REQUIRE(entries.size() == 3);
        REQUIRE(entries[2].ssbo_count == 1);
        const auto& record = entries[2].ssbos[0];
        CHECK_FALSE(record.bound);
        CHECK(record.size_rule == StorageBufferSizeRule::NotDetermined);
        CHECK(record.logical_range == 0);
    }

    SECTION("a declared word beyond the mapped extent reports the capped rule") {
        FixtureRuntime runtime;
        auto cache = std::make_unique<NativeFixtureCache>(manager, runtime);
        cache->SetKeplerCompute(&kepler);
        cache->SetAddressSpace(address_space);
        cache->EnableChannelState();
        kepler.DlssTrace().SetTestEnabled(true);
        constexpr GPUVAddr desc = 0x700000, t1 = 0x810000;
        address_space.Map(desc, device + 0x58000, 0x1000, Tegra::PTEKind::PITCH, false);
        address_space.Map(t1, device + 0x40000, 0x1000, Tegra::PTEKind::PITCH, false);
        address_space.Write<u64>(desc, t1);
        address_space.Write<u64>(desc + 8, 0x2000);
        qmd[20] = 1;
        qmd[32] = u32(desc);
        qmd[33] = (u32(desc >> 32) & 0xff) | (((0x1000 >> 4) & 0x1fff) << 19);
        rasterizer.on_dispatch = [&] { kepler.NoteComputeProgram(0x4cbf6eff32525aecULL); };
        launch();
        rasterizer.on_dispatch = [&] { kepler.NoteComputeProgram(0x14b4222bbe23abeeULL); };
        launch();
        rasterizer.on_dispatch = [&] {
            cache->BindComputeStorageBuffer(0, 0, 0, true);
        };
        launch();

        const auto& sequences = kepler.DlssTrace().Sequences();
        REQUIRE(sequences.size() == 1);
        const auto& entries = sequences.front().entries;
        REQUIRE(entries.size() == 3);
        REQUIRE(entries[2].ssbo_count == 1);
        const auto& record = entries[2].ssbos[0];
        CHECK(record.bound);
        CHECK(record.size_rule == StorageBufferSizeRule::FallbackCap);
        CHECK(record.declared_word == 0x2000);
        CHECK(record.logical_range == 0x1000);
    }

    SECTION("one overlap scan per cache miss regardless of the reject policy") {
        FixtureRuntime runtime;
        auto cache = std::make_unique<NativeFixtureCache>(manager, runtime);
        cache->EnableChannelState();
        constexpr u64 base = 0x200000;
        for (u32 i = 0; i < 8; ++i) {
            cache->Obtain(base + i * 0x10000, 0x4000);
        }
        const u64 before = runtime.overlap_pages_scanned;
        CHECK(cache->Obtain(base, 0x80000));
        CHECK(runtime.overlap_pages_scanned - before == 8);
        auto& channel = cache->Channel();
        channel.enabled_compute_storage_buffers = 1;
        channel.compute_storage_buffers[0] = VideoCommon::Binding{};
        CHECK_NOTHROW(cache->UpdateComputeBuffers());
    }

    SECTION("launches without a shader program still count toward the bound") {
        rasterizer.on_dispatch = [&] { kepler.NoteComputeProgram(0x4cbf6eff32525aecULL); };
        launch();
        REQUIRE(kepler.IsDlssDispatch());
        rasterizer.on_dispatch = nullptr;
        for (u32 i = 0; i < 64; ++i) {
            launch();
        }
        CHECK(kepler.IsDlssDispatch());
        launch();
        CHECK_FALSE(kepler.IsDlssDispatch());
    }
}

TEST_CASE("BufferCache: readback spanning separate buffers", "[video_core][buffer_cache]") {
    const bool old_multi_core = Settings::values.use_multi_core.GetValue();
    SCOPE_EXIT {
        Settings::values.use_multi_core.SetValue(old_multi_core);
    };
    Settings::values.use_multi_core.SetValue(false);
    Core::System system;
    system.Initialize();
    Kernel::KProcess process(system.Kernel());
    SCOPE_EXIT {
        system.Kernel().UnregisterKernelObject(&process);
    };
    auto& cpu = process.GetMemory();
    auto& table = process.GetPageTable().GetImpl();
    table.Resize(32, 12);
    cpu.SetCurrentPageTable(process);
    constexpr u64 phys = 0x80000, guest = 0x200000, dev = 0x70000, gap = 0x10000;
    system.DeviceMemory().buffer.ClearBackingRegion(phys, 3 * gap, 0);
    cpu.MapMemoryRegion(table, Common::ProcessAddress{guest}, 3 * gap,
                        Common::PhysicalAddress{Core::DramMemoryMap::Base + phys},
                        Common::MemoryPermission::ReadWrite, false);
    Tegra::MaxwellDeviceMemoryManager manager(system.DeviceMemory());
    auto asid = manager.RegisterProcess(&cpu);
    manager.Map(dev, guest, 3 * gap, asid);
    FixtureRuntime runtime;
    auto cache = std::make_unique<VideoCommon::BufferCache<FixtureParams>>(manager, runtime);
    auto* first =
        cache
            ->ObtainCPUBuffer(dev, gap, VideoCommon::ObtainBufferSynchronize::FullSynchronize,
                              VideoCommon::ObtainBufferOperation::MarkAsWritten)
            .first;
    std::fill(first->bytes.begin(), first->bytes.end(), 0x31);
    auto* second = cache
                       ->ObtainCPUBuffer(dev + 2 * gap, gap,
                                         VideoCommon::ObtainBufferSynchronize::FullSynchronize,
                                         VideoCommon::ObtainBufferOperation::MarkAsWritten)
                       .first;
    std::fill(second->bytes.begin(), second->bytes.end(), 0x72);
    runtime.copied.clear();
    REQUIRE(cache->IsRegionGpuModified(dev, gap));
    REQUIRE(cache->IsRegionGpuModified(dev + 2 * gap, gap));
    cache->DownloadMemory(dev + gap, gap);
    REQUIRE(runtime.copied.empty());
    REQUIRE(cache->IsRegionGpuModified(dev, gap));
    REQUIRE(cache->IsRegionGpuModified(dev + 2 * gap, gap));
    cache->DownloadMemory(dev, 3 * gap);
    CHECK_FALSE(runtime.out_of_bounds);
    const std::vector<std::pair<u64, u64>> expected{{dev, 0}, {dev + 2 * gap, 0}};
    CHECK(runtime.copied == expected);
    std::vector<u8> out1(gap), out2(gap);
    manager.ReadBlockUnsafe(dev, out1.data(), out1.size());
    manager.ReadBlockUnsafe(dev + 2 * gap, out2.data(), out2.size());
    CHECK(std::ranges::all_of(out1, [](u8 x) { return x == 0x31; }));
    CHECK(std::ranges::all_of(out2, [](u8 x) { return x == 0x72; }));
    CHECK_FALSE(cache->IsRegionGpuModified(dev, gap));
    CHECK_FALSE(cache->IsRegionGpuModified(dev + 2 * gap, gap));
}

TEST_CASE("BufferCache: downloads keep held-back CPU writes", "[video_core][buffer_cache]") {
    // Three buffers the GPU wrote (host bytes 0x31), three pages each, one per case below. In
    // each, the guest CPU writes code into the middle page and the core holds the write back
    // (OnCPUWrite) until the GPU thread applies it (a round of CachedWriteMemory).
    const bool old_multi_core = Settings::values.use_multi_core.GetValue();
    SCOPE_EXIT {
        Settings::values.use_multi_core.SetValue(old_multi_core);
    };
    Settings::values.use_multi_core.SetValue(false);
    Core::System system;
    system.Initialize();
    Kernel::KProcess process(system.Kernel());
    SCOPE_EXIT {
        system.Kernel().UnregisterKernelObject(&process);
    };
    auto& cpu = process.GetMemory();
    auto& table = process.GetPageTable().GetImpl();
    table.Resize(32, 12);
    cpu.SetCurrentPageTable(process);
    constexpr u64 phys = 0x80000, guest = 0x200000, dev = 0x70000, size = 0x3000;
    system.DeviceMemory().buffer.ClearBackingRegion(phys, 3 * size, 0);
    cpu.MapMemoryRegion(table, Common::ProcessAddress{guest}, 3 * size,
                        Common::PhysicalAddress{Core::DramMemoryMap::Base + phys},
                        Common::MemoryPermission::ReadWrite, false);
    Tegra::MaxwellDeviceMemoryManager manager(system.DeviceMemory());
    manager.Map(dev, guest, 3 * size, manager.RegisterProcess(&cpu));
    FixtureRuntime runtime;
    auto cache = std::make_unique<VideoCommon::BufferCache<FixtureParams>>(manager, runtime);
    const auto gpu_write = [&](u64 base, u8 value) {
        auto* buffer = cache
                           ->ObtainCPUBuffer(base, static_cast<u32>(size),
                                             VideoCommon::ObtainBufferSynchronize::FullSynchronize,
                                             VideoCommon::ObtainBufferOperation::MarkAsWritten)
                           .first;
        std::fill(buffer->bytes.begin(), buffer->bytes.end(), value);
    };
    const auto cpu_write = [&](u64 base) {
        const std::vector<u8> code(0x100, 0xab);
        manager.WriteBlockUnsafe(base + 0x1080, code.data(), code.size());
        REQUIRE(cache->OnCPUWrite(base + 0x1080, code.size()));
    };
    const auto guest_byte = [&](u64 addr) {
        u8 value{};
        manager.ReadBlockUnsafe(addr, &value, 1);
        return value;
    };
    cache->NoteCpuRead(dev, 3 * size); // GPU writes there are copied back at fences

    // A readback of the whole buffer leaves the CPU's newer bytes alone.
    const u64 sync = dev;
    gpu_write(sync, 0x31);
    cpu_write(sync);
    cache->DownloadMemory(sync, size);
    CHECK(guest_byte(sync) == 0x31);
    CHECK(guest_byte(sync + 0x1080) == 0xab);
    CHECK(guest_byte(sync + 0x2000) == 0x31);
    // The round that applies the write releases the page: what the GPU writes there later is
    // read back.
    const auto apply_round = [&](auto&& during) {
        cache->BeginCachedWrites();
        during();
        cache->CachedWriteMemory(sync + 0x1080, 0x100);
        cache->EndCachedWrites();
    };
    apply_round([] {});
    gpu_write(sync, 0x5c);
    cache->DownloadMemory(sync, size);
    CHECK(guest_byte(sync + 0x1080) == 0x5c);
    // Unless the core held the page again during the round: that write waits for the next one.
    gpu_write(sync, 0x31);
    apply_round([&] { cpu_write(sync); });
    gpu_write(sync, 0x5c);
    cache->DownloadMemory(sync, size);
    CHECK(guest_byte(sync) == 0x5c);
    CHECK(guest_byte(sync + 0x1080) == 0xab);
    apply_round([] {});
    gpu_write(sync, 0x5c);
    cache->DownloadMemory(sync, size);
    CHECK(guest_byte(sync + 0x1080) == 0x5c);
    cache->CommitAsyncFlushes();
    cache->PopAsyncFlushes();

    // A fence download taken before the CPU write does not write over it when it pops.
    const u64 before = dev + size;
    gpu_write(before, 0x31);
    REQUIRE(cache->HasUncommittedFlushes());
    cache->CommitAsyncFlushes();
    cpu_write(before);
    cache->PopAsyncFlushes();
    CHECK(guest_byte(before) == 0x31);
    CHECK(guest_byte(before + 0x1080) == 0xab);

    // Nor does one committed while the write is still held back.
    const u64 held = dev + 2 * size;
    gpu_write(held, 0x31);
    cpu_write(held);
    cache->CommitAsyncFlushes();
    cache->PopAsyncFlushes();
    CHECK(guest_byte(held + 0x2000) == 0x31);
    CHECK(guest_byte(held + 0x1080) == 0xab);
    cache.reset();
}

TEST_CASE("BufferCache: obtained buffers count as used by this command buffer",
          "[video_core][buffer_cache]") {
    // DMA buffer/image copies, indirect dispatches and query writes get their buffer through
    // ObtainCPUBuffer. Unless the bytes are marked used, CanReorderUpload lets a later upload to
    // them in the same command buffer run in front of that GPU work (Yoshi and the Mysterious
    // Book: a texture copied from a buffer took the next upload's bytes for one frame).
    const bool old_multi_core = Settings::values.use_multi_core.GetValue();
    SCOPE_EXIT {
        Settings::values.use_multi_core.SetValue(old_multi_core);
    };
    Settings::values.use_multi_core.SetValue(false);
    Core::System system;
    system.Initialize();
    Kernel::KProcess process(system.Kernel());
    SCOPE_EXIT {
        system.Kernel().UnregisterKernelObject(&process);
    };
    auto& cpu = process.GetMemory();
    auto& table = process.GetPageTable().GetImpl();
    table.Resize(32, 12);
    cpu.SetCurrentPageTable(process);
    constexpr u64 phys = 0x80000, guest = 0x200000, dev = 0x70000, size = 0x3000;
    system.DeviceMemory().buffer.ClearBackingRegion(phys, size, 0);
    cpu.MapMemoryRegion(table, Common::ProcessAddress{guest}, size,
                        Common::PhysicalAddress{Core::DramMemoryMap::Base + phys},
                        Common::MemoryPermission::ReadWrite, false);
    Tegra::MaxwellDeviceMemoryManager manager(system.DeviceMemory());
    manager.Map(dev, guest, size, manager.RegisterProcess(&cpu));
    FixtureRuntime runtime;
    auto cache = std::make_unique<VideoCommon::BufferCache<FixtureParams>>(manager, runtime);

    constexpr u64 addr = dev + 0x1100;
    constexpr u32 bytes = 0x340;
    const auto check = [&](VideoCommon::ObtainBufferSynchronize sync,
                           VideoCommon::ObtainBufferOperation op) {
        const auto [buffer, offset] = cache->ObtainCPUBuffer(addr, bytes, sync, op);
        REQUIRE(buffer->CpuAddr() + offset == addr);
        REQUIRE_FALSE(buffer->marked.empty());
        CHECK(buffer->marked.back() == std::pair<u64, u64>{offset, bytes});
    };
    // An upload source (the copy reads it) and a download target (the copy writes it).
    check(VideoCommon::ObtainBufferSynchronize::FullSynchronize,
          VideoCommon::ObtainBufferOperation::DoNothing);
    check(VideoCommon::ObtainBufferSynchronize::FullSynchronize,
          VideoCommon::ObtainBufferOperation::MarkAsWritten);
    check(VideoCommon::ObtainBufferSynchronize::NoSynchronize,
          VideoCommon::ObtainBufferOperation::DiscardWrite);

    // Uploads mark their bytes too. One that stays in this command buffer is otherwise overtaken
    // by a later upload to the same bytes, and its older data wins.
    const auto covered = [](const FixtureBuffer& buffer, u64 offset, u64 length) {
        return std::ranges::any_of(buffer.marked, [&](const std::pair<u64, u64>& mark) {
            return mark.first <= offset && offset + length <= mark.first + mark.second;
        });
    };
    constexpr u64 inline_addr = dev + 0x2040;
    const auto [written, written_offset] =
        cache->ObtainCPUBuffer(inline_addr, 0x80, VideoCommon::ObtainBufferSynchronize::FullSynchronize,
                               VideoCommon::ObtainBufferOperation::MarkAsWritten);
    written->marked.clear();
    const std::array<u8, 0x20> words{};
    REQUIRE(cache->InlineMemory(inline_addr + 0x10, words.size(), words));
    CHECK(covered(*written, written_offset + 0x10, words.size()));

    constexpr u64 cpu_addr = dev + 0x400;
    cache->WriteMemory(cpu_addr, 0x40);
    const auto [synced, synced_offset] =
        cache->ObtainCPUBuffer(cpu_addr, 0x40, VideoCommon::ObtainBufferSynchronize::FullSynchronize,
                               VideoCommon::ObtainBufferOperation::DoNothing);
    REQUIRE(synced->marked.size() >= 2);
    synced->marked.pop_back(); // ObtainCPUBuffer's own mark
    CHECK(covered(*synced, synced_offset, 0x40));
    cache.reset();
}

TEST_CASE("BufferCache: completed downloads are reusable without a frame",
          "[video_core][buffer_cache][download_lifetime]") {
    const bool old_multi_core = Settings::values.use_multi_core.GetValue();
    SCOPE_EXIT { Settings::values.use_multi_core.SetValue(old_multi_core); };
    Settings::values.use_multi_core.SetValue(false);
    Core::System system;
    system.Initialize();
    Kernel::KProcess process(system.Kernel());
    SCOPE_EXIT { system.Kernel().UnregisterKernelObject(&process); };
    auto& cpu = process.GetMemory();
    auto& table = process.GetPageTable().GetImpl();
    table.Resize(32, 12);
    cpu.SetCurrentPageTable(process);
    constexpr u64 phys = 0x80000, guest = 0x200000, dev = 0x70000, page = 0x1000;
    system.DeviceMemory().buffer.ClearBackingRegion(phys, 3 * page, 0);
    cpu.MapMemoryRegion(table, Common::ProcessAddress{guest}, 3 * page,
                        Common::PhysicalAddress{Core::DramMemoryMap::Base + phys},
                        Common::MemoryPermission::ReadWrite, false);
    Tegra::MaxwellDeviceMemoryManager manager(system.DeviceMemory());
    manager.Map(dev, guest, 3 * page, manager.RegisterProcess(&cpu));
    FixtureRuntime runtime;
    auto cache = std::make_unique<VideoCommon::BufferCache<FixtureParams>>(manager, runtime);
    const auto write = [&](DAddr address, u8 value) {
        const auto [buffer, offset] = cache->ObtainCPUBuffer(
            address, page, VideoCommon::ObtainBufferSynchronize::FullSynchronize,
            VideoCommon::ObtainBufferOperation::MarkAsWritten);
        std::fill_n(buffer->bytes.begin() + offset, page, value);
    };
    const auto check_guest = [&](DAddr address, u8 expected) {
        std::array<u8, page> bytes{};
        manager.ReadBlockUnsafe(address, bytes.data(), bytes.size());
        CHECK(std::ranges::all_of(bytes, [expected](u8 value) { return value == expected; }));
    };

    // Two fences are outstanding. A later allocation must not reuse either one's storage.
    write(dev, 0x31);
    cache->CommitAsyncFlushes();
    write(dev + page, 0x72);
    cache->CommitAsyncFlushes();
    REQUIRE(runtime.allocation_ids.size() == 2);
    CHECK(runtime.allocation_ids[0] != runtime.allocation_ids[1]);
    CHECK(runtime.freed_ids.empty());
    // These readbacks' fences completed, but unrelated newer work is still outstanding.
    // Retagging completed buffers with the current tick would prevent their immediate reuse.
    runtime.current_tick = 20;
    runtime.gpu_tick = 10;
    cache->PopAsyncFlushes();
    check_guest(dev, 0x31);
    // Popping happens on the fencing thread: release remains a backend operation.
    CHECK(runtime.freed_ids.empty());
    write(dev + 2 * page, 0x53);
    cache->CommitAsyncFlushes();
    REQUIRE(runtime.allocation_ids.size() == 3);
    REQUIRE(runtime.freed_ids.size() == 1);
    CHECK(runtime.freed_ids[0] == runtime.allocation_ids[0]);
    CHECK(runtime.allocation_ids[2] == runtime.allocation_ids[0]);
    CHECK(runtime.deferred_stages[runtime.allocation_ids[1]].active);
    cache->PopAsyncFlushes();
    check_guest(dev + page, 0x72);
    cache->PopAsyncFlushes();
    check_guest(dev + 2 * page, 0x53);

    // More compute-release fences in the same frame reuse completed storage indefinitely.
    for (u8 value : std::array<u8, 4>{0x64, 0x75, 0x86, 0x97}) {
        write(dev + 2 * page, value);
        cache->CommitAsyncFlushes();
        CHECK(runtime.deferred_stages.size() == 2);
        cache->PopAsyncFlushes();
        check_guest(dev + 2 * page, value);
    }
    CHECK_FALSE(runtime.out_of_bounds);
}

TEST_CASE("DeviceMemoryManager: translations distinguish reused manager lifetimes on another thread",
          "[video_core][buffer_cache][translation_lifetime]") {
    const bool old_multi_core = Settings::values.use_multi_core.GetValue();
    SCOPE_EXIT { Settings::values.use_multi_core.SetValue(old_multi_core); };
    Settings::values.use_multi_core.SetValue(false);
    Core::System system;
    system.Initialize();
    Kernel::KProcess process(system.Kernel());
    SCOPE_EXIT { system.Kernel().UnregisterKernelObject(&process); };
    auto& cpu = process.GetMemory();
    auto& table = process.GetPageTable().GetImpl();
    table.Resize(32, 12);
    cpu.SetCurrentPageTable(process);
    constexpr u64 phys = 0x80000, guest = 0x200000, dev = 0x70000, page = 0x1000;
    system.DeviceMemory().buffer.ClearBackingRegion(phys, page, 0x31);
    system.DeviceMemory().buffer.ClearBackingRegion(phys + page, page, 0x72);
    cpu.MapMemoryRegion(table, Common::ProcessAddress{guest}, 2 * page,
                        Common::PhysicalAddress{Core::DramMemoryMap::Base + phys},
                        Common::MemoryPermission::ReadWrite, false);

    using Manager = Tegra::MaxwellDeviceMemoryManager;
    alignas(Manager) std::array<std::byte, sizeof(Manager)> storage;
    auto* manager = std::construct_at(reinterpret_cast<Manager*>(storage.data()),
                                      system.DeviceMemory());
    manager->Map(dev, guest, page, manager->RegisterProcess(&cpu));
    const u64 first_generation = manager->MappingGeneration();
    std::array<u8, 6> observed{};
    std::barrier gate{2};
    std::thread reader([&] {
        observed[0] = manager->Read<u8>(dev);
        manager->ReadBlockUnsafe(dev + 1, &observed[1], 1);
        gate.arrive_and_wait(); // The worker's thread-local cache now holds the first mapping.
        gate.arrive_and_wait(); // Main has reconstructed a manager at the identical address.
        observed[2] = manager->Read<u8>(dev);
        manager->ReadBlockUnsafe(dev + 1, &observed[3], 1);
        gate.arrive_and_wait(); // Retain the second instance's cached mapping.
        gate.arrive_and_wait(); // The same instance now maps different backing.
        observed[4] = manager->Read<u8>(dev);
        manager->ReadBlockUnsafe(dev + 1, &observed[5], 1);
    });
    gate.arrive_and_wait();
    std::destroy_at(manager);
    manager = std::construct_at(reinterpret_cast<Manager*>(storage.data()), system.DeviceMemory());
    const auto second_asid = manager->RegisterProcess(&cpu);
    manager->Map(dev, guest + page, page, second_asid);
    const u64 second_generation = manager->MappingGeneration();
    gate.arrive_and_wait();
    gate.arrive_and_wait();
    // Map replaces the backing and increments the generation. Unmap also calls the GPU
    // interface, which this memory-only fixture deliberately does not create.
    manager->Map(dev, guest, page, second_asid);
    const u64 remapped_generation = manager->MappingGeneration();
    gate.arrive_and_wait();
    reader.join();
    std::destroy_at(manager);

    CHECK(first_generation == second_generation);
    CHECK(remapped_generation != second_generation);
    CHECK(observed == std::array<u8, 6>{0x31, 0x31, 0x72, 0x72, 0x31, 0x31});
}

TEST_CASE("BufferCache: pending download budget waits for delivery and supports cancellation",
          "[video_core][buffer_cache][download_budget]") {
    using namespace std::chrono_literals;
    const bool old_multi_core = Settings::values.use_multi_core.GetValue();
    SCOPE_EXIT { Settings::values.use_multi_core.SetValue(old_multi_core); };
    Settings::values.use_multi_core.SetValue(false);
    Core::System system;
    system.Initialize();
    Kernel::KProcess process(system.Kernel());
    SCOPE_EXIT { system.Kernel().UnregisterKernelObject(&process); };
    auto& cpu = process.GetMemory();
    auto& table = process.GetPageTable().GetImpl();
    table.Resize(32, 12);
    cpu.SetCurrentPageTable(process);
    constexpr u64 phys = 0x80000, guest = 0x200000, dev = 0x70000, page = 0x1000;
    system.DeviceMemory().buffer.ClearBackingRegion(phys, 2 * page, 0);
    cpu.MapMemoryRegion(table, Common::ProcessAddress{guest}, 2 * page,
                        Common::PhysicalAddress{Core::DramMemoryMap::Base + phys},
                        Common::MemoryPermission::ReadWrite, false);
    Tegra::MaxwellDeviceMemoryManager manager(system.DeviceMemory());
    manager.Map(dev, guest, 2 * page, manager.RegisterProcess(&cpu));
    FixtureRuntime runtime;
    auto cache = std::make_unique<VideoCommon::BufferCache<FixtureParams>>(manager, runtime);
    const auto commit = [&](u32 bytes, u8 value) {
        const auto [buffer, offset] = cache->ObtainCPUBuffer(
            dev, bytes, VideoCommon::ObtainBufferSynchronize::FullSynchronize,
            VideoCommon::ObtainBufferOperation::MarkAsWritten);
        std::fill_n(buffer->bytes.begin() + offset, bytes, value);
        cache->CommitAsyncFlushes();
    };
    const auto check_guest = [&](u32 bytes, u8 expected) {
        std::vector<u8> data(bytes);
        manager.ReadBlockUnsafe(dev, data.data(), data.size());
        CHECK(std::ranges::all_of(data, [expected](u8 value) { return value == expected; }));
    };
    const auto wait = [&](bool should_block, bool cancel) {
        std::promise<void> entered;
        auto started = entered.get_future();
        std::promise<bool> completed;
        auto result = completed.get_future();
        std::stop_source stop;
        std::jthread waiter([&] {
            entered.set_value();
            completed.set_value(cache->WaitAsyncFlushBudget(stop.get_token(), page));
        });
        // No Catch assertions until the worker has been cancelled and joined: even a failed
        // readiness/wakeup check must leave neither a blocked worker nor a dangling cache.
        const bool did_start = started.wait_for(2s) == std::future_status::ready;
        const auto initial = result.wait_for(should_block ? 30ms : 2s);
        if (should_block) {
            if (cancel) {
                stop.request_stop();
            } else {
                std::scoped_lock lock{cache->mutex};
                cache->PopAsyncFlushes();
            }
        }
        const bool ready = result.wait_for(2s) == std::future_status::ready;
        stop.request_stop();
        waiter.join();
        const bool success = result.get();
        REQUIRE(did_start);
        CHECK(initial == (should_block ? std::future_status::timeout : std::future_status::ready));
        REQUIRE(ready);
        CHECK(success == !cancel);
    };

    SECTION("reaching the budget blocks until the completed bytes reach guest memory") {
        commit(page, 0x31);
        check_guest(page, 0);
        wait(true, false);
        check_guest(page, 0x31);
        CHECK(runtime.freed_ids.empty()); // Delivery does not release staging on this thread.
    }
    SECTION("completion before waiting cannot lose the wakeup") {
        commit(page, 0x72);
        cache->PopAsyncFlushes();
        check_guest(page, 0x72);
        wait(false, false);
    }
    SECTION("cancellation leaves the pending copy available for later delivery") {
        commit(page, 0x53);
        wait(true, true);
        CHECK(runtime.freed_ids.empty());
        REQUIRE(cache->ShouldWaitAsyncFlushes());
        check_guest(page, 0);
        // A new wait still sees the pending bytes: cancellation neither drops the copy nor
        // forgets its budget. Its eventual pop delivers the original staging contents.
        wait(true, false);
        check_guest(page, 0x53);
    }
    SECTION("one oversized batch is admitted but stalls the following producer wait") {
        wait(false, false);
        commit(2 * page, 0x64);
        REQUIRE(runtime.allocation_ids.size() == 1);
        REQUIRE(runtime.deferred_stages.front().buffer->bytes.size() >= 2 * page);
        wait(true, false);
        check_guest(2 * page, 0x64);
        wait(false, false);
    }
    CHECK_FALSE(runtime.out_of_bounds);
}

TEST_CASE("BufferCache: fence downloads follow tiling and CPU visibility",
          "[video_core][buffer_cache][selective_download]") {
    const bool native_tiling = GENERATE(false, true);
    const bool old_multi_core = Settings::values.use_multi_core.GetValue();
    SCOPE_EXIT { Settings::values.use_multi_core.SetValue(old_multi_core); };
    Settings::values.use_multi_core.SetValue(false);
    Core::System system;
    system.Initialize();
    Kernel::KProcess process(system.Kernel());
    SCOPE_EXIT { system.Kernel().UnregisterKernelObject(&process); };
    auto& cpu = process.GetMemory();
    auto& table = process.GetPageTable().GetImpl();
    table.Resize(32, 12);
    cpu.SetCurrentPageTable(process);
    constexpr u64 phys = 0x80000, guest = 0x200000, dev = 0x70000;
    constexpr u32 page = 0x1000, extent = 8 * 1024 * 1024;
    system.DeviceMemory().buffer.ClearBackingRegion(phys, extent, 0);
    cpu.MapMemoryRegion(table, Common::ProcessAddress{guest}, extent,
                        Common::PhysicalAddress{Core::DramMemoryMap::Base + phys},
                        Common::MemoryPermission::ReadWrite, false);
    Tegra::MaxwellDeviceMemoryManager manager(system.DeviceMemory());
    manager.Map(dev, guest, extent, manager.RegisterProcess(&cpu));
    Tegra::MemoryManager address_space(system, manager);
    FixtureRuntime runtime;
    auto cache = std::make_unique<NativeFixtureCache>(manager, runtime);
    cache->SetAddressSpace(address_space);
    const auto write = [&](u8 value) {
        const auto [buffer, offset] = cache->ObtainCPUBuffer(
            dev, extent, VideoCommon::ObtainBufferSynchronize::FullSynchronize,
            VideoCommon::ObtainBufferOperation::MarkAsWritten);
        std::fill_n(buffer->bytes.begin() + offset, extent, value);
    };
    const auto check_page = [&](DAddr address, u8 expected) {
        std::array<u8, page> bytes{};
        manager.ReadBlockUnsafe(address, bytes.data(), bytes.size());
        CHECK(std::ranges::all_of(bytes, [expected](u8 value) { return value == expected; }));
    };

    if (!native_tiling) {
        write(0x64);
        cache->CommitAsyncFlushes();
        REQUIRE(runtime.allocation_ids.size() == 1);
        CHECK(runtime.deferred_stages.front().buffer->bytes.size() == extent);
        cache->PopAsyncFlushes();
        check_page(dev, 0x64);
        check_page(dev + extent - page, 0x64);
        CHECK_FALSE(runtime.out_of_bounds);
        return;
    }

    address_space.EnableNativeTiling();
    write(0x31);
    // The first ordered CPU read downloads one dirty page and marks it Preflushable.
    const DAddr read_page = dev + 3 * page;
    const auto first_read = cache->GetFlushArea(read_page, page);
    REQUIRE(first_read.has_value());
    REQUIRE_FALSE(first_read->preemtive);
    cache->DownloadMemory(first_read->start_address,
                          first_read->end_address - first_read->start_address);
    check_page(read_page, 0x31);

    SECTION("one preflushable page does not expand to the full guessed compute extent") {
        write(0x72);
        cache->CommitAsyncFlushes();
        REQUIRE(runtime.allocation_ids.size() == 1);
        CHECK(runtime.deferred_stages.front().buffer->bytes.size() == page);
        cache->PopAsyncFlushes();
        check_page(read_page, 0x72);
        const DAddr unread_page = dev + 7 * page;
        check_page(unread_page, 0);
        REQUIRE(cache->IsRegionGpuModified(unread_page, page));
        // Selective fence downloads must not lose a later first CPU read elsewhere.
        const auto later_read = cache->GetFlushArea(unread_page, page);
        REQUIRE(later_read.has_value());
        REQUIRE_FALSE(later_read->preemtive);
        cache->DownloadMemory(later_read->start_address,
                              later_read->end_address - later_read->start_address);
        check_page(unread_page, 0x72);
        // Enumeration must retain both persistent read marks for subsequent GPU writes.
        write(0x86);
        cache->CommitAsyncFlushes();
        REQUIRE(runtime.allocation_ids.size() == 2);
        const auto& repeated = runtime.deferred_stages[runtime.allocation_ids.back()];
        CHECK(repeated.buffer->bytes.size() == 2 * page);
        cache->PopAsyncFlushes();
        check_page(read_page, 0x86);
        check_page(unread_page, 0x86);
    }
    SECTION("preflushable and explicit CPU-read pages form a union without duplicate copies") {
        cache->NoteCpuRead(read_page, page); // Overlaps the preflushable mark.
        cache->NoteCpuRead(dev + 5 * page, page); // Separate explicit CPU-read page.
        write(0x53);
        cache->CommitAsyncFlushes();
        REQUIRE(runtime.allocation_ids.size() == 1);
        CHECK(runtime.deferred_stages.front().buffer->bytes.size() == 2 * page);
        cache->PopAsyncFlushes();
        check_page(read_page, 0x53);
        check_page(dev + 5 * page, 0x53);
        check_page(dev + 7 * page, 0);
    }
    CHECK_FALSE(runtime.out_of_bounds);
}

TEST_CASE("BufferCache: downloads the CPU reads are made visible to the host",
          "[video_core][buffer_cache][host_read]") {
    const bool old_multi_core = Settings::values.use_multi_core.GetValue();
    SCOPE_EXIT { Settings::values.use_multi_core.SetValue(old_multi_core); };
    Settings::values.use_multi_core.SetValue(false);
    Core::System system;
    system.Initialize();
    Kernel::KProcess process(system.Kernel());
    SCOPE_EXIT { system.Kernel().UnregisterKernelObject(&process); };
    auto& cpu = process.GetMemory();
    auto& table = process.GetPageTable().GetImpl();
    table.Resize(32, 12);
    cpu.SetCurrentPageTable(process);
    constexpr u64 phys = 0x80000, guest = 0x200000, dev = 0x70000;
    constexpr u32 extent = 0x4000;
    system.DeviceMemory().buffer.ClearBackingRegion(phys, extent, 0);
    cpu.MapMemoryRegion(table, Common::ProcessAddress{guest}, extent,
                        Common::PhysicalAddress{Core::DramMemoryMap::Base + phys},
                        Common::MemoryPermission::ReadWrite, false);
    Tegra::MaxwellDeviceMemoryManager manager(system.DeviceMemory());
    manager.Map(dev, guest, extent, manager.RegisterProcess(&cpu));
    Tegra::MemoryManager address_space(system, manager);
    FixtureRuntime runtime;
    runtime.host_reads_need_barrier = true;
    auto cache = std::make_unique<NativeFixtureCache>(manager, runtime);
    cache->SetAddressSpace(address_space);
    const auto [buffer, offset] = cache->ObtainCPUBuffer(
        dev, extent, VideoCommon::ObtainBufferSynchronize::FullSynchronize,
        VideoCommon::ObtainBufferOperation::MarkAsWritten);
    std::fill_n(buffer->bytes.begin() + offset, extent, u8{0x5a});

    SECTION("a CPU read's flush") {
        cache->DownloadMemory(dev, extent);
    }
    SECTION("a fence download") {
        cache->CommitAsyncFlushes();
        REQUIRE(runtime.allocation_ids.size() == 1);
        cache->PopAsyncFlushes();
    }
    SECTION("an evicted buffer's download") {
        runtime.report_memory_usage = true;
        runtime.device_memory_usage = u64{2} << 30;
        cache->EnableChannelState();
        for (int frame = 0; frame <= 61; ++frame) {
            cache->TickFrame();
        }
        REQUIRE(runtime.finishes == 1);
    }
    std::vector<u8> bytes(extent);
    manager.ReadBlockUnsafe(dev, bytes.data(), bytes.size());
    CHECK(std::ranges::all_of(bytes, [](u8 value) { return value == 0x5a; }));
    CHECK(runtime.host_invisible.empty());
    CHECK_FALSE(runtime.out_of_bounds);
}

TEST_CASE("BufferCache: DMAClear writes every mapped device run and skips the hole",
          "[video_core][buffer_cache][dma_clear]") {
    Core::System system;
    Tegra::GPU gpu(system, false, false);
    BindingRasterizer rasterizer(gpu);
    Core::DeviceMemory physical;
    Tegra::MaxwellDeviceMemoryManager manager(physical);
    Tegra::MemoryManager address_space(system, manager);
    address_space.BindRasterizer(&rasterizer);
    FixtureRuntime runtime;
    auto cache = std::make_unique<NativeFixtureCache>(manager, runtime);
    cache->SetAddressSpace(address_space);
    cache->EnableChannelState();

    constexpr GPUVAddr first_gpu = 0x100000, second_gpu = 0x300000;
    constexpr DAddr first_dev = 0x40000, second_dev = 0x80000;
    constexpr u64 first_size = 0x10000, second_size = 0x20000;
    address_space.Map(first_gpu, first_dev, first_size);
    address_space.Map(second_gpu, second_dev, second_size);

    cache->Obtain(first_dev, first_size);
    cache->Obtain(second_dev, second_size);
    FixtureBuffer* first = cache->Obtain(first_dev, first_size);
    FixtureBuffer* second = cache->Obtain(second_dev, second_size);
    std::fill(first->bytes.begin(), first->bytes.end(), 0xAA);
    std::fill(second->bytes.begin(), second->bytes.end(), 0xBB);

    constexpr u64 span = second_gpu + second_size - first_gpu;
    CHECK(cache->DMAClear(first_gpu, span / sizeof(u32), 0));
    CHECK(std::ranges::all_of(first->bytes, [](u8 v) { return v == 0; }));
    CHECK(std::ranges::all_of(second->bytes, [](u8 v) { return v == 0; }));

    runtime.noncoherent_uploads = true;
    SECTION("unaligned fills preserve neighbours around an aligned middle") {
        for (const u32 start : {1U, 2U, 3U, 5U, 6U, 7U}) {
            std::fill(first->bytes.begin(), first->bytes.end(), 0xCC);
            const size_t copies_before = runtime.copied.size();
            REQUIRE(cache->DMAClear(first_gpu + start, 3, 0x76543210));
            CHECK(runtime.copied.size() - copies_before == 2);
            constexpr std::array<u8, 4> bytes{0x10, 0x32, 0x54, 0x76};
            const auto offset = first->Offset(first_dev + start);
            CHECK(first->bytes[offset - 1] == 0xCC);
            for (u32 i = 0; i < 12; ++i) {
                CHECK(first->bytes[offset + i] == bytes[i % 4]);
            }
            CHECK(first->bytes[offset + 12] == 0xCC);
        }
    }
    SECTION("disjoint device runs split a patterned word after its first byte") {
        address_space.Map(first_gpu + first_size, second_dev, second_size);
        for (const u32 words : {1U, 3U}) {
            std::fill(first->bytes.begin(), first->bytes.end(), 0xAA);
            std::fill(second->bytes.begin(), second->bytes.end(), 0xBB);
            runtime.defer_copy_exec = words == 1;
            if (runtime.defer_copy_exec) {
                auto earlier = std::make_shared<FixtureBuffer>(3);
                std::fill(earlier->bytes.begin(), earlier->bytes.end(), u8{0x5C});
                const VideoCommon::BufferCopy write{0, second->Offset(second_dev), 3};
                runtime.CopyBuffer(*second, earlier, std::span{&write, 1}, true);
            }
            const size_t copies_before = runtime.copied.size();
            REQUIRE(cache->DMAClear(first_gpu + first_size - 1, words, 0x76543210));
            CHECK(runtime.copied.size() - copies_before == 2);
            CHECK(runtime.empty_clears == 0);
            runtime.RunPendingCopies();
            CHECK(first->bytes[first->Offset(first_dev + first_size - 2)] == 0xAA);
            CHECK(first->bytes[first->Offset(first_dev + first_size - 1)] == 0x10);
            constexpr std::array<u8, 4> expected{0x32, 0x54, 0x76, 0x10};
            for (u32 i = 0; i < 4 * words - 1; ++i) {
                CHECK(second->bytes[second->Offset(second_dev + i)] == expected[i % 4]);
            }
            CHECK(second->bytes[second->Offset(second_dev + 4 * words - 1)] == 0xBB);
        }
    }

    FixtureBuffer* third = cache->Obtain(first_dev, first_size);
    std::fill(third->bytes.begin(), third->bytes.end(), 0xCC);
    CHECK_FALSE(cache->DMAClear(0x200000, 0x1000, 0));
    CHECK(std::ranges::all_of(third->bytes, [](u8 v) { return v == 0xCC; }));
}

TEST_CASE("BufferCache: DMACopy reports the destination spans the copy lands GPU-written",
          "[video_core][buffer_cache][dma_copy]") {
    const bool old_multi_core = Settings::values.use_multi_core.GetValue();
    const auto old_fence = Settings::values.gpu_fence_behavior.GetValue();
    SCOPE_EXIT {
        Settings::values.use_multi_core.SetValue(old_multi_core);
        Settings::values.gpu_fence_behavior.SetValue(old_fence);
    };
    Settings::values.use_multi_core.SetValue(false);
    Settings::values.gpu_fence_behavior.SetValue(Settings::GpuFenceBehavior::Balanced);
    Core::System system;
    system.Initialize();
    Kernel::KProcess process(system.Kernel());
    SCOPE_EXIT {
        system.Kernel().UnregisterKernelObject(&process);
    };
    auto& cpu = process.GetMemory();
    auto& table = process.GetPageTable().GetImpl();
    table.Resize(32, 12);
    cpu.SetCurrentPageTable(process);
    constexpr u64 phys = 0x80000, guest = 0x200000, src_dev = 0x40000, dst_dev = 0x80000,
                    extent = 0x10000;
    system.DeviceMemory().buffer.ClearBackingRegion(phys, 6 * extent, 0);
    cpu.MapMemoryRegion(table, Common::ProcessAddress{guest}, 6 * extent,
                        Common::PhysicalAddress{Core::DramMemoryMap::Base + phys},
                        Common::MemoryPermission::ReadWrite, false);
    Tegra::MaxwellDeviceMemoryManager manager(system.DeviceMemory());
    const auto asid = manager.RegisterProcess(&cpu);
    manager.Map(src_dev, guest, 6 * extent, asid);
    Tegra::GPU gpu(system, false, false);
    BindingRasterizer rasterizer(gpu);
    Tegra::MemoryManager address_space(system, manager);
    address_space.BindRasterizer(&rasterizer);
    FixtureRuntime runtime;
    auto cache = std::make_unique<NativeFixtureCache>(manager, runtime);
    cache->SetAddressSpace(address_space);
    cache->EnableChannelState();

    constexpr GPUVAddr src_gpu = 0x100000, dst_gpu = 0x300000;
    address_space.Map(src_gpu, src_dev, extent);
    address_space.Map(dst_gpu, dst_dev, extent);

    const bool old_ampere = Tegra::g_nx2_ampere.load();
    SCOPE_EXIT {
        Tegra::g_nx2_ampere.store(old_ampere);
    };
    Tegra::g_nx2_ampere.store(true);
    constexpr u64 nx2_page = (dst_dev + 0x2000) >> Tegra::Nx2WrittenPageBits;
    auto& nx2_word = Tegra::g_nx2_gpu_written_pages[nx2_page / 64];
    const u64 nx2_bit = u64{1} << (nx2_page % 64);
    nx2_word.fetch_and(~nx2_bit);
    SCOPE_EXIT {
        nx2_word.fetch_and(~nx2_bit);
    };

    std::vector<u8> payload(extent, 0xAA);
    manager.WriteBlockUnsafe(src_dev, payload.data(), payload.size());
    cache->Obtain(src_dev, extent);
    cache->Obtain(dst_dev, extent);
    cache->ObtainWritten(src_dev + 0x2000, 0x1000);
    cache->NoteCpuRead(dst_dev + 0x2000, 0x1000);

    boost::container::small_vector<std::pair<DAddr, size_t>, 4> written;
    CHECK(cache->DMACopy(src_gpu, dst_gpu, extent, &written));

    CHECK(runtime.finishes == 1);
    REQUIRE(written.size() == 1);
    CHECK(written[0] == std::pair<DAddr, size_t>{dst_dev + 0x2000, 0x1000});
    std::vector<u8> out(extent);
    manager.ReadBlockUnsafe(dst_dev, out.data(), out.size());
    CHECK(std::ranges::all_of(out, [](u8 v) { return v == 0xAA; }));
    CHECK(cache->IsRegionGpuModified(dst_dev + 0x2000, 0x1000));
    CHECK_FALSE(cache->IsRegionGpuModified(dst_dev, 0x1000));
    CHECK((nx2_word.load() & nx2_bit) != 0);

    written.clear();
    CHECK(cache->DMACopy(src_gpu, dst_gpu, 0x1000, &written));
    CHECK(written.empty());
}

TEST_CASE("BufferCache: DMACopy covers every mapped run and zero-fills source holes",
          "[video_core][buffer_cache][dma_copy]") {
    const bool old_multi_core = Settings::values.use_multi_core.GetValue();
    SCOPE_EXIT {
        Settings::values.use_multi_core.SetValue(old_multi_core);
    };
    Settings::values.use_multi_core.SetValue(false);
    Core::System system;
    system.Initialize();
    Kernel::KProcess process(system.Kernel());
    SCOPE_EXIT {
        system.Kernel().UnregisterKernelObject(&process);
    };
    auto& cpu = process.GetMemory();
    auto& table = process.GetPageTable().GetImpl();
    table.Resize(32, 12);
    cpu.SetCurrentPageTable(process);
    constexpr u64 phys = 0x80000, guest = 0x200000, src_dev_a = 0x40000, src_dev_b = 0x80000,
                    dst_dev = 0xA0000, extent = 0x10000;
    system.DeviceMemory().buffer.ClearBackingRegion(phys, 0x200000, 0);
    cpu.MapMemoryRegion(table, Common::ProcessAddress{guest}, 0x200000,
                        Common::PhysicalAddress{Core::DramMemoryMap::Base + phys},
                        Common::MemoryPermission::ReadWrite, false);
    Tegra::MaxwellDeviceMemoryManager manager(system.DeviceMemory());
    const auto asid = manager.RegisterProcess(&cpu);
    manager.Map(src_dev_a, guest, 0x200000, asid);
    Tegra::GPU gpu(system, false, false);
    BindingRasterizer rasterizer(gpu);
    Tegra::MemoryManager address_space(system, manager);
    address_space.BindRasterizer(&rasterizer);
    FixtureRuntime runtime;
    auto cache = std::make_unique<NativeFixtureCache>(manager, runtime);
    cache->SetAddressSpace(address_space);
    cache->EnableChannelState();

    constexpr GPUVAddr src_gpu = 0x100000, dst_gpu = 0x300000;
    constexpr u64 page = 0x1000;
    address_space.Map(src_gpu, src_dev_a, page, Tegra::PTEKind::PITCH, false);
    address_space.Map(src_gpu + 2 * page, src_dev_b, page, Tegra::PTEKind::PITCH, false);
    address_space.Map(dst_gpu, dst_dev, 3 * page, Tegra::PTEKind::PITCH, false);

    std::vector<u8> first(page, 0xAA), second(page, 0xBB);
    manager.WriteBlockUnsafe(src_dev_a, first.data(), page);
    manager.WriteBlockUnsafe(src_dev_b, second.data(), page);
    cache->Obtain(src_dev_a, page);
    cache->Obtain(src_dev_b, page);
    FixtureBuffer* dst = cache->Obtain(dst_dev, 3 * page);
    std::fill(dst->bytes.begin(), dst->bytes.end(), 0xFF);

    boost::container::small_vector<std::pair<DAddr, size_t>, 4> written;
    boost::container::small_vector<Tegra::MemoryManager::SubmappedCopyPiece, 32> pieces;
    CHECK(cache->DMACopy(src_gpu, dst_gpu, 3 * page, &written, &pieces));
    REQUIRE(pieces.size() == 3);
    CHECK(pieces[0].src_mapped);
    CHECK(pieces[0].src_dev == src_dev_a);
    CHECK(pieces[0].dst_dev == dst_dev);
    CHECK(pieces[0].offset == 0);
    CHECK(pieces[0].size == page);
    CHECK_FALSE(pieces[1].src_mapped);
    CHECK(pieces[1].dst_dev == dst_dev + page);
    CHECK(pieces[1].offset == page);
    CHECK(pieces[1].size == page);
    CHECK(pieces[2].src_mapped);
    CHECK(pieces[2].src_dev == src_dev_b);
    CHECK(pieces[2].dst_dev == dst_dev + 2 * page);

    std::vector<u8> out(3 * page);
    manager.ReadBlockUnsafe(dst_dev, out.data(), out.size());
    CHECK(std::ranges::all_of(out.begin(), out.begin() + page, [](u8 v) { return v == 0xAA; }));
    CHECK(std::ranges::all_of(out.begin() + page, out.begin() + 2 * page,
                              [](u8 v) { return v == 0; }));
    CHECK(std::ranges::all_of(out.begin() + 2 * page, out.end(),
                              [](u8 v) { return v == 0xBB; }));
    u64 src_copies = 0;
    for (const auto& [src_cpu, src_offset] : runtime.copied) {
        if (src_cpu == src_dev_a || src_cpu == src_dev_b) {
            ++src_copies;
        }
    }
    CHECK(src_copies == 2);
    CHECK_FALSE(runtime.out_of_bounds);

    runtime.copied.clear();
    constexpr GPUVAddr src_gpu2 = 0x400000, dst_gpu2 = 0x600000;
    constexpr DAddr low_dst = 0x100000, src_dev_c = 0x220000;
    constexpr u64 hole = 0x110000;
    address_space.Map(src_gpu2 + hole, src_dev_c, page, Tegra::PTEKind::PITCH, false);
    address_space.Map(dst_gpu2, low_dst, hole + page, Tegra::PTEKind::PITCH, false);
    cache->Obtain(src_dev_c, page);
    cache->Obtain(low_dst, hole + page);
    cache->ObtainWritten(0, page);
    runtime.copied.clear();
    CHECK(cache->DMACopy(src_gpu2, dst_gpu2, hole + page, nullptr));
    CHECK_FALSE(cache->IsRegionGpuModified(low_dst, page));
    const auto copies_from = [&runtime](u64 cpu_addr) {
        return std::ranges::count_if(runtime.copied, [cpu_addr](const auto& op) {
            return op.first == cpu_addr;
        });
    };
    CHECK(copies_from(src_dev_c) == 1);
    CHECK(copies_from(0) == 3);
    CHECK(runtime.copied.size() == 4);
    CHECK_FALSE(runtime.out_of_bounds);
}

TEST_CASE("BufferCache: DMACopy snapshots overlapping source and destination",
          "[video_core][buffer_cache][dma_copy]") {
    const bool old_multi_core = Settings::values.use_multi_core.GetValue();
    SCOPE_EXIT {
        Settings::values.use_multi_core.SetValue(old_multi_core);
    };
    Settings::values.use_multi_core.SetValue(false);
    Core::System system;
    system.Initialize();
    Kernel::KProcess process(system.Kernel());
    SCOPE_EXIT {
        system.Kernel().UnregisterKernelObject(&process);
    };
    auto& cpu = process.GetMemory();
    auto& table = process.GetPageTable().GetImpl();
    table.Resize(32, 12);
    cpu.SetCurrentPageTable(process);
    constexpr u64 phys = 0x80000, guest = 0x200000, base_dev = 0x40000, extent = 0x8000;
    system.DeviceMemory().buffer.ClearBackingRegion(phys, 4 * extent, 0);
    cpu.MapMemoryRegion(table, Common::ProcessAddress{guest}, 4 * extent,
                        Common::PhysicalAddress{Core::DramMemoryMap::Base + phys},
                        Common::MemoryPermission::ReadWrite, false);
    Tegra::MaxwellDeviceMemoryManager manager(system.DeviceMemory());
    const auto asid = manager.RegisterProcess(&cpu);
    manager.Map(base_dev, guest, 4 * extent, asid);
    Tegra::GPU gpu(system, false, false);
    BindingRasterizer rasterizer(gpu);
    Tegra::MemoryManager address_space(system, manager);
    address_space.BindRasterizer(&rasterizer);
    FixtureRuntime runtime;
    auto cache = std::make_unique<NativeFixtureCache>(manager, runtime);
    cache->SetAddressSpace(address_space);
    cache->EnableChannelState();

    constexpr GPUVAddr src_gpu = 0x100000, dst_gpu = 0x300000, fill_gpu = 0x500000;
    constexpr u64 shift = 0x4000, hole = 0x2000;
    address_space.Map(src_gpu, base_dev, extent - hole, Tegra::PTEKind::PITCH, false);
    address_space.Map(dst_gpu, base_dev + shift, extent, Tegra::PTEKind::PITCH, false);
    address_space.Map(fill_gpu, base_dev, extent, Tegra::PTEKind::PITCH, false);

    std::vector<u8> payload(extent);
    for (u64 i = 0; i < extent; ++i) {
        payload[i] = static_cast<u8>(i % 251);
    }
    manager.WriteBlockUnsafe(base_dev, payload.data(), payload.size());
    FixtureBuffer* src_buf = cache->Obtain(base_dev, extent);
    FixtureBuffer* dst_buf = cache->Obtain(base_dev + shift, extent);

    CHECK(cache->DMACopy(fill_gpu, dst_gpu, extent, nullptr));
    runtime.copied.clear();
    src_buf->marked.clear();
    CHECK(cache->DMACopy(src_gpu, dst_gpu, extent, nullptr));

    const auto stage_copies = std::ranges::count_if(
        runtime.copied, [](const auto& op) { return op.first == 0; });
    CHECK(runtime.copied.size() == 2);
    CHECK(stage_copies == 1);
    CHECK(src_buf->marked.size() == 3);
    const u64 dst_off = base_dev + shift - dst_buf->CpuAddr();
    CHECK(std::all_of(dst_buf->bytes.begin() + dst_off + extent - hole,
                      dst_buf->bytes.begin() + dst_off + extent,
                      [](u8 v) { return v == 0; }));

    std::vector<u8> expected(payload.begin(), payload.begin() + shift);
    expected.insert(expected.end(), payload.begin(), payload.begin() + hole);
    expected.resize(extent, 0);
    std::vector<u8> out(extent);
    manager.ReadBlockUnsafe(base_dev + shift, out.data(), out.size());
    CHECK(out == expected);
    CHECK(std::ranges::any_of(runtime.copied,
                              [](const auto& op) { return op.first == 0; }));
    CHECK_FALSE(runtime.out_of_bounds);
}

TEST_CASE("BufferCache: DMACopy snapshots when a later source overlaps an earlier destination",
          "[video_core][buffer_cache][dma_copy]") {
    const bool old_multi_core = Settings::values.use_multi_core.GetValue();
    SCOPE_EXIT {
        Settings::values.use_multi_core.SetValue(old_multi_core);
    };
    Settings::values.use_multi_core.SetValue(false);
    Core::System system;
    system.Initialize();
    Kernel::KProcess process(system.Kernel());
    SCOPE_EXIT {
        system.Kernel().UnregisterKernelObject(&process);
    };
    auto& cpu = process.GetMemory();
    auto& table = process.GetPageTable().GetImpl();
    table.Resize(32, 12);
    cpu.SetCurrentPageTable(process);
    constexpr u64 phys = 0x80000, guest = 0x200000, extent = 0x8000;
    constexpr DAddr src_dev_a = 0x50000, src_dev_b = 0x46000, dst_dev_a = 0x44000,
                    dst_dev_b = 0x60000;
    system.DeviceMemory().buffer.ClearBackingRegion(phys, 0x200000, 0);
    cpu.MapMemoryRegion(table, Common::ProcessAddress{guest}, 0x200000,
                        Common::PhysicalAddress{Core::DramMemoryMap::Base + phys},
                        Common::MemoryPermission::ReadWrite, false);
    Tegra::MaxwellDeviceMemoryManager manager(system.DeviceMemory());
    const auto asid = manager.RegisterProcess(&cpu);
    manager.Map(0x40000, guest, 0x200000, asid);
    Tegra::GPU gpu(system, false, false);
    BindingRasterizer rasterizer(gpu);
    Tegra::MemoryManager address_space(system, manager);
    address_space.BindRasterizer(&rasterizer);
    FixtureRuntime runtime;
    auto cache = std::make_unique<NativeFixtureCache>(manager, runtime);
    cache->SetAddressSpace(address_space);
    cache->EnableChannelState();

    constexpr GPUVAddr src_gpu = 0x100000, dst_gpu = 0x300000;
    address_space.Map(src_gpu, src_dev_a, extent / 2, Tegra::PTEKind::PITCH, false);
    address_space.Map(src_gpu + extent / 2, src_dev_b, extent / 2, Tegra::PTEKind::PITCH,
                      false);
    address_space.Map(dst_gpu, dst_dev_a, extent / 2, Tegra::PTEKind::PITCH, false);
    address_space.Map(dst_gpu + extent / 2, dst_dev_b, extent / 2, Tegra::PTEKind::PITCH,
                      false);

    std::vector<u8> payload_a(extent / 2), payload_b(extent / 2);
    for (u64 i = 0; i < extent / 2; ++i) {
        payload_a[i] = static_cast<u8>(i % 251);
        payload_b[i] = static_cast<u8>((i * 7 + 3) % 251);
    }
    manager.WriteBlockUnsafe(src_dev_a, payload_a.data(), payload_a.size());
    manager.WriteBlockUnsafe(src_dev_b, payload_b.data(), payload_b.size());
    cache->Obtain(src_dev_a, extent / 2);
    cache->Obtain(src_dev_b, extent / 2);
    cache->Obtain(dst_dev_a, extent / 2);
    cache->Obtain(dst_dev_b, extent / 2);
    runtime.copied.clear();

    CHECK(cache->DMACopy(src_gpu, dst_gpu, extent, nullptr));

    const auto copies_from = [&runtime](u64 cpu_addr) {
        return std::ranges::count_if(runtime.copied, [cpu_addr](const auto& op) {
            return op.first == cpu_addr;
        });
    };
    CHECK(copies_from(src_dev_a) == 1);
    std::vector<u8> out_a(extent / 2), out_b(extent / 2);
    manager.ReadBlockUnsafe(dst_dev_a, out_a.data(), out_a.size());
    manager.ReadBlockUnsafe(dst_dev_b, out_b.data(), out_b.size());
    CHECK(out_a == payload_a);
    CHECK(out_b == payload_b);
    CHECK_FALSE(runtime.out_of_bounds);
}

TEST_CASE("BufferCache: DMACopy rejects unmapped and untracked requests without bookkeeping",
          "[video_core][buffer_cache][dma_copy]") {
    Core::System system;
    Tegra::GPU gpu(system, false, false);
    BindingRasterizer rasterizer(gpu);
    Core::DeviceMemory physical;
    Tegra::MaxwellDeviceMemoryManager manager(physical);
    Tegra::MemoryManager address_space(system, manager);
    address_space.BindRasterizer(&rasterizer);
    FixtureRuntime runtime;
    auto cache = std::make_unique<NativeFixtureCache>(manager, runtime);
    cache->SetAddressSpace(address_space);
    cache->EnableChannelState();

    constexpr GPUVAddr src_gpu = 0x100000, dst_gpu = 0x300000;
    constexpr DAddr src_dev = 0x40000, dst_dev = 0x80000;
    constexpr u64 extent = 0x1000;
    address_space.Map(src_gpu, src_dev, extent, Tegra::PTEKind::PITCH, false);
    address_space.Map(dst_gpu, dst_dev, extent, Tegra::PTEKind::PITCH, false);

    CHECK_FALSE(cache->DMACopy(src_gpu, 0x500000, extent, nullptr));
    CHECK_FALSE(cache->DMACopy(0x500000, dst_gpu, extent, nullptr));
    CHECK_FALSE(cache->DMACopy(src_gpu, dst_gpu, extent, nullptr));

    FixtureBuffer* dst = cache->Obtain(dst_dev, extent);
    std::fill(dst->bytes.begin(), dst->bytes.end(), 0x77);
    CHECK(cache->DMACopy(src_gpu, dst_gpu, extent, nullptr));
    dst = cache->Obtain(dst_dev, extent);
    CHECK(std::ranges::all_of(dst->bytes.begin(), dst->bytes.begin() + extent,
                              [](u8 v) { return v == 0; }));
    CHECK_FALSE(runtime.out_of_bounds);
}

TEST_CASE("BufferCache: ObtainIndirectBuffer rejects unmapped and misaligned ranges",
          "[video_core][buffer_cache][indirect_buffer]") {
    const bool old_multi_core = Settings::values.use_multi_core.GetValue();
    SCOPE_EXIT {
        Settings::values.use_multi_core.SetValue(old_multi_core);
    };
    Settings::values.use_multi_core.SetValue(false);
    Core::System system;
    system.Initialize();
    Kernel::KProcess process(system.Kernel());
    SCOPE_EXIT {
        system.Kernel().UnregisterKernelObject(&process);
    };
    auto& cpu = process.GetMemory();
    auto& table = process.GetPageTable().GetImpl();
    table.Resize(32, 12);
    cpu.SetCurrentPageTable(process);
    constexpr u64 phys = 0x80000, guest = 0x200000, dev = 0x40000, page = 0x1000;
    system.DeviceMemory().buffer.ClearBackingRegion(phys, 2 * page, 0);
    cpu.MapMemoryRegion(table, Common::ProcessAddress{guest}, 2 * page,
                        Common::PhysicalAddress{Core::DramMemoryMap::Base + phys},
                        Common::MemoryPermission::ReadWrite, false);
    Tegra::MaxwellDeviceMemoryManager manager(system.DeviceMemory());
    const auto asid = manager.RegisterProcess(&cpu);
    manager.Map(dev, guest, 2 * page, asid);
    Tegra::GPU gpu(system, false, false);
    BindingRasterizer rasterizer(gpu);
    Tegra::MemoryManager address_space(system, manager);
    address_space.BindRasterizer(&rasterizer);
    FixtureRuntime runtime;
    auto cache = std::make_unique<NativeFixtureCache>(manager, runtime);
    cache->SetAddressSpace(address_space);
    cache->EnableChannelState();

    constexpr GPUVAddr args_gpu = 0x100000;
    address_space.Map(args_gpu, dev, page, Tegra::PTEKind::PITCH, false);

    CHECK_FALSE(VideoCommon::ObtainIndirectBuffer(*cache, 0x500000).has_value());
    CHECK_FALSE(VideoCommon::ObtainIndirectBuffer(*cache, args_gpu + 2).has_value());

    const auto indirect = VideoCommon::ObtainIndirectBuffer(*cache, args_gpu);
    REQUIRE(indirect.has_value());
    CHECK(indirect->second % sizeof(u32) == 0);
    CHECK(indirect->first->SizeBytes() >= indirect->second + 12);

    cache->ObtainWritten(dev, page);
    const auto again = VideoCommon::ObtainIndirectBuffer(*cache, args_gpu);
    REQUIRE(again.has_value());
    CHECK(cache->IsRegionGpuModified(dev, 12));

    constexpr GPUVAddr crossing = args_gpu + page - 4;
    CHECK_FALSE(VideoCommon::ObtainIndirectBuffer(*cache, crossing).has_value());

    address_space.Map(args_gpu + page, dev + page, page, Tegra::PTEKind::PITCH, false);
    const auto contiguous = VideoCommon::ObtainIndirectBuffer(*cache, crossing);
    REQUIRE(contiguous.has_value());
    CHECK(contiguous->second % sizeof(u32) == 0);
    CHECK(contiguous->first->SizeBytes() >=
          static_cast<u64>(contiguous->second) + 12);

    const std::array<u8, 12> args{4, 3, 2, 1, 8, 7, 6, 5, 12, 11, 10, 9};
    manager.WriteBlockUnsafe(dev + page - 4, args.data(), args.size());
    cache->WriteMemory(dev + page - 4, 12);
    const auto with_args = VideoCommon::ObtainIndirectBuffer(*cache, crossing);
    REQUIRE(with_args.has_value());
    CHECK(std::equal(args.begin(), args.end(),
                     with_args->first->bytes.begin() + with_args->second));

    address_space.Map(args_gpu + page, dev + 0x8000, page, Tegra::PTEKind::PITCH, false);
    CHECK_FALSE(VideoCommon::ObtainIndirectBuffer(*cache, crossing).has_value());

    CHECK_FALSE(VideoCommon::ObtainIndirectBuffer(*cache, args_gpu + 2).has_value());
}

TEST_CASE("BufferCache: DMACopy keeps deferred staging alive past the last recorded copy",
          "[video_core][buffer_cache][dma_copy]") {
    const bool old_multi_core = Settings::values.use_multi_core.GetValue();
    SCOPE_EXIT {
        Settings::values.use_multi_core.SetValue(old_multi_core);
    };
    Settings::values.use_multi_core.SetValue(false);
    Core::System system;
    system.Initialize();
    Kernel::KProcess process(system.Kernel());
    SCOPE_EXIT {
        system.Kernel().UnregisterKernelObject(&process);
    };
    auto& cpu = process.GetMemory();
    auto& table = process.GetPageTable().GetImpl();
    table.Resize(32, 12);
    cpu.SetCurrentPageTable(process);
    constexpr u64 phys = 0x80000, guest = 0x200000, base_dev = 0x40000, extent = 0x4000;
    system.DeviceMemory().buffer.ClearBackingRegion(phys, 4 * extent, 0);
    cpu.MapMemoryRegion(table, Common::ProcessAddress{guest}, 4 * extent,
                        Common::PhysicalAddress{Core::DramMemoryMap::Base + phys},
                        Common::MemoryPermission::ReadWrite, false);
    Tegra::MaxwellDeviceMemoryManager manager(system.DeviceMemory());
    const auto asid = manager.RegisterProcess(&cpu);
    manager.Map(base_dev, guest, 4 * extent, asid);
    Tegra::GPU gpu(system, false, false);
    BindingRasterizer rasterizer(gpu);
    Tegra::MemoryManager address_space(system, manager);
    address_space.BindRasterizer(&rasterizer);
    FixtureRuntime runtime;
    auto cache = std::make_unique<NativeFixtureCache>(manager, runtime);
    cache->SetAddressSpace(address_space);
    cache->EnableChannelState();

    constexpr GPUVAddr src_gpu = 0x100000, dst_gpu = 0x300000;
    address_space.Map(src_gpu, base_dev, extent, Tegra::PTEKind::PITCH, false);
    address_space.Map(dst_gpu, base_dev + 0x1000, extent, Tegra::PTEKind::PITCH, false);
    cache->Obtain(base_dev, 2 * extent);
    runtime.current_tick = 7;

    CHECK(cache->DMACopy(src_gpu, dst_gpu, extent, nullptr));

    REQUIRE(runtime.deferred_stages.size() == 1);
    REQUIRE(runtime.freed_ids.size() == 1);
    CHECK(runtime.finishes == 0);

    auto second = runtime.DownloadStagingBuffer(0x1000, true);
    CHECK(runtime.allocation_ids.back() == 1);
    runtime.FreeDeferredStagingBuffer(second);
    runtime.gpu_tick = 7;
    auto third = runtime.DownloadStagingBuffer(0x1000, true);
    CHECK(runtime.allocation_ids.back() == 0);
    runtime.FreeDeferredStagingBuffer(third);
}

TEST_CASE("BufferCache: DMACopy zero-fills hole pieces without touching unaligned neighbours",
          "[video_core][buffer_cache][dma_copy]") {
    const bool old_multi_core = Settings::values.use_multi_core.GetValue();
    SCOPE_EXIT {
        Settings::values.use_multi_core.SetValue(old_multi_core);
    };
    Settings::values.use_multi_core.SetValue(false);
    Core::System system;
    system.Initialize();
    Kernel::KProcess process(system.Kernel());
    SCOPE_EXIT {
        system.Kernel().UnregisterKernelObject(&process);
    };
    auto& cpu = process.GetMemory();
    auto& table = process.GetPageTable().GetImpl();
    table.Resize(32, 12);
    cpu.SetCurrentPageTable(process);
    constexpr u64 phys = 0x80000, guest = 0x200000, dst_dev = 0x2000, page = 0x1000;
    system.DeviceMemory().buffer.ClearBackingRegion(phys, 0x100000, 0);
    cpu.MapMemoryRegion(table, Common::ProcessAddress{guest}, 0x100000,
                        Common::PhysicalAddress{Core::DramMemoryMap::Base + phys},
                        Common::MemoryPermission::ReadWrite, false);
    Tegra::MaxwellDeviceMemoryManager manager(system.DeviceMemory());
    const auto asid = manager.RegisterProcess(&cpu);
    manager.Map(0x1000, guest, 0x100000, asid);
    Tegra::GPU gpu(system, false, false);
    BindingRasterizer rasterizer(gpu);
    Tegra::MemoryManager address_space(system, manager);
    address_space.BindRasterizer(&rasterizer);
    FixtureRuntime runtime;
    auto cache = std::make_unique<NativeFixtureCache>(manager, runtime);
    cache->SetAddressSpace(address_space);
    cache->EnableChannelState();

    FixtureBuffer* dst = cache->Obtain(dst_dev, 0x4000);
    REQUIRE(dst != nullptr);
    std::fill(dst->bytes.begin(), dst->bytes.end(), 0xEE);
    const u64 dst_off = dst_dev - dst->CpuAddr();

    constexpr GPUVAddr src_gpu = 0x100000, dst_gpu = 0x300000;
    address_space.Map(dst_gpu, dst_dev, 2 * page, Tegra::PTEKind::PITCH, false);
    runtime.defer_copy_exec = true;
    const auto guest_bytes = [&](DAddr dev, size_t size) {
        std::vector<u8> out(size, 0xCC);
        manager.ReadBlockUnsafe(dev, out.data(), size);
        return out;
    };

    SECTION("unaliased hole piece with an unaligned tail") {
        std::vector<u8> payload(2 * page, 0x77);
        manager.WriteBlockUnsafe(dst_dev, payload.data(), payload.size());
        CHECK(cache->DMACopy(src_gpu, dst_gpu, page + 3, nullptr));
        runtime.RunPendingCopies();
        CHECK(std::all_of(dst->bytes.begin() + dst_off, dst->bytes.begin() + dst_off + page + 3,
                          [](u8 v) { return v == 0; }));
        CHECK(dst->bytes[dst_off - 1] == 0xEE);
        CHECK(dst->bytes[dst_off + page + 3] == 0x77);
        CHECK(dst->bytes[dst_off + page + 4] == 0x77);
        const auto guest_copy = guest_bytes(dst_dev, page + 8);
        CHECK(std::all_of(guest_copy.begin(), guest_copy.begin() + page + 3,
                          [](u8 v) { return v == 0; }));
        CHECK(guest_copy[page + 3] == 0x77);
        CHECK(guest_copy[page + 4] == 0x77);
        CHECK(guest_copy[page + 5] == 0x77);
    }
    SECTION("unaligned hole tail next to an aliased copy") {
        address_space.Map(src_gpu, dst_dev, page, Tegra::PTEKind::PITCH, false);
        runtime.current_tick = 5;
        std::vector<u8> payload(2 * page, 0x5A);
        manager.WriteBlockUnsafe(dst_dev, payload.data(), payload.size());
        CHECK(cache->DMACopy(src_gpu, dst_gpu, page + 3, nullptr));
        runtime.RunPendingCopies();
        CHECK(std::all_of(dst->bytes.begin() + dst_off,
                          dst->bytes.begin() + dst_off + page,
                          [](u8 v) { return v == 0x5A; }));
        CHECK(std::all_of(dst->bytes.begin() + dst_off + page,
                          dst->bytes.begin() + dst_off + page + 3,
                          [](u8 v) { return v == 0; }));
        CHECK(dst->bytes[dst_off + page + 3] == 0x5A);
        CHECK(dst->bytes[dst_off + page + 4] == 0x5A);
        CHECK(std::ranges::any_of(runtime.copied, [](const auto& op) { return op.first == 0; }));
        const auto guest_copy = guest_bytes(dst_dev, page + 8);
        CHECK(std::all_of(guest_copy.begin(), guest_copy.begin() + page,
                          [](u8 v) { return v == 0x5A; }));
        CHECK(std::all_of(guest_copy.begin() + page, guest_copy.begin() + page + 3,
                          [](u8 v) { return v == 0; }));
        CHECK(guest_copy[page + 3] == 0x5A);
        REQUIRE(runtime.deferred_stages.size() == 1);
        CHECK(runtime.deferred_stages[0].last_use_tick == runtime.current_tick);
        CHECK_FALSE(runtime.IsFree(runtime.deferred_stages[0].last_use_tick));
    }
    SECTION("noncoherent upload mapping needs the stage flushed before the copy") {
        runtime.noncoherent_uploads = true;
        std::vector<u8> payload(2 * page, 0x77);
        manager.WriteBlockUnsafe(dst_dev, payload.data(), payload.size());
        CHECK(cache->DMACopy(src_gpu, dst_gpu, page + 3, nullptr));
        runtime.RunPendingCopies();
        CHECK(std::all_of(dst->bytes.begin() + dst_off, dst->bytes.begin() + dst_off + page + 3,
                          [](u8 v) { return v == 0; }));
        CHECK(dst->bytes[dst_off - 1] == 0xEE);
        CHECK(dst->bytes[dst_off + page + 3] == 0x77);
        const auto guest_copy = guest_bytes(dst_dev, page + 8);
        CHECK(std::all_of(guest_copy.begin(), guest_copy.begin() + page + 3,
                          [](u8 v) { return v == 0; }));
        CHECK(guest_copy[page + 3] == 0x77);
    }
    SECTION("unflushed stage contents never reach the GPU copy") {
        runtime.noncoherent_uploads = true;
        FixtureStage stage = runtime.UploadStagingBuffer(0x100);
        std::memset(stage.mapped_span.data(), 0x41, 0x100);
        const VideoCommon::BufferCopy copy{.src_offset = 0, .dst_offset = 0, .size = 0x100};
        runtime.CopyBuffer(*dst, *stage.buffer, std::span{&copy, 1}, true);
        runtime.RunPendingCopies();
        CHECK(std::all_of(dst->bytes.begin(), dst->bytes.begin() + 0x100,
                          [](u8 v) { return v == 0xCD; }));
        runtime.FlushStagingBuffer(stage);
        runtime.CopyBuffer(*dst, *stage.buffer, std::span{&copy, 1}, true);
        runtime.RunPendingCopies();
        CHECK(std::all_of(dst->bytes.begin(), dst->bytes.begin() + 0x100,
                          [](u8 v) { return v == 0x41; }));
    }
    SECTION("a hole clear stays ordered after an older pending dest write") {
        runtime.noncoherent_uploads = true;
        std::vector<u8> payload(2 * page, 0x77);
        manager.WriteBlockUnsafe(dst_dev, payload.data(), payload.size());
        auto earlier = std::make_shared<FixtureBuffer>(2 * page);
        std::fill(earlier->bytes.begin(), earlier->bytes.end(), u8{0x5C});
        const VideoCommon::BufferCopy stale_write{
            .src_offset = 0, .dst_offset = dst_off, .size = u32(page + 3)};
        runtime.CopyBuffer(*dst, earlier, std::span{&stale_write, 1}, true);
        CHECK(cache->DMACopy(src_gpu, dst_gpu, page + 3, nullptr));
        auto readback = std::make_shared<FixtureBuffer>(2 * page);
        const VideoCommon::BufferCopy read_copy{
            .src_offset = dst_off, .dst_offset = 0, .size = u32(page + 8)};
        runtime.CopyBuffer(*readback, *dst, std::span{&read_copy, 1}, true);
        runtime.RunPendingCopies();
        CHECK(std::all_of(readback->bytes.begin(), readback->bytes.begin() + page + 3,
                          [](u8 v) { return v == 0; }));
        CHECK(std::all_of(dst->bytes.begin() + dst_off, dst->bytes.begin() + dst_off + page + 3,
                          [](u8 v) { return v == 0; }));
        CHECK(dst->bytes[dst_off + page + 3] == 0x77);
    }
    CHECK_FALSE(runtime.out_of_bounds);
}

TEST_CASE("BufferCache: DMACopy snapshots guest writes when device ranges share DRAM backing",
          "[video_core][buffer_cache][dma_copy]") {
    const bool old_multi_core = Settings::values.use_multi_core.GetValue();
    SCOPE_EXIT {
        Settings::values.use_multi_core.SetValue(old_multi_core);
    };
    Settings::values.use_multi_core.SetValue(false);
    Core::System system;
    system.Initialize();
    Kernel::KProcess process(system.Kernel());
    SCOPE_EXIT {
        system.Kernel().UnregisterKernelObject(&process);
    };
    auto& cpu = process.GetMemory();
    auto& table = process.GetPageTable().GetImpl();
    table.Resize(32, 12);
    cpu.SetCurrentPageTable(process);
    constexpr u64 phys = 0x80000, guest_a = 0x200000, guest_b = 0x400000, page = 0x1000;
    system.DeviceMemory().buffer.ClearBackingRegion(phys, 0x4000, 0);
    cpu.MapMemoryRegion(table, Common::ProcessAddress{guest_a}, 2 * page,
                        Common::PhysicalAddress{Core::DramMemoryMap::Base + phys},
                        Common::MemoryPermission::ReadWrite, false);
    cpu.MapMemoryRegion(table, Common::ProcessAddress{guest_b}, 2 * page,
                        Common::PhysicalAddress{Core::DramMemoryMap::Base + phys + page / 2},
                        Common::MemoryPermission::ReadWrite, false);
    Tegra::MaxwellDeviceMemoryManager manager(system.DeviceMemory());
    const auto asid = manager.RegisterProcess(&cpu);
    constexpr DAddr src_dev_a = 0x40000, src_dev_b = 0x80000, dst_dev = 0xC0000;
    manager.Map(src_dev_a, guest_a, page, asid);
    manager.Map(src_dev_b, guest_a + page, page, asid);
    manager.Map(dst_dev, guest_b, 2 * page, asid);
    Tegra::GPU gpu(system, false, false);
    BindingRasterizer rasterizer(gpu);
    Tegra::MemoryManager address_space(system, manager);
    address_space.BindRasterizer(&rasterizer);
    FixtureRuntime runtime;
    auto cache = std::make_unique<NativeFixtureCache>(manager, runtime);
    cache->SetAddressSpace(address_space);
    cache->EnableChannelState();

    constexpr GPUVAddr src_gpu = 0x100000, dst_gpu = 0x300000;
    address_space.Map(src_gpu, src_dev_a, page, Tegra::PTEKind::PITCH, false);
    address_space.Map(src_gpu + page, src_dev_b, page, Tegra::PTEKind::PITCH, false);
    address_space.Map(dst_gpu, dst_dev, 2 * page, Tegra::PTEKind::PITCH, false);

    std::vector<u8> payload(2 * page);
    for (u64 i = 0; i < 2 * page; ++i) {
        payload[i] = static_cast<u8>(i % 251);
    }
    manager.WriteBlockUnsafe(src_dev_a, payload.data(), page);
    manager.WriteBlockUnsafe(src_dev_b, payload.data() + page, page);
    cache->Obtain(src_dev_a, page);
    cache->Obtain(src_dev_b, page);
    cache->Obtain(dst_dev, 2 * page);

    CHECK(cache->DMACopy(src_gpu, dst_gpu, 2 * page, nullptr));

    std::vector<u8> out(2 * page);
    manager.ReadBlockUnsafe(dst_dev, out.data(), out.size());
    CHECK(out == payload);
    CHECK_FALSE(runtime.out_of_bounds);
}

TEST_CASE("BufferCache: texel bindings keep the shader format and rejected work writes nothing",
          "[video_core][buffer_cache][texel_reject]") {
    const bool old_multi_core = Settings::values.use_multi_core.GetValue();
    SCOPE_EXIT {
        Settings::values.use_multi_core.SetValue(old_multi_core);
    };
    Settings::values.use_multi_core.SetValue(false);
    Core::System system;
    system.Initialize();
    Kernel::KProcess process(system.Kernel());
    SCOPE_EXIT {
        system.Kernel().UnregisterKernelObject(&process);
    };
    auto& cpu = process.GetMemory();
    auto& table = process.GetPageTable().GetImpl();
    table.Resize(32, 12);
    cpu.SetCurrentPageTable(process);
    constexpr u64 phys = 0x80000, guest = 0x200000, dev = 0x40000, extent = 0x10000;
    system.DeviceMemory().buffer.ClearBackingRegion(phys, extent, 0);
    cpu.MapMemoryRegion(table, Common::ProcessAddress{guest}, extent,
                        Common::PhysicalAddress{Core::DramMemoryMap::Base + phys},
                        Common::MemoryPermission::ReadWrite, false);
    Tegra::MaxwellDeviceMemoryManager manager(system.DeviceMemory());
    manager.Map(dev, guest, extent, manager.RegisterProcess(&cpu));
    Tegra::GPU gpu(system, false, false);
    BindingRasterizer rasterizer(gpu);
    Tegra::MemoryManager address_space(system, manager);
    address_space.BindRasterizer(&rasterizer);
    constexpr GPUVAddr storage_gpu = 0x100000, texel_gpu = 0x200000, unmapped_gpu = 0x900000;
    constexpr DAddr storage_dev = dev, texel_dev = dev + 0x4000;
    address_space.Map(storage_gpu, storage_dev, 0x1000);
    address_space.Map(texel_gpu, texel_dev, 0x1000);
    FixtureRuntime runtime;
    runtime.current_tick = 7;
    auto cache = std::make_unique<NativeFixtureCache>(manager, runtime);
    cache->SetAddressSpace(address_space);
    cache->EnableChannelState();
    auto maxwell = std::make_unique<Tegra::Engines::Maxwell3D>(address_space);
    maxwell->dirty.flags.reset();
    cache->SetMaxwell3D(maxwell.get());

    const bool old_ampere = Tegra::g_nx2_ampere.load();
    SCOPE_EXIT {
        Tegra::g_nx2_ampere.store(old_ampere);
    };
    Tegra::g_nx2_ampere.store(true);
    const auto nx2_bit = [](DAddr addr) {
        const u64 page = addr >> Tegra::Nx2WrittenPageBits;
        return std::pair<std::atomic<u64>&, u64>{Tegra::g_nx2_gpu_written_pages[page / 64],
                                                 u64{1} << (page % 64)};
    };
    for (const DAddr addr : {storage_dev, texel_dev}) {
        auto [word, bit] = nx2_bit(addr);
        word.fetch_and(~bit);
    }
    SCOPE_EXIT {
        for (const DAddr addr : {storage_dev, texel_dev}) {
            auto [word, bit] = nx2_bit(addr);
            word.fetch_and(~bit);
        }
    };

    const bool compute = GENERATE(true, false);
    CAPTURE(compute);
    auto& channel = cache->Channel();
    const VideoCommon::Binding storage{.device_addr = storage_dev, .size = 0x100};
    const auto dispatch = [&](GPUVAddr texel_addr, VideoCore::Surface::PixelFormat format) {
        if (compute) {
            cache->UnbindComputeStorageBuffers();
            cache->UnbindComputeTextureBuffers();
            channel.enabled_compute_storage_buffers = 1;
            channel.written_compute_storage_buffers = 1;
            channel.compute_storage_buffers[0] = storage;
            cache->BindComputeTextureBuffer(0, texel_addr, 0x100, format, true, true);
            cache->UpdateComputeBuffers();
        } else {
            cache->UnbindGraphicsStorageBuffers(0);
            cache->UnbindGraphicsTextureBuffers(0);
            channel.enabled_storage_buffers[0] = 1;
            channel.written_storage_buffers[0] = 1;
            channel.storage_buffers[0][0] = storage;
            cache->BindGraphicsTextureBuffer(0, 0, texel_addr, 0x100, format, true, true);
            cache->UpdateGraphicsBuffers(false);
        }
        if (!TexelBindingsLegal(*cache, compute)) {
            return false;
        }
        if (compute) {
            cache->BindHostComputeBuffers();
        } else {
            cache->BindHostStageBuffers(0);
        }
        return true;
    };

    SECTION("an unmapped typed storage binding reaches the runtime with the shader's format") {
        REQUIRE(dispatch(unmapped_gpu, VideoCore::Surface::PixelFormat::R32_UINT));
        REQUIRE(runtime.texel_formats.size() == 1);
        CHECK(runtime.texel_formats[0] == VideoCore::Surface::PixelFormat::R32_UINT);
    }

    SECTION("a rejected texel binding leaves no write marks") {
        runtime.reject_texel = true;
        CHECK_FALSE(dispatch(texel_gpu, VideoCore::Surface::PixelFormat::R32_UINT));
        const auto storage_id = compute ? channel.compute_storage_buffers[0].buffer_id
                                        : channel.storage_buffers[0][0].buffer_id;
        const auto texel_id = compute ? channel.compute_texture_buffers[0].buffer_id
                                      : channel.texture_buffers[0][0].buffer_id;
        CHECK(cache->BoundBufferById(storage_id).getWriteTick() == 0);
        CHECK(cache->BoundBufferById(texel_id).getWriteTick() == 0);
        CHECK(runtime.storage_binds.empty());
        CHECK(runtime.texel_formats.empty());
        CHECK_FALSE(cache->HasUncommittedFlushes());
        CHECK_FALSE(cache->IsRegionGpuModified(storage_dev, 0x100));
        CHECK_FALSE(cache->IsRegionGpuModified(texel_dev, 0x100));
        for (const DAddr addr : {storage_dev, texel_dev}) {
            auto [word, bit] = nx2_bit(addr);
            CHECK((word.load() & bit) == 0);
        }
    }
}

TEST_CASE("BufferCache: geometry bound before a submission is bound again for the draw",
          "[video_core][buffer_cache][geometry_rebind]") {
    ScopedSystemTestContext context;
    Core::System system;
    Core::DeviceMemory physical;
    Tegra::MaxwellDeviceMemoryManager device_memory{physical};
    Tegra::MemoryManager memory{system, device_memory, 32, 1ULL << 31};
    FixtureRuntime runtime;
    runtime.current_tick = 7;
    auto cache = std::make_unique<NativeFixtureCache>(device_memory, runtime);
    cache->SetAddressSpace(memory);
    cache->EnableChannelState();
    auto maxwell = std::make_unique<Tegra::Engines::Maxwell3D>(memory);
    maxwell->dirty.flags.reset();
    cache->SetMaxwell3D(maxwell.get());
    auto& draw_state = maxwell->draw_manager.draw_state;
    draw_state.topology = Tegra::Engines::Maxwell3D::Regs::PrimitiveTopology::Quads;
    draw_state.vertex_buffer.first = 4;
    draw_state.vertex_buffer.count = 12;

    const u64 bound_tick = runtime.CurrentTick();
    cache->BindHostGeometryBuffers(false);
    REQUIRE(runtime.quad_index_binds.size() == 1);

    SECTION("no submission in between keeps the one bind") {
        cache->any_buffer_uploaded = true;
        cache->RebindHostGeometryBuffersIfSubmitted(false, bound_tick);
        CHECK(runtime.quad_index_binds.size() == 1);
        CHECK(runtime.post_copy_barriers == 0);
        CHECK(cache->any_buffer_uploaded);
    }
    SECTION("a submission in between binds the geometry into the new command buffer") {
        ++runtime.current_tick;
        cache->RebindHostGeometryBuffersIfSubmitted(false, bound_tick);
        CHECK(runtime.quad_index_binds ==
              std::vector<std::pair<u32, u32>>{{4, 12}, {4, 12}});
        CHECK(runtime.post_copy_barriers == 0);
    }
    SECTION("uploads of the second bind get their barrier before the draw") {
        ++runtime.current_tick;
        cache->any_buffer_uploaded = true;
        cache->RebindHostGeometryBuffersIfSubmitted(false, bound_tick);
        CHECK(runtime.quad_index_binds.size() == 2);
        CHECK(runtime.post_copy_barriers == 1);
        CHECK_FALSE(cache->any_buffer_uploaded);
    }
}

namespace {
struct GeometryBinds {
    u64 quad_index{};
    u64 vertex{};
};

struct SubmittingScheduler {
    FixtureRuntime& runtime;
    Tegra::Engines::Maxwell3D& maxwell;
    GeometryBinds command_buffer_start{};
    std::vector<GeometryBinds> submitted;

    GeometryBinds Recorded() const {
        return {runtime.quad_index_binds.size(), runtime.vertex_binds};
    }
    GeometryBinds InCurrentCommandBuffer() const {
        const GeometryBinds now = Recorded();
        return {now.quad_index - command_buffer_start.quad_index,
                now.vertex - command_buffer_start.vertex};
    }
    u64 CurrentTick() const {
        return runtime.current_tick;
    }
    void Finish() {
        submitted.push_back(InCurrentCommandBuffer());
        ++runtime.current_tick;
        auto& flags = maxwell.dirty.flags;
        flags[VideoCommon::Dirty::VertexBuffers] = true;
        for (int index = VideoCommon::Dirty::VertexBuffer0;
             index <= VideoCommon::Dirty::VertexBuffer31; ++index) {
            flags[index] = true;
        }
        command_buffer_start = Recorded();
    }
};

struct LastChunkRing {
    bool exhausted{};
    u64 generation{1};
    u64 allocations{};
    u64 touches{};
    std::array<u8, 64> chunk{};

    u64 CurrentGeneration() const {
        return generation;
    }
    void TouchFrame(SubmittingScheduler&) {
        ++touches;
    }
    Vulkan::DescriptorBufferRing::Allocation Allocate(SubmittingScheduler& scheduler,
                                                      VkDeviceSize) {
        ++allocations;
        if (exhausted) {
            scheduler.Finish();
            ++generation;
        }
        return {.host = chunk.data(),
                .offset = allocations * 64,
                .chunk = static_cast<u32>(allocations),
                .generation = generation};
    }
};
} // namespace

TEST_CASE("Vulkan draws: a descriptor allocation that submits keeps index and vertex binds before "
          "the draw",
          "[video_core][buffer_cache][geometry_rebind]") {
    const bool old_multi_core = Settings::values.use_multi_core.GetValue();
    SCOPE_EXIT {
        Settings::values.use_multi_core.SetValue(old_multi_core);
    };
    Settings::values.use_multi_core.SetValue(false);
    Core::System system;
    system.Initialize();
    Kernel::KProcess process(system.Kernel());
    SCOPE_EXIT {
        system.Kernel().UnregisterKernelObject(&process);
    };
    auto& cpu = process.GetMemory();
    auto& table = process.GetPageTable().GetImpl();
    table.Resize(32, 12);
    cpu.SetCurrentPageTable(process);
    constexpr u64 phys = 0x80000, guest = 0x200000, dev = 0x40000, extent = 0x10000;
    system.DeviceMemory().buffer.ClearBackingRegion(phys, extent, 0);
    cpu.MapMemoryRegion(table, Common::ProcessAddress{guest}, extent,
                        Common::PhysicalAddress{Core::DramMemoryMap::Base + phys},
                        Common::MemoryPermission::ReadWrite, false);
    Tegra::MaxwellDeviceMemoryManager manager(system.DeviceMemory());
    manager.Map(dev, guest, extent, manager.RegisterProcess(&cpu));
    Tegra::GPU gpu(system, false, false);
    BindingRasterizer rasterizer(gpu);
    Tegra::MemoryManager address_space(system, manager);
    address_space.BindRasterizer(&rasterizer);
    constexpr GPUVAddr vertex_gpu = 0x100000;
    address_space.Map(vertex_gpu, dev, 0x1000);
    FixtureRuntime runtime;
    runtime.current_tick = 7;
    auto cache = std::make_unique<NativeFixtureCache>(manager, runtime);
    cache->SetAddressSpace(address_space);
    cache->EnableChannelState();
    auto maxwell = std::make_unique<Tegra::Engines::Maxwell3D>(address_space);
    maxwell->dirty.flags.reset();
    cache->SetMaxwell3D(maxwell.get());

    auto& regs = maxwell->regs;
    regs.vertex_streams[0].stride.Assign(16);
    regs.vertex_streams[0].enable.Assign(1);
    regs.vertex_streams[0].address_high = static_cast<u32>(vertex_gpu >> 32);
    regs.vertex_streams[0].address_low = static_cast<u32>(vertex_gpu);
    regs.vertex_stream_limits[0].address_high = static_cast<u32>((vertex_gpu + 0xfff) >> 32);
    regs.vertex_stream_limits[0].address_low = static_cast<u32>(vertex_gpu + 0xfff);
    auto& draw_state = maxwell->draw_manager.draw_state;
    draw_state.topology = Tegra::Engines::Maxwell3D::Regs::PrimitiveTopology::Quads;
    draw_state.vertex_buffer.first = 4;
    draw_state.vertex_buffer.count = 12;
    maxwell->dirty.flags[VideoCommon::Dirty::VertexBuffers] = true;
    maxwell->dirty.flags[VideoCommon::Dirty::VertexBuffer0] = true;
    cache->UpdateGraphicsBuffers(false);

    SubmittingScheduler scheduler{runtime, *maxwell};
    LastChunkRing ring;
    ring.exhausted = GENERATE(false, true);
    CAPTURE(ring.exhausted);
    const std::array<Vulkan::DescriptorUpdateEntry, 2> entries{};
    Vulkan::DescriptorBufferSlot last{};
    std::vector<Vulkan::DescriptorUpdateEntry> last_payload;
    u8* written{};

    const u64 geometry_tick = scheduler.CurrentTick();
    cache->BindHostGeometryBuffers(false);
    REQUIRE(scheduler.InCurrentCommandBuffer().quad_index == 1);
    REQUIRE(scheduler.InCurrentCommandBuffer().vertex == 1);
    const Vulkan::DescriptorBufferSlot slot = Vulkan::AllocateDrawDescriptorsThenRebindGeometry(
        ring, scheduler, *cache, false, geometry_tick, true,
        std::span<const Vulkan::DescriptorUpdateEntry>{entries}, VkDeviceSize{64}, last,
        last_payload, [&](u8* host) { written = host; });

    CHECK(ring.allocations == 1);
    CHECK(written == ring.chunk.data());
    CHECK(slot.generation == ring.generation);
    CHECK(last.generation == ring.generation);
    CHECK(last_payload.size() == entries.size());
    const GeometryBinds draw_command_buffer = scheduler.InCurrentCommandBuffer();
    CHECK(draw_command_buffer.quad_index == 1);
    CHECK(draw_command_buffer.vertex == 1);
    CHECK(scheduler.submitted.size() == (ring.exhausted ? 1u : 0u));
    CHECK(runtime.quad_index_binds ==
          std::vector<std::pair<u32, u32>>(ring.exhausted ? 2 : 1, std::pair<u32, u32>{4, 12}));
    CHECK(slot.offset == 64);
    CHECK(slot.chunk == 1);
    CHECK(last.offset == 64);
    CHECK(last.chunk == 1);

    ring.exhausted = false;
    const auto draw = [&](std::span<const Vulkan::DescriptorUpdateEntry> payload) {
        return Vulkan::AllocateDrawDescriptorsThenRebindGeometry(
            ring, scheduler, *cache, false, scheduler.CurrentTick(), true, payload,
            VkDeviceSize{64}, last, last_payload, [&](u8* host) { written = host; });
    };
    const Vulkan::DescriptorBufferSlot reused = draw(entries);
    CHECK(ring.allocations == 1);
    CHECK(ring.touches == 1);
    CHECK(reused.offset == 64);
    CHECK(reused.chunk == 1);
    CHECK(reused.generation == ring.generation);

    const Vulkan::DescriptorBufferSlot shorter = draw(std::span{entries}.first(1));
    CHECK(ring.allocations == 2);
    CHECK(shorter.offset == 128);
    CHECK(last_payload.size() == 1);

    ++ring.generation;
    const Vulkan::DescriptorBufferSlot next_generation = draw(std::span{entries}.first(1));
    CHECK(ring.allocations == 3);
    CHECK(next_generation.generation == ring.generation);
    CHECK(ring.touches == 1);

    const Vulkan::DescriptorBufferSlot unused = Vulkan::AllocateDrawDescriptorsThenRebindGeometry(
        ring, scheduler, *cache, false, scheduler.CurrentTick(), false,
        std::span<const Vulkan::DescriptorUpdateEntry>{entries}, VkDeviceSize{64}, last,
        last_payload, [&](u8* host) { written = host; });
    CHECK(ring.allocations == 3);
    CHECK(ring.touches == 1);
    CHECK(unused.offset == 0);
    CHECK(unused.generation == 0);
}

TEST_CASE("BufferCache: an older large buffer sharing one page with a new range is cut",
          "[video_core][buffer_cache][buffer_chain]") {
    const bool old_multi_core = Settings::values.use_multi_core.GetValue();
    SCOPE_EXIT { Settings::values.use_multi_core.SetValue(old_multi_core); };
    Settings::values.use_multi_core.SetValue(false);
    Core::System system;
    system.Initialize();
    Kernel::KProcess process(system.Kernel());
    SCOPE_EXIT { system.Kernel().UnregisterKernelObject(&process); };
    auto& cpu = process.GetMemory();
    auto& table = process.GetPageTable().GetImpl();
    table.Resize(32, 12);
    cpu.SetCurrentPageTable(process);
    constexpr u64 phys = 0x80000, guest = 0x200000, dev = 0x100000, page = 0x10000;
    constexpr u32 large = 128U << 20;
    constexpr u64 extent = 2 * u64{large};
    system.DeviceMemory().buffer.ClearBackingRegion(phys, extent, 0);
    cpu.MapMemoryRegion(table, Common::ProcessAddress{guest}, extent,
                        Common::PhysicalAddress{Core::DramMemoryMap::Base + phys},
                        Common::MemoryPermission::ReadWrite, false);
    Tegra::MaxwellDeviceMemoryManager manager(system.DeviceMemory());
    manager.Map(dev, guest, extent, manager.RegisterProcess(&cpu));
    Tegra::GPU gpu(system, false, false);
    BindingRasterizer rasterizer(gpu);
    Tegra::MemoryManager address_space(system, manager);
    address_space.BindRasterizer(&rasterizer);
    FixtureRuntime runtime;
    auto cache = std::make_unique<NativeFixtureCache>(manager, runtime);
    cache->SetAddressSpace(address_space);
    cache->EnableChannelState();
    auto* old = cache
                    ->ObtainCPUBuffer(dev, large, VideoCommon::ObtainBufferSynchronize::FullSynchronize,
                                      VideoCommon::ObtainBufferOperation::MarkAsWritten)
                    .first;
    std::fill(old->bytes.begin(), old->bytes.end(), u8{0x73});
    cache->TickFrame();
    REQUIRE(cache->IsRegionGpuModified(dev, page));
    const auto synchronized = [&](u64 device_addr, u32 size) {
        return cache
            ->ObtainCPUBuffer(device_addr, size, VideoCommon::ObtainBufferSynchronize::FullSynchronize,
                              VideoCommon::ObtainBufferOperation::DoNothing)
            .first;
    };

    SECTION("the cut buffer is downloaded and a large range made this frame is joined") {
        auto* tail = synchronized(dev + large - page, large);
        CHECK(tail->CpuAddr() == dev + large - page);
        CHECK(tail->SizeBytes() == large);
        CHECK(tail->bytes[0] == 0x73);
        CHECK(tail->bytes[page] == 0);
        std::array<u8, 4> head{};
        manager.ReadBlockUnsafe(dev, head.data(), head.size());
        CHECK(head == std::array<u8, 4>{0x73, 0x73, 0x73, 0x73});

        auto* joined = synchronized(dev, large);
        CHECK(joined->CpuAddr() == dev);
        CHECK(joined->SizeBytes() == 2 * u64{large} - page);
        cache->Channel().has_deleted_buffers = false;
        CHECK(synchronized(dev + large - page, large) == joined);
        CHECK_FALSE(cache->Channel().has_deleted_buffers);
    }

    SECTION("an older large buffer sharing two pages is joined") {
        auto* joined = synchronized(dev + large - 2 * page, large);
        CHECK(joined->CpuAddr() == dev);
        CHECK(joined->SizeBytes() == 2 * u64{large} - 2 * page);
    }

    SECTION("an older small buffer sharing one page is joined") {
        constexpr u64 small = dev + large + 4 * page;
        synchronized(small, 2 * page);
        cache->TickFrame();
        auto* joined = synchronized(small + page, 2 * page);
        CHECK(joined->CpuAddr() == small);
        CHECK(joined->SizeBytes() == 3 * page);
    }

    SECTION("indirect arguments that cannot be read leave the large buffer alone") {
        constexpr GPUVAddr arguments = 0x40000000;
        address_space.Map(arguments, dev + large - 0x1000, 0x1000, Tegra::PTEKind::PITCH, false);
        REQUIRE(cache->IsRegionRegistered(dev, page));
        REQUIRE_FALSE(VideoCommon::ObtainIndirectBuffer(*cache, arguments + 0xffc));
        cache->UpdateComputeBuffers(arguments + 0xffc);
        CHECK(cache->IsRegionRegistered(dev, page));
        CHECK(cache->IsRegionGpuModified(dev, page));
        CHECK_FALSE(VideoCommon::ObtainIndirectBuffer(*cache, arguments + 0xffc));
    }

    SECTION("misaligned indirect arguments leave the large buffer alone") {
        constexpr GPUVAddr arguments = 0x40000000;
        address_space.Map(arguments, dev + large - 0x1000, 0x2000, Tegra::PTEKind::PITCH, false);
        REQUIRE_FALSE(VideoCommon::ObtainIndirectBuffer(*cache, arguments + 0xffe));
        cache->UpdateComputeBuffers(arguments + 0xffe);
        CHECK(cache->IsRegionRegistered(dev, page));
        CHECK(cache->IsRegionGpuModified(dev, page));
    }

    SECTION("indirect arguments are resolved before the storage bindings are final") {
        constexpr GPUVAddr arguments = 0x40000000;
        address_space.Map(arguments, dev + large - 0x1000, 0x2000, Tegra::PTEKind::PITCH, false);
        auto& channel = cache->Channel();
        channel.enabled_compute_storage_buffers = 1;
        channel.compute_storage_buffers[0].device_addr = dev;
        channel.compute_storage_buffers[0].size = large;
        cache->UpdateComputeBuffers(arguments + 0xffc);
        const auto bound = cache->Probe(dev, large);
        channel.has_deleted_buffers = false;
        const auto indirect = VideoCommon::ObtainIndirectBuffer(*cache, arguments + 0xffc);
        REQUIRE(indirect);
        CHECK_FALSE(channel.has_deleted_buffers);
        CHECK(indirect->first == bound);
        CHECK(indirect->second == large - 4);
    }
}

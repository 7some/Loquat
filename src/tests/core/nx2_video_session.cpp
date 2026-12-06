// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <array>
#include <chrono>
#include <cstring>
#include <memory>
#include <optional>
#include <thread>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "common/scope_exit.h"
#include "core/core.h"
#include "core/core_timing.h"
#include "core/device_memory.h"
#include "core/hle/ipc.h"
#include "core/hle/kernel/k_event.h"
#include "core/hle/kernel/k_page_table.h"
#include "core/hle/kernel/k_process.h"
#include "core/hle/kernel/k_readable_event.h"
#include "core/hle/kernel/k_thread.h"
#include "core/hle/kernel/kernel.h"
#include "core/hle/service/hle_ipc.h"
#include "core/hle/service/nvdrv/nvdrv.h"
#include "core/hle/service/nvdrv/nvdrv_interface.h"
#include "core/hle/service/nx2_gsv.h"
#include "core/hle/service/server_manager.h"
#include "core/hle/service/sm/sm.h"
#include "core/memory.h"
#include "tests/core/system_test_context.h"
#include "video_core/host1x/host1x.h"

namespace {

constexpr std::array<u8, 344> H264KeyFrame{
    0x00, 0x00, 0x00, 0x01, 0x09, 0x10, 0x00, 0x00, 0x00, 0x01, 0x67, 0x42, 0xc0, 0x0a, 0xda, 0x10,
    0x9b, 0x01, 0x10, 0x00, 0x00, 0x03, 0x00, 0x10, 0x00, 0x00, 0x03, 0x01, 0x40, 0xf1, 0x22, 0x6a,
    0x00, 0x00, 0x00, 0x01, 0x68, 0xce, 0x01, 0x97, 0x20, 0x00, 0x00, 0x01, 0x65, 0x88, 0x84, 0x3a,
    0x0c, 0x61, 0x1a, 0x1f, 0xcf, 0xa6, 0xde, 0xb4, 0x6e, 0xac, 0xd1, 0x85, 0x12, 0x28, 0x6c, 0x28,
    0x42, 0x6c, 0x6e, 0xae, 0x8c, 0x60, 0x13, 0x40, 0x91, 0x52, 0xea, 0x61, 0x8b, 0x99, 0xc1, 0x30,
    0x5f, 0x01, 0xcf, 0x70, 0x4f, 0xa6, 0x9e, 0xf3, 0x55, 0x3d, 0x32, 0x54, 0xe8, 0x5a, 0xcf, 0xa5,
    0x5e, 0x5c, 0x1d, 0x1d, 0xd6, 0xab, 0xf9, 0x86, 0x83, 0x58, 0x0c, 0x60, 0xb2, 0x64, 0xcb, 0x6d,
    0xba, 0x6d, 0xca, 0xc3, 0x98, 0xa7, 0x0e, 0xec, 0xe2, 0x01, 0x32, 0x30, 0x1c, 0x4c, 0xa0, 0x34,
    0xe8, 0x88, 0xac, 0xb5, 0x61, 0xb1, 0xdf, 0x2f, 0x04, 0xce, 0x60, 0x2e, 0xa1, 0x1a, 0xab, 0xcf,
    0xfa, 0xd1, 0xba, 0xb3, 0x46, 0x31, 0x85, 0x34, 0xf4, 0xee, 0xd5, 0xc3, 0x41, 0x14, 0x56, 0x41,
    0x0f, 0xbb, 0x9e, 0x2b, 0x06, 0x5d, 0xa4, 0x23, 0xf7, 0x51, 0x59, 0x0c, 0x71, 0x00, 0xb0, 0x34,
    0x31, 0x2e, 0x87, 0x09, 0x0d, 0x14, 0xba, 0x0a, 0x7e, 0x07, 0x59, 0xb9, 0x3a, 0x8a, 0xc7, 0x33,
    0x46, 0x2b, 0xa6, 0x7f, 0xfd, 0xb0, 0xb3, 0x82, 0x71, 0xd5, 0x4f, 0xed, 0xff, 0xc0, 0x31, 0x85,
    0x9b, 0x6e, 0x3b, 0x2c, 0xd5, 0xad, 0x41, 0x3b, 0x71, 0xfb, 0x01, 0x75, 0x04, 0xc2, 0xc4, 0x1d,
    0xfb, 0x6d, 0xde, 0xfe, 0x12, 0x12, 0x0a, 0x0c, 0x95, 0x04, 0x43, 0x22, 0x4c, 0x35, 0xb1, 0x8b,
    0x65, 0x8e, 0xa7, 0xe1, 0x67, 0x01, 0xed, 0xae, 0xfe, 0xdf, 0xf8, 0x4b, 0x40, 0x85, 0x8c, 0x2c,
    0xcb, 0x5b, 0x2f, 0x9c, 0xe2, 0x03, 0x0a, 0x24, 0xc0, 0xdd, 0xa9, 0x06, 0x12, 0x16, 0xcb, 0x98,
    0xd4, 0xba, 0x4c, 0xcb, 0x11, 0x7d, 0x4e, 0xb8, 0x5b, 0x2f, 0x4c, 0x5c, 0xde, 0x42, 0x9e, 0x02,
    0x08, 0x4a, 0x5f, 0x17, 0xf1, 0x25, 0x81, 0x4f, 0x00, 0x50, 0xa9, 0xf8, 0xaf, 0x88, 0x58, 0x8a,
    0x70, 0x4b, 0xb0, 0xe0, 0xaf, 0x41, 0x5b, 0x5f, 0xa5, 0x12, 0xc0, 0x2d, 0x8a, 0xbf, 0xfb, 0xdf,
    0xca, 0xc0, 0xe1, 0x20, 0x5d, 0x6c, 0x2a, 0xe7, 0x87, 0x8d, 0xae, 0x70, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
};

struct TipcReply {
    u32 result;
    std::vector<u32> payload;
    Kernel::Handle copied_handle{};
};

struct VideoSessionHarness {
    static constexpr u64 GuestBase = 0x4000;

    ScopedSystemTestContext env;
    Core::System system;
    std::unique_ptr<Kernel::KThread> bootstrap;
    std::unique_ptr<Kernel::KProcess> process;
    std::unique_ptr<Kernel::KThread> client;
    std::unique_ptr<Service::ServerManager> server;
    std::optional<std::jthread> server_thread;
    std::shared_ptr<Service::SessionRequestManager> manager;
    std::shared_ptr<Service::Nvidia::Module> nvdrv_module;
    std::shared_ptr<Service::Nvidia::NVDRV> nvdrv_service;
    u8* guest_page{};

    VideoSessionHarness() {
        system.Initialize();
        system.InitializeHost1x();
        auto& kernel = system.Kernel();
        bootstrap = std::make_unique<Kernel::KThread>(kernel);
        REQUIRE(Kernel::KThread::InitializeDummyThread(system, bootstrap.get(), nullptr).IsSuccess());
        kernel.SetCurrentEmuThread(bootstrap.get());
        kernel.Initialize();

        process = std::make_unique<Kernel::KProcess>(kernel);
        Kernel::KAutoObject::Create(process.get());
        REQUIRE(process->GetHandleTable().Initialize(kernel, 64).IsSuccess());
        client = std::make_unique<Kernel::KThread>(kernel);
        Kernel::KAutoObject::Create(client.get());
        REQUIRE(
            Kernel::KThread::InitializeDummyThread(system, client.get(), process.get()).IsSuccess());

        auto& table = process->GetPageTable().GetImpl();
        table.Resize(20, 12);
        system.DeviceMemory().buffer.ClearBackingRegion(0x10000, 0x2000, 0);
        auto* tls_page = system.DeviceMemory().buffer.BackingBasePointer() + 0x10000;
        table.entries.GetAndFault(0).Store(false, Common::PageType::Memory, 1,
                                           reinterpret_cast<uintptr_t>(tls_page));
        guest_page = system.DeviceMemory().buffer.BackingBasePointer() + 0x11000;
        table.entries.GetAndFault(GuestBase >> 12)
            .Store(false, Common::PageType::Memory, 1,
                   reinterpret_cast<uintptr_t>(guest_page) - GuestBase);
        process->GetMemory().SetCurrentPageTable(*process);

        server = std::make_unique<Service::ServerManager>(system);
        server_thread.emplace(
            kernel.RunOnHostCoreProcess("nx2-vdec-test", [&] { server->LoopProcess(); }));
        manager = std::make_shared<Service::SessionRequestManager>(kernel, *server);

        nvdrv_module = std::make_shared<Service::Nvidia::Module>(system);
        nvdrv_service = std::make_shared<Service::Nvidia::NVDRV>(system, nvdrv_module, "nvdrv");
        Kernel::KServerPort* nvdrv_port{};
        REQUIRE(system.InitializeServiceManagerForTest()
                    .RegisterService(&nvdrv_port, "nvdrv", 64,
                                     [this]() { return nvdrv_service; })
                    .IsSuccess());
    }

    ~VideoSessionHarness() {
        auto& kernel = system.Kernel();
        system.ServiceManager().UnregisterService("nvdrv");
        system.ResetServiceManagerForTest();
        nvdrv_service.reset();
        nvdrv_module.reset();
        manager.reset();
        server.reset();
        server_thread.reset();
        process->GetHandleTable().Finalize(kernel);
        process->UnregisterThread(kernel, client.get());
        process->Close(kernel);
        kernel.UnregisterKernelObject(client.get());
        client.reset();
        kernel.UnregisterKernelObject(process.get());
        process.reset();
        system.CoreTiming().ClearPendingEvents();
        kernel.Shutdown();
        kernel.SetCurrentEmuThread(nullptr);
        kernel.UnregisterKernelObject(bootstrap.get());
        bootstrap.reset();
    }

    TipcReply Invoke(Service::ServiceFrameworkBase& service, u32 command,
                     const std::vector<u32>& data, std::span<const u8> buf_a = {}) {
        auto& kernel = system.Kernel();
        std::array<u32_le, IPC::COMMAND_BUFFER_LENGTH> words{};
        IPC::CommandHeader header{};
        header.type.Assign(static_cast<IPC::CommandType>(command + 16));
        u32 idx = 2;
        if (!buf_a.empty()) {
            REQUIRE(buf_a.size() <= 0x1000);
            std::memcpy(guest_page, buf_a.data(), buf_a.size());
            header.num_buf_a_descriptors.Assign(1);
            IPC::BufferDescriptorABW desc{};
            desc.size_bits_0_31 = static_cast<u32>(buf_a.size());
            desc.address_bits_0_31 = static_cast<u32>(GuestBase);
            std::memcpy(words.data() + idx, &desc, sizeof(desc));
            idx += 3;
        }
        header.data_size.Assign(static_cast<u32>(data.size()));
        std::memcpy(words.data(), &header, sizeof(header));
        for (u32 w : data) {
            words[idx++] = w;
        }
        Service::HLERequestContext request{kernel, process->GetMemory(), nullptr, client.get()};
        request.SetSessionRequestManager(manager);
        REQUIRE(request.PopulateFromIncomingCommandBuffer(words.data()).IsSuccess());
        service.InvokeRequestTipc(request);
        REQUIRE(request.WriteToOutgoingCommandBuffer().IsSuccess());
        const u32* reply = request.CommandBuffer();
        const bool has_handle = (reply[1] & 0x80000000U) != 0;
        const u32 data_words = reply[1] & 0x3ffU;
        const u32 start = has_handle ? 4U : 2U;
        TipcReply out{};
        out.result = reply[start];
        if (data_words > 1) {
            out.payload.assign(reply + start + 1, reply + start + data_words);
        }
        if (has_handle) {
            out.copied_handle = reply[3];
        }
        return out;
    }

    bool WaitForSyncpoint(u32 syncpoint, u32 expected,
                          std::chrono::milliseconds timeout = std::chrono::milliseconds{2000}) {
        auto& syncpoints = system.Host1x().GetSyncpointManager();
        const auto deadline = std::chrono::steady_clock::now() + timeout;
        while (syncpoints.GetGuestSyncpointValue(syncpoint) < expected) {
            if (std::chrono::steady_clock::now() >= deadline) {
                return false;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds{2});
        }
        return true;
    }
};

}

TEST_CASE("NX2 video decoder emits one separate EOS frame at last decoded pts",
          "[nx2_video_eos]") {
    VideoSessionHarness h;
    auto objects = std::make_shared<Service::Nx2NativeObjects>();
    Service::INx2VideoSession vdec{h.system, objects, "nx2:vdec"};

    constexpr std::string_view codec = "video/avc";
    const auto cfg = h.Invoke(
        vdec, 101, {64, 64, 30, 0},
        std::span<const u8>{reinterpret_cast<const u8*>(codec.data()), codec.size()});
    REQUIRE(cfg.result == ResultSuccess.raw);

    const auto ev = h.Invoke(vdec, 3, {});
    REQUIRE(ev.result == ResultSuccess.raw);
    REQUIRE(ev.copied_handle != 0);
    auto ready_event =
        h.process->GetHandleTable().GetObject<Kernel::KReadableEvent>(h.system.Kernel(),
                                                                      ev.copied_handle);
    REQUIRE(ready_event.IsNotNull());
    REQUIRE(h.Invoke(vdec, 6, {}).result == ResultSuccess.raw);

    u32 syncpoint = 0;
    u32 first_fence = 0;
    for (u32 img = 1; img <= 4; ++img) {
        const auto reg = h.Invoke(vdec, 311, {img});
        REQUIRE(reg.result == ResultSuccess.raw);
        REQUIRE(reg.payload.size() == 4);
        if (img == 1) {
            syncpoint = ~reg.payload[0];
            first_fence = reg.payload[2];
        }
    }

    constexpr u64 pts_us = 33333;
    const auto sub1 = h.Invoke(
        vdec, 109,
        {static_cast<u32>(pts_us), static_cast<u32>(pts_us >> 32), 1},
        std::span<const u8>{H264KeyFrame.data(), 332});
    REQUIRE(sub1.result == ResultSuccess.raw);

    REQUIRE(h.WaitForSyncpoint(syncpoint, first_fence + 1));

    const auto out1 = h.Invoke(vdec, 213, {});
    REQUIRE(out1.result == ResultSuccess.raw);
    REQUIRE(out1.payload.size() >= 9);
    CHECK(out1.payload[0] == 1U);
    CHECK((u64{out1.payload[6]} | (u64{out1.payload[7]} << 32)) == pts_us * 1000);
    CHECK(out1.payload[8] == 0U);

    const auto out2 = h.Invoke(vdec, 213, {});
    REQUIRE(out2.result == ResultSuccess.raw);
    REQUIRE(out2.payload.size() >= 9);
    CHECK(out2.payload[0] == 2U);
    CHECK((u64{out2.payload[6]} | (u64{out2.payload[7]} << 32)) == pts_us * 1000);
    CHECK(out2.payload[8] == 1U);

    constexpr u64 invalid_pts = ~u64{0};
    const auto sub2 = h.Invoke(
        vdec, 109,
        {static_cast<u32>(invalid_pts), static_cast<u32>(invalid_pts >> 32), 1});
    REQUIRE(sub2.result == ResultSuccess.raw);
    std::this_thread::sleep_for(std::chrono::milliseconds{30});
    CHECK(h.system.Host1x().GetSyncpointManager().GetGuestSyncpointValue(syncpoint) ==
          first_fence + 1);
    const auto out3 = h.Invoke(vdec, 213, {});
    CHECK(out3.result == 0x1c286fU);

    REQUIRE(h.Invoke(vdec, 8, {}).result == ResultSuccess.raw);
    constexpr u64 pts2_us = 50000;
    REQUIRE(h.Invoke(
                 vdec, 109,
                 {static_cast<u32>(pts2_us), static_cast<u32>(pts2_us >> 32), 1},
                 std::span<const u8>{H264KeyFrame.data(), 332})
                .result == ResultSuccess.raw);
    REQUIRE(h.WaitForSyncpoint(syncpoint, first_fence + 3));
    const auto out4 = h.Invoke(vdec, 213, {});
    REQUIRE(out4.result == ResultSuccess.raw);
    CHECK(out4.payload[8] == 0U);
    const auto out5 = h.Invoke(vdec, 213, {});
    REQUIRE(out5.result == ResultSuccess.raw);
    CHECK((u64{out5.payload[6]} | (u64{out5.payload[7]} << 32)) == pts2_us * 1000);
    CHECK(out5.payload[8] == 1U);
}

TEST_CASE("NX2 video decoder wakes the ready event when outputs wait with a full input queue",
          "[nx2_video_ready]") {
    VideoSessionHarness h;
    auto objects = std::make_shared<Service::Nx2NativeObjects>();
    Service::INx2VideoSession vdec{h.system, objects, "nx2:vdec"};

    constexpr std::string_view codec = "video/avc";
    REQUIRE(h.Invoke(
                 vdec, 101, {64, 64, 30, 0},
                 std::span<const u8>{reinterpret_cast<const u8*>(codec.data()), codec.size()})
                .result == ResultSuccess.raw);
    const auto ev = h.Invoke(vdec, 3, {});
    REQUIRE(ev.result == ResultSuccess.raw);
    REQUIRE(ev.copied_handle != 0);
    auto ready_event =
        h.process->GetHandleTable().GetObject<Kernel::KReadableEvent>(h.system.Kernel(),
                                                                      ev.copied_handle);
    REQUIRE(ready_event.IsNotNull());
    REQUIRE(h.Invoke(vdec, 6, {}).result == ResultSuccess.raw);

    for (u32 i = 0; i < 12; ++i) {
        const u64 pts = u64{i + 1} * 16667;
        REQUIRE(h.Invoke(
                     vdec, 109, {static_cast<u32>(pts), static_cast<u32>(pts >> 32), 0},
                     std::span<const u8>{H264KeyFrame.data(), 332})
                    .result == ResultSuccess.raw);
    }

    std::this_thread::sleep_for(std::chrono::milliseconds{40});
    ready_event->Clear(h.system.Kernel());
    REQUIRE_FALSE(ready_event->IsSignaled(h.system.Kernel()));

    const auto reg = h.Invoke(vdec, 311, {1});
    REQUIRE(reg.result == ResultSuccess.raw);
    const u32 syncpoint = ~reg.payload[0];
    const u32 target = reg.payload[2];
    REQUIRE(h.WaitForSyncpoint(syncpoint, target));

    CHECK(ready_event->IsSignaled(h.system.Kernel()));
    REQUIRE(h.Invoke(vdec, 213, {}).result == ResultSuccess.raw);

    Service::KernelHelpers::ServiceContext ctx{h.system, "ready-test"};
    auto* raw_event = ctx.CreateEvent("ready-test:Event");
    SCOPE_EXIT {
        ctx.CloseEvent(raw_event);
    };
    Service::Nx2VideoReadyState state;
    state.event = raw_event;
    state.room.store(false, std::memory_order_relaxed);
    raw_event->Clear(h.system.Kernel());
    state.Signal(h.system.Kernel());
    CHECK_FALSE(raw_event->GetReadableEvent().IsSignaled(h.system.Kernel()));
    state.SignalOutput(h.system.Kernel());
    CHECK(raw_event->GetReadableEvent().IsSignaled(h.system.Kernel()));
    raw_event->Clear(h.system.Kernel());
    state.Signal(h.system.Kernel());
    CHECK(raw_event->GetReadableEvent().IsSignaled(h.system.Kernel()));
    state.output_ready.store(false, std::memory_order_relaxed);
    raw_event->Clear(h.system.Kernel());
    state.Signal(h.system.Kernel());
    CHECK_FALSE(raw_event->GetReadableEvent().IsSignaled(h.system.Kernel()));
}

TEST_CASE("NX2 gsv bounds decoder image pools, memory binds, and decoder-only video targets",
          "[nx2_decoder_pool_ipc]") {
    VideoSessionHarness h;
    Service::INx2GraphicsSystemSession gsv{h.system};

    auto make_pref = [](u32 code, u32 width, u32 height) {
        std::vector<u32> words(16, 0);
        words[1] = code;
        words[2] = (width - 1) | ((height - 1) << 16);
        return words;
    };

    auto oversized_991 = make_pref(2, 65536, 65536);
    oversized_991.push_back(1);
    CHECK(h.Invoke(gsv, 991, oversized_991).result == Kernel::ResultOutOfMemory.raw);

    auto valid_991 = make_pref(4, 1920, 1080);
    valid_991.push_back(2);
    const auto pool_size = h.Invoke(gsv, 991, valid_991);
    REQUIRE(pool_size.result == ResultSuccess.raw);

    CHECK(h.Invoke(gsv, 114, {999, 0x10000, 0, 0x1000, 0}).result ==
          Kernel::ResultInvalidHandle.raw);
    CHECK(h.Invoke(gsv, 423, {999, 0x10000, 0, 0x1000, 0, 0, 0, 0}).result ==
          Kernel::ResultInvalidHandle.raw);

    const auto mem_small = h.Invoke(gsv, 111, {0, 0x1000, 0});
    REQUIRE(mem_small.result == ResultSuccess.raw);
    const u32 small_mem_id = mem_small.payload[0];

    auto too_big_911 = make_pref(4, 1920, 1080);
    too_big_911.push_back(1);
    too_big_911.push_back(small_mem_id);
    CHECK(h.Invoke(gsv, 911, too_big_911).result == Kernel::ResultInvalidSize.raw);

    auto too_many_429 = make_pref(2, 64, 64);
    too_many_429.push_back(65537);
    too_many_429.push_back(small_mem_id);
    CHECK(h.Invoke(gsv, 429, too_many_429).result == Kernel::ResultOutOfResource.raw);

    auto native_429 = make_pref(2, 64, 64);
    native_429.push_back(1);
    native_429.push_back(small_mem_id);
    const auto native_img = h.Invoke(gsv, 429, native_429);
    REQUIRE(native_img.result == ResultSuccess.raw);
    const u32 native_id = native_img.payload[0];

    auto objects = std::make_shared<Service::Nx2NativeObjects>();
    objects->images[native_id].memory = small_mem_id;
    Service::INx2VideoSession vdec{h.system, objects, "nx2:vdec"};
    CHECK(h.Invoke(vdec, 311, {native_id}).result == Kernel::ResultInvalidHandle.raw);
    CHECK(h.Invoke(vdec, 314, {native_id, 0, 0, 0, 0, 0}).result ==
          Kernel::ResultInvalidHandle.raw);
}

TEST_CASE("NX2 gsv DestroyNativeMemory and DestroyNativeImage wait for in-flight frame writes",
          "[nx2_destroy_memory_wait]") {
    VideoSessionHarness h;
    auto objects = std::make_shared<Service::Nx2NativeObjects>();
    Service::INx2GraphicsSystemSession gsv{h.system, objects};

    std::vector<u32> pref(16, 0);
    pref[1] = 4;
    pref[2] = (64 - 1) | ((64 - 1) << 16);
    auto calc = pref;
    calc.push_back(2);
    const auto pool = h.Invoke(gsv, 991, calc);
    REQUIRE(pool.result == ResultSuccess.raw);
    const u64 pool_bytes = u64{pool.payload[0]} | (u64{pool.payload[1]} << 32);

    const auto mem = h.Invoke(gsv, 111, {0, static_cast<u32>(pool_bytes),
                                         static_cast<u32>(pool_bytes >> 32)});
    REQUIRE(mem.result == ResultSuccess.raw);
    const u32 mem_id = mem.payload[0];
    REQUIRE(h.Invoke(gsv, 114,
                     {mem_id, 0x10000, 0, static_cast<u32>(pool_bytes),
                      static_cast<u32>(pool_bytes >> 32)})
                .result == ResultSuccess.raw);

    auto create = pref;
    create.push_back(2);
    create.push_back(mem_id);
    const auto imgs = h.Invoke(gsv, 911, create);
    REQUIRE(imgs.result == ResultSuccess.raw);
    const u32 img0 = imgs.payload[0];
    const u32 img1 = img0 + 1;

    const auto mutex0 = objects->DecoderMutex(img0);
    const auto mutex1 = objects->DecoderMutex(img1);
    REQUIRE(mutex0 != nullptr);
    REQUIRE(mutex1 != nullptr);

    {
        std::unique_lock in_flight{*mutex0};
        std::atomic<bool> img_destroyed{false};
        std::thread destroyer{[&] {
            REQUIRE(h.Invoke(gsv, 912, {img0}).result == ResultSuccess.raw);
            img_destroyed.store(true, std::memory_order_release);
        }};
        std::this_thread::sleep_for(std::chrono::milliseconds{30});
        CHECK_FALSE(img_destroyed.load(std::memory_order_acquire));
        {
            std::scoped_lock lk{objects->mutex};
            CHECK(objects->images.contains(img0));
        }
        in_flight.unlock();
        destroyer.join();
        CHECK(img_destroyed.load(std::memory_order_acquire));
        std::scoped_lock lk{objects->mutex};
        CHECK_FALSE(objects->images.contains(img0));
    }

    {
        std::unique_lock in_flight{*mutex1};
        std::atomic<bool> mem_destroyed{false};
        std::thread destroyer{[&] {
            REQUIRE(h.Invoke(gsv, 112, {mem_id}).result == ResultSuccess.raw);
            mem_destroyed.store(true, std::memory_order_release);
        }};
        std::this_thread::sleep_for(std::chrono::milliseconds{30});
        CHECK_FALSE(mem_destroyed.load(std::memory_order_acquire));
        {
            std::scoped_lock lk{objects->mutex};
            CHECK(objects->memories.contains(mem_id));
        }
        in_flight.unlock();
        destroyer.join();
        CHECK(mem_destroyed.load(std::memory_order_acquire));
        std::scoped_lock lk{objects->mutex};
        CHECK_FALSE(objects->memories.contains(mem_id));
    }
}

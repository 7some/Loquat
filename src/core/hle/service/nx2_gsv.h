// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <algorithm>
#include <array>
#include <bit>
#include <thread>
#include <chrono>
#include <condition_variable>
#include <fstream>
#include <cstring>
#include <set>
#include <span>
#include <string>
#include <cstdlib>
#include <cstdio>
#include <initializer_list>
#include <limits>
#include <atomic>
#include <deque>
#include <map>
#include <limits>
#include <optional>
#include <memory>
#include <mutex>
#include <type_traits>
#include <utility>
#include <vector>

#include "core/hle/service/nx2_gsv_server.h"
#include "common/alignment.h"
#include "common/display_hdr.h"
#include "common/div_ceil.h"
#include "common/hitch_diagnostic.h"
#include "common/fs/path_util.h"
#include "common/game_fps.h"
#include "core/frame_step_fps.h"
#include "common/settings.h"
#include "common/swap.h"
#include "common/thread.h"
#include "core/core.h"
#include "core/hle/service/nx2_image_layout.h"
#include "core/hle/service/nx2_present.h"
#include "core/hle/service/nx2_sparse_region.h"
#include "core/device_memory.h"
#include "video_core/rasterizer_interface.h"
#include "video_core/renderer_base.h"
#include "core/frontend/emu_window.h"
#include "core/frontend/framebuffer_layout.h"
#include "core/perf_stats.h"
#include "video_core/gpu.h"
#include "video_core/framebuffer_config.h"
#include "core/core_timing.h"
#include "core/hle/kernel/k_client_session.h"
#include "core/hle/kernel/k_process.h"
#include "core/hle/kernel/kernel.h"
#include "core/hle/kernel/k_system_resource.h"
#include "core/hle/kernel/k_memory_manager.h"
#include "core/hle/kernel/k_page_group.h"
#include "core/hle/kernel/k_resource_limit.h"
#include "core/hle/kernel/k_server_session.h"
#include "core/hle/kernel/k_event.h"
#include "core/hle/kernel/k_hardware_timer.h"
#include "core/hle/kernel/k_readable_event.h"
#include "core/hle/kernel/k_session.h"
#include "core/hle/kernel/k_thread.h"
#include "core/hle/kernel/k_transfer_memory.h"
#include "core/hle/kernel/svc_results.h"
#include "core/memory.h"
#include "video_core/host1x/host1x.h"
#include "video_core/host1x/nx2_video_decoder.h"
#include "video_core/nx2.h"
#include "video_core/textures/decoders.h"
#include "core/hle/service/hle_ipc.h"
#include "core/hle/service/ipc_helpers.h"
#include "core/hle/service/kernel_helpers.h"
#include "core/hle/service/nvdrv/core/container.h"
#include "core/hle/service/nvdrv/core/syncpoint_manager.h"
#include "core/hle/service/nvdrv/devices/nx2_stub_device.h"
#include "core/hle/service/nvdrv/nvdrv.h"
#include "core/hle/service/nvdrv/nvdrv_interface.h"
#include "core/hle/service/nx2_stub_interface.h"
#include "core/hle/service/nx2_decoder_image.h"
#include "core/hle/service/nx2_video_ready.h"
#include "core/hle/service/sm/sm.h"
#include "core/hle/service/server_manager.h"
#include "core/hle/service/service.h"

namespace Service {

inline constexpr u32 HostSyncpoints =
    static_cast<u32>(Tegra::Host1x::SyncpointManager::NUM_MAX_SYNCPOINTS);

class INx2GpuSession;
class INx2GraphicsSystemSession;

template <class T>
inline constexpr bool Nx2RetainRawSession =
    std::is_same_v<T, INx2GpuSession> || std::is_same_v<T, INx2GraphicsSystemSession> ||
    std::is_same_v<T, Nvidia::NVDRV>;

template <class T>
inline Kernel::KClientSession* CreateRawSession(Core::System& system, HLERequestContext& ctx,
                                                std::shared_ptr<T> iface) {
    auto& kernel = system.Kernel();
    ASSERT(Kernel::GetCurrentProcess(kernel).GetResourceLimit()->Reserve(
        kernel, Kernel::LimitableResource::SessionCountMax, 1));

    auto* session = Kernel::KSession::Create(kernel);
    session->Initialize(kernel, nullptr, 0);
    Kernel::KSession::Register(kernel, session);

    ServerManager* const gsv_server = g_nx2_gsv_server.load(std::memory_order_acquire);
    ServerManager& server = gsv_server != nullptr ? *gsv_server : ctx.GetManager()->GetServerManager();
    auto manager = std::make_shared<SessionRequestManager>(kernel, server);
    if constexpr (Nx2RetainRawSession<T>) {
        auto* const handler = iface.get();
        manager->SetSessionHandler(std::shared_ptr<T>{
            handler, [iface = std::move(iface), client = &session->GetClientSession(),
                      &kernel](T*) mutable {
                client->Close(kernel);
                iface.reset();
            }});
    } else {
        manager->SetSessionHandler(std::move(iface));
    }
    server.RegisterSession(&session->GetServerSession(), manager);
    return &session->GetClientSession();
}

inline bool Nx2ImageTrace() {
    static const bool trace = std::getenv("EDEN_NX2_IMAGE_TRACE") != nullptr;
    return trace;
}

inline void TipcReplyWords(HLERequestContext& ctx, std::span<const u32> words) {
    IPC::ResponseBuilder rb{ctx, static_cast<u32>(2 + words.size())};
    rb.PushRaw<u32>(ResultSuccess.raw);
    for (const u32 w : words) {
        rb.Push<u32>(w);
    }
}

inline void TipcReplyWords(HLERequestContext& ctx, std::initializer_list<u32> words) {
    TipcReplyWords(ctx, std::span<const u32>{words.begin(), words.size()});
}

inline void TipcReplyResult(HLERequestContext& ctx, Result result) {
    IPC::ResponseBuilder rb{ctx, 2};
    rb.PushRaw<u32>(result.raw);
}

inline void TipcHandshake(HLERequestContext& ctx, std::string_view session) {
    const auto* w = ctx.CommandBuffer();
    LOG_INFO(Service, "{} TIPC 0 handshake {:#x}", session, u64{w[2]} | (u64{w[3]} << 32));
    TipcReplyWords(ctx, {w[2], w[3]});
}

template <class T>
inline void ReturnRawSession(Core::System& system, HLERequestContext& ctx, std::shared_ptr<T> iface) {
    auto& kernel = system.Kernel();
    auto& handles = ctx.GetThread().GetOwnerProcess()->GetHandleTable();
    Kernel::Handle handle{};
    const Result result = handles.Reserve(kernel, &handle);
    if (R_SUCCEEDED(result)) {
        auto* const client = CreateRawSession(system, ctx, std::move(iface));
        handles.Register(kernel, handle, client);
        if constexpr (!Nx2RetainRawSession<T>) {
            client->Close(kernel);
        }
    }
    IPC::ResponseBuilder rb{ctx, 2, 1, 0};
    rb.Push(result);
    ctx.CommandBuffer()[3] = handle;
}

class INx2GpuTimeSession final : public ServiceFramework<INx2GpuTimeSession> {
public:
    explicit INx2GpuTimeSession(Core::System& system_)
        : ServiceFramework{system_, "nx2:gpu_time"} {
        RegisterHandlersTipc({
            {0, &INx2GpuTimeSession::Handshake, "Handshake"},
            {11, &INx2GpuTimeSession::QueryApplicationGpuTimeSpan,
             "QueryApplicationGpuTimeSpan"},
        });
    }

private:
    void Handshake(HLERequestContext& ctx) {
        const auto* words = ctx.CommandBuffer();
        TipcReplyWords(ctx, {words[2], words[3]});
    }

    void QueryApplicationGpuTimeSpan(HLERequestContext& ctx) {
        IPC::ResponseBuilder rb{ctx, 2};
        rb.PushRaw<u32>(IPC::ResultNotSupported.raw);
    }
};

class INx2SyncptSession final : public ServiceFramework<INx2SyncptSession> {
public:
    explicit INx2SyncptSession(Core::System& system_)
        : ServiceFramework{system_, "nx2:syncpt"}, m_context{system_, "nx2:syncpt"} {
        RegisterHandlersTipc({
            {0, &INx2SyncptSession::Handshake, "Handshake"},
            {1, &INx2SyncptSession::GetCount, "GetEventSlotCount"},
            {22, &INx2SyncptSession::GetSlotEvent, "GetSyncPointEvent"},
            {103, &INx2SyncptSession::QueryCounter, "QueryCounter"},
            {201, &INx2SyncptSession::RequestSlotEvent, "RequestSyncPointEvent"},
            {202, &INx2SyncptSession::CancelSlotEvent, "CancelSyncPointEvent"},
            {21, &INx2SyncptSession::ReplySuccess, "ReserveEventSlots"},
        });
    }

    ~INx2SyncptSession() override {
        {
            std::scoped_lock lk{m_shared->mutex};
            m_shared->alive = false;
        }
        for (auto& [slot, request] : m_requests) {
            Cancel(request);
        }
        for (auto& [slot, event] : m_events) {
            m_context.CloseEvent(event);
        }
    }

private:
    void Handshake(HLERequestContext& ctx) {
        TipcHandshake(ctx, "nx2:syncpt");
    }

    void ReplySuccess(HLERequestContext& ctx) {
        WarnCompatibilityReply(ctx, "success without reserving slots");
        TipcReplyWords(ctx, {});
    }

    void GetCount(HLERequestContext& ctx) {
        WarnCompatibilityReply(ctx, "reports a provisional limit of 32 event slots");
        TipcReplyWords(ctx, {32});
    }

    void QueryCounter(HLERequestContext& ctx) {
        const u32 syncpoint = ~ctx.CommandBuffer()[2];
        const u64 value = syncpoint < HostSyncpoints
                              ? system.Host1x().GetSyncpointManager().GetGuestSyncpointValue(syncpoint)
                              : 0;
        LOG_DEBUG(Service, "nx2:syncpt 103 syncpoint={} value={:#x}", syncpoint, value);
        TipcReplyWords(ctx, {static_cast<u32>(value), static_cast<u32>(value >> 32), 0});
    }

    void GetSlotEvent(HLERequestContext& ctx) {
        const u32 slot = ctx.CommandBuffer()[2];
        auto*& event = m_events[slot];
        if (event == nullptr) {
            event = m_context.CreateEvent(fmt::format("nx2:syncpt:Slot{:x}", slot));
        }
        IPC::ResponseBuilder rb{ctx, 2, 1, 0};
        rb.Push(ResultSuccess);
        rb.PushCopyObjects(ctx, event->GetReadableEvent());
    }

    struct SlotRequest {
        u32 syncpoint{};
        std::atomic<bool> pending{};
        Tegra::Host1x::SyncpointManager::ActionHandle handle{};
    };

    struct SharedState {
        std::mutex mutex;
        bool alive{true};
    };

    void RequestSlotEvent(HLERequestContext& ctx) {
        const auto* cmd_buf = ctx.CommandBuffer();
        const u32 slot = cmd_buf[2];
        const u32 syncpoint = ~cmd_buf[3];
        const u64 value = u64{cmd_buf[4]} | (u64{cmd_buf[5]} << 32);
        const u32 mode = cmd_buf[6];
        LOG_DEBUG(Service, "nx2:syncpt TIPC 201 slot={:#x} syncpoint={} value={:#x} mode={}", slot,
                  syncpoint, value, mode);
        auto*& event = m_events[slot];
        if (event == nullptr) {
            event = m_context.CreateEvent(fmt::format("nx2:syncpt:Slot{:x}", slot));
        }
        if (syncpoint >= HostSyncpoints) {
            LOG_WARNING(Service, "nx2:syncpt TIPC 201 syncpoint {} out of range, signalling",
                        syncpoint);
            event->Signal(system.Kernel());
            TipcReplyWords(ctx, {});
            return;
        }
        auto& request = m_requests[slot];
        Cancel(request);
        event->Clear(system.Kernel());
        request.syncpoint = syncpoint;
        request.pending = true;
        auto& manager = system.Host1x().GetSyncpointManager();
        request.handle = manager.RegisterGuestAction(
            syncpoint, static_cast<u32>(value),
            [shared = m_shared, &kernel = system.Kernel(), &request, event] {
                std::scoped_lock lk{shared->mutex};
                if (!shared->alive) {
                    return;
                }
                event->Signal(kernel);
                request.pending = false;
            });
        TipcReplyWords(ctx, {});
    }

    void CancelSlotEvent(HLERequestContext& ctx) {
        const u32 slot = ctx.CommandBuffer()[2];
        LOG_DEBUG(Service, "nx2:syncpt TIPC 202 slot={:#x}", slot);
        if (auto it = m_requests.find(slot); it != m_requests.end()) {
            Cancel(it->second);
        }
        auto*& event = m_events[slot];
        if (event == nullptr) {
            event = m_context.CreateEvent(fmt::format("nx2:syncpt:Slot{:x}", slot));
        }
        event->Signal(system.Kernel());
        TipcReplyWords(ctx, {});
    }

    bool Cancel(SlotRequest& request) {
        if (request.pending.exchange(false)) {
            system.Host1x().GetSyncpointManager().DeregisterGuestAction(request.syncpoint,
                                                                        request.handle);
            return true;
        }
        return false;
    }

    KernelHelpers::ServiceContext m_context;
    std::map<u32, Kernel::KEvent*> m_events;
    std::map<u32, SlotRequest> m_requests;
    std::shared_ptr<SharedState> m_shared = std::make_shared<SharedState>();
};

class INx2GpuSession final : public ServiceFramework<INx2GpuSession> {
public:
    explicit INx2GpuSession(Core::System& system_)
        : ServiceFramework{system_, "nx2:gpu"}, m_context{system_, "nx2:gpu"} {
        RegisterHandlersTipc({
            {0, &INx2GpuSession::Handshake, "Handshake"},
            {11, &INx2GpuSession::GetIdRange, "GetIdRange (guessed)"},
            {12, &INx2GpuSession::GetIdEvent, "GetIdEvent (guessed)"},
            {21, &INx2GpuSession::Start, "Start (guessed)"},
            {22, &INx2GpuSession::OpenSubSession, "OpenSubSession (guessed)"},
            {33, &INx2GpuSession::GetCount33, "Unknown33 (u32 count)"},
            {41, &INx2GpuSession::CreateGraphicsDevice, "CreateGraphicsDevice"},
            {42, &INx2GpuSession::DestroyGraphicsDevice, "DestroyGraphicsDevice"},
            {201, &INx2GpuSession::GetUserPartition, "GetUserPartition (newer SDKs)"},
            {202, &INx2GpuSession::GetGsvPartition, "GetGsvPartition (newer SDKs)"},
            {203, &INx2GpuSession::GetVaRange, "GetVaRange (guessed)"},
            {101, &INx2GpuSession::SubRegisterMemory, "CreateGpuAccessibleMemory"},
            {102, &INx2GpuSession::SubDestroyMemory, "DestroyGpuAccessibleMemory (guessed)"},
            {211, &INx2GpuSession::SubSubmitJob, "NormalMapGpuMemory4K"},
            {212, &INx2GpuSession::SubModifyKind, "NormalModifyMemoryKind4K"},
            {213, &INx2GpuSession::SubUnmapJob, "NormalUnmapGpuMemory4K"},
            {214, &INx2GpuSession::SubCreateGpuOnlyRegion, "CreateSparseRegion"},
            {215, &INx2GpuSession::SubDestroySparseRegion, "DestroySparseRegion"},
            {216, &INx2GpuSession::SubSparseMap, "ExecuteSparseMapRequests"},
            {23, &INx2GpuSession::StubReplyZeroed, "Unknown23"},
            {24, &INx2GpuSession::StubReplyZeroed, "Unknown24"},
            {25, &INx2GpuSession::StubReplyZeroed, "Unknown25"},
            {34, &INx2GpuSession::StubReplyZeroed, "Unknown34"},
            {51, &INx2GpuSession::StubReplyZeroed, "Unknown51"},
            {8001, &INx2GpuSession::StubReplyZeroed, "Unknown8001"},
            {8002, &INx2GpuSession::StubReplyZeroed, "Unknown8002"},
            {8003, &INx2GpuSession::StubReplyZeroed, "Unknown8003"},
            {8004, &INx2GpuSession::StubReplyZeroed, "Unknown8004"},
        });
        if (LazySparseRegions()) {
            Tegra::Nx2SetSparseBacking(
                this, [this](u64 gpu_address, u64 size, const u8* data) {
                    BackSparseWrite(gpu_address, size, data);
                });
        }
    }

    ~INx2GpuSession() override {
        m_cold_hint_thread.request_stop();
        if (m_cold_hint_thread.joinable()) {
            m_cold_hint_thread.join();
        }
        Tegra::Nx2ClearSparseBacking(this);
        for (auto* event : m_events) {
            if (event != nullptr) {
                m_context.CloseEvent(event);
            }
        }
    }

private:
    using GpuCommands = Nvidia::Devices::Nx2GpuCommandScope;

    void Handshake(HLERequestContext& ctx) {
        TipcHandshake(ctx, "nx2:gpu");
    }

    static constexpr u32 NumIds = 32;

    Kernel::KEvent* EventFor(u32 id) {
        id %= NumIds;
        if (m_events[id] == nullptr) {
            m_events[id] = m_context.CreateEvent(fmt::format("nx2:gpu:Event{}", id));
        }
        return m_events[id];
    }

    void GetIdRange(HLERequestContext& ctx) {
        LOG_WARNING(Service, "(STUBBED) nx2:gpu TIPC 11, returning [0, {}]", NumIds - 1);
        TipcReplyWords(ctx, {0, NumIds - 1});
    }

    void GetIdEvent(HLERequestContext& ctx) {
        const u32 id = ctx.CommandBuffer()[2];
        LOG_WARNING(Service, "(STUBBED) nx2:gpu TIPC 12 id={}", id);
        IPC::ResponseBuilder rb{ctx, 2, 1, 0};
        rb.Push(ResultSuccess);
        rb.PushCopyObjects(ctx, EventFor(id)->GetReadableEvent());
    }

    void Start(HLERequestContext& ctx) {
        const u32 id = ctx.CommandBuffer()[2];
        LOG_WARNING(Service, "(STUBBED) nx2:gpu TIPC 21 id={}, signalling completion", id);
        EventFor(id)->Signal(system.Kernel());
        IPC::ResponseBuilder rb{ctx, 2};
        rb.Push(ResultSuccess);
    }

    void CreateGraphicsDevice(HLERequestContext& ctx) {
        const auto* b = ctx.CommandBuffer();
        const u64 name = u64{b[2]} | (u64{b[3]} << 32);
        const u64 flags = u64{b[4]} | (u64{b[5]} << 32);
        u32 id = 0;
        for (u32 candidate = 1; candidate < m_devices.size(); ++candidate) {
            if (!m_devices[candidate]) {
                m_devices[candidate] = true;
                id = candidate;
                break;
            }
        }
        LOG_INFO(Service, "nx2:gpu 41 create graphics device name={:#x} flags={:#x} -> id {}", name,
                 flags, id);
        if (id == 0) {
            IPC::ResponseBuilder rb{ctx, 2};
            rb.Push(Kernel::ResultOutOfResource);
            return;
        }
        TipcReplyWords(ctx, {id});
    }

    void DestroyGraphicsDevice(HLERequestContext& ctx) {
        const u32 id = ctx.CommandBuffer()[2] & 0xff;
        if (id < m_devices.size()) {
            m_devices[id] = false;
        }
        TipcReplyWords(ctx, {});
    }

    void GetCount33(HLERequestContext& ctx) {
        LOG_WARNING(Service, "(STUBBED) nx2:gpu TIPC 33 [2]={:#x}, returning 1", ctx.CommandBuffer()[2]);
        TipcReplyWords(ctx, {1});
    }

    void GetVaRange(HLERequestContext& ctx) {
        LOG_WARNING(Service, "(STUBBED) nx2:gpu TIPC 203 [2]={:#x}", ctx.CommandBuffer()[2]);
        constexpr u64 kind = 1;
        constexpr u64 start = 0x8000000ULL;
        constexpr u64 size = 0xC000000000ULL - start;
        TipcReplyWords(ctx, {static_cast<u32>(kind), static_cast<u32>(kind >> 32),
                             static_cast<u32>(start), static_cast<u32>(start >> 32),
                             static_cast<u32>(size), static_cast<u32>(size >> 32)});
    }

    void GetUserPartition(HLERequestContext& ctx) {
        LOG_WARNING(Service, "(STUBBED) nx2:gpu TIPC 201 [2]={:#x}", ctx.CommandBuffer()[2]);
        constexpr u64 first = 0x8000000ULL;
        constexpr u64 second = 0xC000000000ULL - first;
        TipcReplyWords(ctx, {static_cast<u32>(first), static_cast<u32>(first >> 32),
                             static_cast<u32>(second), static_cast<u32>(second >> 32)});
    }

    void GetGsvPartition(HLERequestContext& ctx) {
        LOG_WARNING(Service, "(STUBBED) nx2:gpu TIPC 202 [2]={:#x}, empty", ctx.CommandBuffer()[2]);
        TipcReplyWords(ctx, {~0U, ~0U, 0, 0});
    }

    void OpenSubSession(HLERequestContext& ctx) {
        LOG_WARNING(Service, "(STUBBED) nx2:gpu TIPC 22, returning a sub-session on nx2:gpu");
        ReturnRawSession(system, ctx, std::static_pointer_cast<INx2GpuSession>(shared_from_this()));
    }

    void SubRegisterMemory(HLERequestContext& ctx) {
        const auto* b = ctx.CommandBuffer();
        const u64 start = u64{b[2]} | (u64{b[3]} << 32);
        const u64 last = u64{b[4]} | (u64{b[5]} << 32);
        LOG_DEBUG(Service, "nx2:gpu sub 101 start={:#x} last={:#x} [6]={:#x} [7]={:#x}", start,
                    last, b[6], b[7]);
        if (last > start) {
            Nvidia::Devices::Nx2GpuMemoryRegistry::Get().Register(start, last - start + 1);
        }
        const u32 handle = m_next_memory_handle++;
        m_memory[handle] = {start, last - start + 1};
        if (Nx2ImageTrace()) {
            LOG_INFO(Service, "nx2:gpu mapping register handle={} cpu={:#x} size={:#x}",
                     handle, start, last - start + 1);
        }
        TipcReplyWords(ctx, {handle});
    }

    template <size_t Slot>
    void SubSlotJob(HLERequestContext& ctx) {
        const auto* w = ctx.CommandBuffer();
        LOG_DEBUG(Service, "(STUBBED) nx2:gpu {} words {:08x} slot={}", ctx.GetCommand(),
                 fmt::join(std::span<const u32>{w + 2, 18}, " "), w[Slot]);
        EventFor(w[Slot])->Signal(system.Kernel());
        IPC::ResponseBuilder rb{ctx, 2};
        rb.Push(ResultSuccess);
    }

    void SubSubmitJob(HLERequestContext& ctx) {
        const auto* cmd_buf = ctx.CommandBuffer();
        const u32 slot = cmd_buf[17];
        const u64 a = u64{cmd_buf[3]} | (u64{cmd_buf[4]} << 32);
        const u64 b = u64{cmd_buf[5]} | (u64{cmd_buf[6]} << 32);
        const u64 c = u64{cmd_buf[8]} | (u64{cmd_buf[9]} << 32);
        const u32 handle = cmd_buf[7];
        LOG_DEBUG(Service, "nx2:gpu 211 map [{:#x}, {:#x}] handle={} offset={:#x} slot={}", a, b,
                 handle, c, slot);
        if (const auto it = m_memory.find(handle); it != m_memory.end() && b > a) {
            const u64 cpu = it->second.address + c;
            if (Nx2ImageTrace()) {
                LOG_INFO(Service, "nx2:gpu mapping job handle={} gpu={:#x} cpu={:#x} size={:#x}",
                         handle, a, cpu, b - a + 1);
            }
            Nvidia::Devices::Nx2GpuMemoryRegistry::Get().MapAt(a, cpu, b - a + 1);
        } else {
            LOG_WARNING(Service, "nx2:gpu 211 map of unknown handle {}", handle);
        }
        EventFor(slot)->Signal(system.Kernel());
        IPC::ResponseBuilder rb{ctx, 2};
        rb.Push(ResultSuccess);
    }

    void SubModifyKind(HLERequestContext& ctx) {
        const auto* w = ctx.CommandBuffer();
        const u64 first = u64{w[3]} | (u64{w[4]} << 32);
        const u64 last = u64{w[5]} | (u64{w[6]} << 32);
        const u32 kind = w[7] & 0xff;
        LOG_DEBUG(Service, "nx2:gpu 212 modify [{:#x}, {:#x}] kind={:#x} fallback={:#x} slot={}",
                  first, last, kind, w[8] & 0xff, w[10]);
        EventFor(w[10])->Signal(system.Kernel());
        TipcReplyWords(ctx, {kind});
    }

    void SubUnmapJob(HLERequestContext& ctx) {
        const auto* w = ctx.CommandBuffer();
        const u64 first = u64{w[3]} | (u64{w[4]} << 32);
        const u64 last = u64{w[5]} | (u64{w[6]} << 32);
        LOG_DEBUG(Service, "nx2:gpu 213 unmap [{:#x}, {:#x}] slot={}", first, last, w[8]);
        if (last > first) {
            Nvidia::Devices::Nx2GpuMemoryRegistry::Get().Unmap(first, last - first + 1);
        }
        SignalAfterGpu(w[8]);
        IPC::ResponseBuilder rb{ctx, 2};
        rb.Push(ResultSuccess);
    }

    void SignalAfterGpu(u32 slot) {
        auto* const event = EventFor(slot);
        auto self = std::static_pointer_cast<INx2GpuSession>(shared_from_this());
        GpuCommands::Run(system.GPU(),
                         [self = std::move(self), event] { event->Signal(self->system.Kernel()); });
    }

    void SubDestroyMemory(HLERequestContext& ctx) {
        const auto* w = ctx.CommandBuffer();
        const u32 handle = w[2];
        if (const auto it = m_memory.find(handle); it != m_memory.end()) {
            const auto [address, size] = it->second;
            if (Nx2ImageTrace()) {
                LOG_INFO(Service, "nx2:gpu mapping destroy handle={} cpu={:#x} size={:#x}",
                         handle, address, size);
            }
            LOG_DEBUG(Service, "nx2:gpu 102 destroy handle={} [{:#x}, +{:#x}] slot={}", handle,
                      address, size, w[3]);
            if (size != 0) {
                Nvidia::Devices::Nx2GpuMemoryRegistry::Get().Unregister(address, size);
            }
            m_memory.erase(it);
        } else {
            LOG_WARNING(Service, "nx2:gpu 102 destroy of unknown handle {}", handle);
        }
        SignalAfterGpu(w[3]);
        IPC::ResponseBuilder rb{ctx, 2};
        rb.Push(ResultSuccess);
    }

    void SubCreateGpuOnlyRegion(HLERequestContext& ctx) {
        GpuCommands::Execute([&] {
            const auto* w = ctx.CommandBuffer();
            const u64 start = u64{w[3]} | (u64{w[4]} << 32);
            const u64 last = u64{w[5]} | (u64{w[6]} << 32);
            const u32 slot = w[11];
            LOG_DEBUG(Service, "nx2:gpu 214 words {:#x} {:#x} {:#x} {:#x} {:#x} {:#x} {:#x} {:#x} {:#x} {:#x} {:#x} {:#x}",
                     w[1], w[2], w[3], w[4], w[5], w[6], w[7], w[8], w[9], w[10], w[11], w[12]);
            if (last > start && ((last + 1 - start) % Core::Memory::YUZU_PAGESIZE) == 0) {
                const u64 size = last + 1 - start;
                std::scoped_lock lk{m_region_mutex};
                FreeReleasedRegions();
                if ((w[7] & SparseRegionFlag) != 0 && LazySparseRegions()) {
                    if (Nvidia::Devices::Nx2GpuMemoryRegistry::Get().CreateSparse(start, size)) {
                        m_sparse_regions.emplace(start, SparseRegion{size, ++m_sparse_generation});
                        GpuCommands::Run(system.GPU(), [start, size] {
                            Tegra::Nx2SparseRegionCreated(start, size, SparseBlockSize);
                        });
                        Tegra::Nx2AddSparseSpan(start, size);
                        LOG_INFO(Service, "nx2:gpu 214 sparse region [{:#x}, {:#x}] backed as the GPU writes it",
                                 start, last);
                    }
                } else if (const auto address = BackGpuOnlyRegion(start, size)) {
                    Nvidia::Devices::Nx2GpuMemoryRegistry::Get().MapAt(start, *address, size);
                    LOG_INFO(Service, "nx2:gpu 214 GPU-only region [{:#x}, {:#x}] backed at {:#x} "
                                      "({} MiB of GPU-only memory in use, peak {} MiB)",
                             start, last, *address, m_gpu_only_bytes >> 20, m_gpu_only_peak >> 20);
                }
            } else {
                LOG_WARNING(Service, "nx2:gpu 214 unexpected region [{:#x}, {:#x}]", start, last);
            }
            SignalAfterGpu(slot);
            IPC::ResponseBuilder rb{ctx, 2};
            rb.Push(ResultSuccess);
        });
    }

    void SubDestroySparseRegion(HLERequestContext& ctx) {
        GpuCommands::Execute([&] {
            const auto* w = ctx.CommandBuffer();
            const u64 first = u64{w[3]} | (u64{w[4]} << 32);
            const u64 last = u64{w[5]} | (u64{w[6]} << 32);
            LOG_DEBUG(Service, "nx2:gpu 215 destroy sparse region [{:#x}, {:#x}] words {:#x} {:#x} {:#x} {:#x}",
                     first, last, w[1], w[2], w[7], w[8]);
            std::scoped_lock lk{m_region_mutex};
            FreeReleasedRegions();
            if (last > first) {
                const u64 size = last - first + 1;
                auto& registry = Nvidia::Devices::Nx2GpuMemoryRegistry::Get();
                const auto sparse = m_sparse_regions.find(first);
                bool released = true;
                if (sparse == m_sparse_regions.end()) {
                    registry.Unmap(first, size);
                } else if (sparse->second.size == size && registry.DestroySparse(first, size)) {
                    m_sparse_regions.erase(sparse);
                    m_region_cv.notify_all();
                    GpuCommands::Run(system.GPU(), [first] { Tegra::Nx2SparseRegionDestroyed(first); });
                } else {
                    LOG_ERROR(Service, "nx2:gpu 215 range [{:#x}, {:#x}] does not match its sparse region",
                              first, last);
                    released = false;
                }
                for (auto region = m_gpu_only_regions.lower_bound(first);
                     released && region != m_gpu_only_regions.end() && region->first <= last;) {
                    if (region->first + region->second.size - 1 > last) {
                        ++region;
                        continue;
                    }
                    auto done = std::make_shared<std::atomic<bool>>(false);
                    registry.ReleaseBacking(region->second.cpu_address, region->second.size,
                                            [&sys = system, done] {
                        GpuCommands::Run(sys.GPU(), [done] { done->store(true, std::memory_order_release); });
                    });
                    m_released_regions.push_back({std::move(region->second), done});
                    region = m_gpu_only_regions.erase(region);
                }
            }
            SignalAfterGpu(w[8]);
            IPC::ResponseBuilder rb{ctx, 2};
            rb.Push(ResultSuccess);
        });
    }

    void SubSparseMap(HLERequestContext& ctx) {
        const auto* w = ctx.CommandBuffer();
        const auto data = ctx.BufferDescriptorA().empty() ? std::span<const u8>{} : ctx.ReadBufferA(0);
        const u64 stride = u64{w[11]} | (u64{w[12]} << 32);
        const u64 output_size = ctx.BufferDescriptorB().empty() ? 0 :
                                    ctx.BufferDescriptorB()[0].Size();
        const auto requests = Nx2ParseSparseMapRequests(data, stride, output_size);
        std::vector<u8> kinds;
        if (requests) {
            kinds = GpuCommands::ExecuteOnGpu(system.GPU(), [&] {
                std::vector<u8> accepted;
                accepted.reserve(requests->size());
                std::scoped_lock lk{m_region_mutex};
                FreeReleasedRegions();
                for (const auto& request : *requests) {
                    if (!ApplySparseMapRequest(request)) {
                        break;
                    }
                    accepted.push_back(request.kind);
                }
                return accepted;
            });
        }
        if (!kinds.empty()) {
            ctx.WriteBufferB(kinds.data(), kinds.size(), 0);
        }
        if (!requests || kinds.size() != requests->size()) {
            LOG_WARNING(Service, "nx2:gpu 216 accepted {} requests before invalid input or conflict",
                        kinds.size());
        }
        SignalAfterGpu(w[14]);
        const u64 count = kinds.size();
        IPC::ResponseBuilder rb{ctx, 4};
        rb.PushRaw<u32>(requests && count == requests->size() ? ResultSuccess.raw : ResultUnknown.raw);
        rb.Push<u32>(static_cast<u32>(count));
        rb.Push<u32>(static_cast<u32>(count >> 32));
    }

    bool InGpuOnlyRegion(u64 gpu_address, u64 size) const {
        auto region = m_gpu_only_regions.upper_bound(gpu_address);
        if (region == m_gpu_only_regions.begin()) {
            return false;
        }
        --region;
        const u64 offset = gpu_address - region->first;
        return offset < region->second.size && size <= region->second.size - offset;
    }

    bool ApplySparseMapRequest(const Nx2SparseMapRequest& request) {
        if (request.size == 0) {
            return true;
        }
        if (!request.Valid()) {
            return false;
        }
        u64 cpu_address{};
        if (request.memory_handle != 0 && InGpuOnlyRegion(request.gpu_address, request.size)) {
            static const bool map_anyway = std::getenv("EDEN_NX2_SPARSE_MAP_GPU_ONLY") != nullptr;
            if (!map_anyway) {
                static u32 logged{};
                if (logged++ < 16) {
                    LOG_INFO(Service, "nx2:gpu 216 map [{:#x}, +{:#x}] of memory {} offset {:#x} "
                                      "into a GPU-only region: keeping its backing",
                             request.gpu_address, request.size, request.memory_handle,
                             request.offset);
                }
                return true;
            }
        }
        if (request.memory_handle != 0) {
            const auto memory = m_memory.find(request.memory_handle);
            if (memory == m_memory.end()) {
                return false;
            }
            const auto backing = request.Backing(memory->second.address, memory->second.size);
            if (!backing) {
                return false;
            }
            cpu_address = *backing;
        }
        auto& registry = Nvidia::Devices::Nx2GpuMemoryRegistry::Get();
        auto region = m_sparse_regions.upper_bound(request.gpu_address);
        if (region != m_sparse_regions.begin()) {
            --region;
            if (request.gpu_address - region->first >= region->second.size) {
                region = m_sparse_regions.end();
            }
        } else {
            region = m_sparse_regions.end();
        }
        if (region == m_sparse_regions.end() && request.memory_handle == 0) {
            auto backing = m_gpu_only_regions.upper_bound(request.gpu_address);
            if (backing != m_gpu_only_regions.begin()) {
                --backing;
                const u64 offset = request.gpu_address - backing->first;
                if (offset < backing->second.size && request.size <= backing->second.size - offset) {
                    cpu_address = backing->second.cpu_address + offset;
                }
            }
        }
        if (!registry.MapSparseTile(request.gpu_address, cpu_address, request.size)) {
            return false;
        }
        if (region == m_sparse_regions.end()) {
            return true;
        }
        const u64 start = region->first;
        auto& state = region->second;
        if (!state.tiles) {
            state.StartTiles();
            m_region_cv.notify_all();
            for (auto backing = m_gpu_only_regions.lower_bound(start);
                 backing != m_gpu_only_regions.end() && backing->first - start < state.size;) {
                auto done = std::make_shared<std::atomic<bool>>(false);
                registry.ReleaseBacking(backing->second.cpu_address, backing->second.size,
                                        [&sys = system, done] {
                    GpuCommands::Run(sys.GPU(), [done] { done->store(true, std::memory_order_release); });
                });
                m_released_regions.push_back({std::move(backing->second), done});
                backing = m_gpu_only_regions.erase(backing);
            }
            GpuCommands::Run(system.GPU(), [start, size = state.size] {
                Tegra::Nx2SparseRegionCreated(start, size, SparseBlockSize);
            });
        }
        const u64 offset = request.gpu_address - start;
        const bool mapped = request.memory_handle != 0;
        if (mapped) {
            state.MarkWritten(offset, request.size);
        }
        GpuCommands::Run(system.GPU(), [start, offset, size = request.size, mapped] {
            if (mapped) {
                for (u64 block = offset / SparseBlockSize;
                     block <= (offset + size - 1) / SparseBlockSize; ++block) {
                    Tegra::Nx2SparseBlockWritten(start, block);
                }
            }
            Tegra::Nx2SparseTilesMapped(start, offset, size, mapped);
        });
        return true;
    }

    static bool IsAllZero(const u8* data, size_t size) {
        size_t i = 0;
        for (; i + sizeof(u64) <= size; i += sizeof(u64)) {
            u64 word;
            std::memcpy(&word, data + i, sizeof(word));
            if (word != 0) {
                return false;
            }
        }
        for (; i < size; ++i) {
            if (data[i] != 0) {
                return false;
            }
        }
        return true;
    }

    void FreeReleasedRegions() {
        auto* const process = system.ApplicationProcess();
        std::erase_if(m_released_regions, [&](ReleasedRegion& released) {
            if (!released.done->load(std::memory_order_acquire)) {
                return false;
            }
            auto& region = released.region;
            const bool freed = Nx2TryReleaseBacking(
                [&] {
                    return process != nullptr &&
                           R_SUCCEEDED(process->GetPageTable().UnmapPageGroup(
                               region.cpu_address, *region.pages, Kernel::KMemoryState::IoMemory));
                },
                [&] { region.pages->Close(system.Kernel()); });
            if (!freed) {
                LOG_ERROR(Service, "nx2:gpu could not unmap GPU-only backing {:#x}+{:#x}",
                          region.cpu_address, region.size);
                return false;
            }
            m_gpu_only_bytes -= region.size;
            return true;
        });
    }

    struct MappedBacking {
        u64 address;
        u64 size;
        std::unique_ptr<Kernel::KPageGroup> pages;
    };

    std::optional<MappedBacking> AllocateGpuOnlyBacking(u64 size, bool log_failure, bool clear) {
        using Core::Memory::YUZU_PAGESIZE;
        auto& kernel_core = system.Kernel();
        auto* const process = system.ApplicationProcess();
        if (process == nullptr) {
            return std::nullopt;
        }
        auto pg = std::make_unique<Kernel::KPageGroup>(
            kernel_core, std::addressof(kernel_core.GetSystemSystemResource().GetBlockInfoManager()));
        if (R_FAILED(kernel_core.MemoryManager().AllocateAndOpen(
                pg.get(), size / YUZU_PAGESIZE,
                Kernel::KMemoryManager::EncodeOption(Kernel::KMemoryManager::Pool::SystemNonSecure,
                                                     Kernel::KMemoryManager::Direction::FromBack),
                false))) {
            if (log_failure) {
                auto& manager = kernel_core.MemoryManager();
                using Pool = Kernel::KMemoryManager::Pool;
                LOG_ERROR(Service,
                          "nx2:gpu 214 could not allocate {:#x} bytes (system non-secure pool {} of "
                          "{} MiB free, application pool {} of {} MiB free)",
                          size, manager.GetFreeSize(Pool::SystemNonSecure) >> 20,
                          manager.GetSize(Pool::SystemNonSecure) >> 20,
                          manager.GetFreeSize(Pool::Application) >> 20,
                          manager.GetSize(Pool::Application) >> 20);
            }
            return std::nullopt;
        }
        if (clear) {
            for (const auto& block : *pg) {
                system.DeviceMemory().buffer.ClearBackingRegion(
                    GetInteger(block.GetAddress()) - Core::DramMemoryMap::Base, block.GetSize(), 0);
            }
        }
        auto& page_table = process->GetPageTable();
        const u64 region_start = GetInteger(page_table.GetAliasCodeRegionStart());
        const u64 region_size = page_table.GetAliasCodeRegionSize();
        constexpr u64 Alignment = 0x200000;
        const u64 slots = region_size / Alignment;
        for (u64 i = 0; i < slots; ++i) {
            const u64 offset = ((m_alias_hint.load(std::memory_order_relaxed) + i) % slots) * Alignment;
            if (offset + size > region_size) {
                continue;
            }
            const Common::ProcessAddress address{region_start + offset};
            if (R_SUCCEEDED(page_table.MapPageGroup(address, *pg, Kernel::KMemoryState::IoMemory,
                                                    Kernel::KMemoryPermission::UserReadWrite))) {
                m_alias_hint.store((offset + Common::AlignUp(size, Alignment)) / Alignment,
                                   std::memory_order_relaxed);
                return MappedBacking{GetInteger(address), size, std::move(pg)};
            }
        }
        LOG_ERROR(Service, "nx2:gpu 214 no room for {:#x} bytes in the alias code region "
                           "[{:#x}, +{:#x})", size, region_start, region_size);
        pg->Close(kernel_core);
        return std::nullopt;
    }

    void RegisterGpuOnlyBacking(u64 gpu_address, MappedBacking&& backing) {
        m_gpu_only_regions[gpu_address] = {backing.address, backing.size, std::move(backing.pages)};
        m_gpu_only_bytes += backing.size;
        m_gpu_only_peak = (std::max)(m_gpu_only_peak, m_gpu_only_bytes);
    }

    std::optional<u64> BackGpuOnlyRegion(u64 gpu_address, u64 size) {
        if (const auto it = m_gpu_only_regions.find(gpu_address); it != m_gpu_only_regions.end()) {
            auto& registry = Nvidia::Devices::Nx2GpuMemoryRegistry::Get();
            registry.Unmap(gpu_address, it->second.size);
            auto done = std::make_shared<std::atomic<bool>>(false);
            registry.ReleaseBacking(it->second.cpu_address, it->second.size, [&sys = system, done] {
                GpuCommands::Run(sys.GPU(), [done] { done->store(true, std::memory_order_release); });
            });
            m_released_regions.push_back({std::move(it->second), done});
            m_gpu_only_regions.erase(it);
        }
        auto backing = AllocateGpuOnlyBacking(size, true, false);
        if (!backing) {
            return std::nullopt;
        }
        const u64 address = backing->address;
        RegisterGpuOnlyBacking(gpu_address, std::move(*backing));
        return address;
    }

    void BackSparseWrite(u64 gpu_address, u64 size, const u8* data) {
        if (size == 0 || size > (std::numeric_limits<u64>::max)() - gpu_address) {
            return;
        }
        struct Pending {
            u64 region;
            SparseRegion::PendingBlock block;
        };
        std::vector<Pending> todo;
        const u64 end = gpu_address + size;
        auto for_regions = [&](auto&& fn) {
            auto it = m_sparse_regions.upper_bound(gpu_address);
            if (it != m_sparse_regions.begin()) {
                --it;
            }
            for (; it != m_sparse_regions.end() && it->first < end; ++it) {
                auto& [start, region] = *it;
                if (start + region.size <= gpu_address) {
                    continue;
                }
                fn(start, region, ((std::max)(gpu_address, start) - start) / SparseBlockSize,
                   ((std::min)(end, start + region.size) - 1 - start) / SparseBlockSize);
            }
        };
        bool waits_for_other = false;
        u64 zero_bytes = 0;
        {
            std::unique_lock lk{m_region_mutex};
            for_regions([&](u64 start, SparseRegion& region, u64 first, u64 last) {
                for (u64 block = first; block <= last; ++block) {
                    if (!region.tiles && block < region.blocks.size() &&
                        region.blocks[block] == SparseRegion::Block::Empty && data != nullptr) {
                        const u64 block_begin = start + block * SparseBlockSize;
                        const u64 write_begin = (std::max)(gpu_address, block_begin);
                        const u64 write_end = (std::min)(
                            {end, block_begin + SparseBlockSize, start + region.size});
                        const u8* const bytes = data + (write_begin - gpu_address);
                        if (IsAllZero(bytes, write_end - write_begin) &&
                            !Tegra::Nx2SparseBlockIsWritten(start, block)) {
                            zero_bytes += write_end - write_begin;
                            continue;
                        }
                    }
                    if (const auto pending = region.BeginBacking(block)) {
                        todo.push_back({start, *pending});
                    } else if (region.blocks[block] == SparseRegion::Block::Pending) {
                        waits_for_other = true;
                    }
                }
            });
        }
        if (zero_bytes != 0) {
            std::scoped_lock lk{m_region_mutex};
            const u64 before = m_sparse_zero_bytes;
            m_sparse_zero_bytes += zero_bytes;
            if (before == 0 || (before >> 28) != (m_sparse_zero_bytes >> 28)) {
                LOG_INFO(Service, "nx2:gpu {} MiB of zeros over unwritten sparse blocks left out "
                                  "(they read zero without memory)",
                         m_sparse_zero_bytes >> 20);
            }
        }
        for (const auto& [start, block] : todo) {
            auto backing = AllocateGpuOnlyBacking(block.size, false, true);
            bool stale = false;
            {
                std::scoped_lock lk{m_region_mutex};
                const auto it = m_sparse_regions.find(start);
                if (it == m_sparse_regions.end() || !it->second.IsPending(block)) {
                    stale = true;
                } else if (!backing) {
                    auto& region = it->second;
                    region.FinishBacking(block, false);
                    if (!region.warned) {
                        region.warned = true;
                        LOG_WARNING(Service, "nx2:gpu sparse region at {:#x}: pool exhausted, GPU writes "
                                             "to its unbacked blocks are dropped",
                                    start);
                    }
                } else {
                    const u64 block_address = start + block.index * SparseBlockSize;
                    const u64 address = backing->address;
                    const bool published = Nvidia::Devices::Nx2GpuMemoryRegistry::Get().BackSparse(
                        block_address, address, block.size);
                    it->second.FinishBacking(block, published);
                    if (published) {
                        RegisterGpuOnlyBacking(block_address, std::move(*backing));
                        Tegra::Nx2SparseBlockWritten(start, block.index);
                        m_sparse_backed_bytes += block.size;
                    } else {
                        stale = true;
                    }
                    if (published && (++m_sparse_blocks == 1 || (m_sparse_blocks % 64) == 0)) {
                        LOG_INFO(Service, "nx2:gpu {} sparse blocks backed ({} MiB); {} MiB of GPU-only "
                                          "memory in use, peak {} MiB",
                                 m_sparse_blocks, m_sparse_backed_bytes >> 20, m_gpu_only_bytes >> 20,
                                 m_gpu_only_peak >> 20);
                    }
                }
            }
            m_region_cv.notify_all();
            if (stale && backing) {
                auto* const process = system.ApplicationProcess();
                const bool freed = Nx2TryReleaseBacking(
                    [&] {
                        return process != nullptr &&
                               R_SUCCEEDED(process->GetPageTable().UnmapPageGroup(
                                   Common::ProcessAddress{backing->address}, *backing->pages,
                                   Kernel::KMemoryState::IoMemory));
                    },
                    [&] { backing->pages->Close(system.Kernel()); });
                if (!freed) {
                    std::scoped_lock lk{m_region_mutex};
                    m_gpu_only_bytes += backing->size;
                    m_released_regions.push_back(
                        {{backing->address, backing->size, std::move(backing->pages)},
                         std::make_shared<std::atomic<bool>>(true)});
                }
            }
        }
        if (waits_for_other) {
            std::unique_lock lk{m_region_mutex};
            m_region_cv.wait(lk, [&] {
                bool pending = false;
                for_regions([&](u64, SparseRegion& region, u64 first, u64 last) {
                    for (u64 block = first; block <= last; ++block) {
                        pending |= region.blocks[block] == SparseRegion::Block::Pending;
                    }
                });
                return !pending;
            });
        }
    }

    static bool LazySparseRegions() {
        static const bool lazy = [] {
            const char* value = std::getenv("EDEN_NX2_SPARSE_LAZY");
            return value == nullptr || value[0] != '0';
        }();
        return lazy;
    }

    static constexpr u32 SparseRegionFlag = 0x200;
    using SparseRegion = Nx2SparseRegion;
    static constexpr u64 SparseBlockSize = SparseRegion::BlockSize;
    std::map<u64, SparseRegion> m_sparse_regions;
    u64 m_sparse_generation{};
    u64 m_sparse_blocks{};
    u64 m_sparse_backed_bytes{};
    u64 m_sparse_zero_bytes{};
    u64 m_gpu_only_bytes{};
    u64 m_gpu_only_peak{};
    std::atomic<u64> m_alias_hint{};
    std::recursive_mutex m_region_mutex;
    std::condition_variable_any m_region_cv;

    struct GpuOnlyRegion {
        u64 cpu_address;
        u64 size;
        std::unique_ptr<Kernel::KPageGroup> pages;
    };
    struct ReleasedRegion {
        GpuOnlyRegion region;
        std::shared_ptr<std::atomic<bool>> done;
    };
    std::map<u64, GpuOnlyRegion> m_gpu_only_regions;
    std::vector<ReleasedRegion> m_released_regions;

    struct GpuMemory {
        u64 address;
        u64 size;
    };

    KernelHelpers::ServiceContext m_context;
    std::array<Kernel::KEvent*, NumIds> m_events{};
    std::map<u32, GpuMemory> m_memory;
    u32 m_next_memory_handle{1};
    std::array<bool, 64> m_devices{};

    void HintColdBacking() {
        struct Range {
            u64 physical_offset;
            u64 virtual_address;
            u64 size;
        };
        std::vector<Range> ranges;
        {
            std::scoped_lock lk{m_region_mutex};
            for (const auto& [gpu_address, region] : m_gpu_only_regions) {
                u64 virtual_address = region.cpu_address;
                for (const auto& block : *region.pages) {
                    ranges.push_back({GetInteger(block.GetAddress()) - Core::DramMemoryMap::Base,
                                      virtual_address, block.GetSize()});
                    virtual_address += block.GetSize();
                }
            }
        }
        auto& buffer = system.DeviceMemory().buffer;
        for (const Range& range : ranges) {
            buffer.HintCold(range.physical_offset, range.size, range.virtual_address);
        }
    }
    std::jthread m_cold_hint_thread{[this](std::stop_token stop) {
        Common::SetCurrentThreadName("nx2:ColdHint");
        Common::SetCurrentThreadPriority(Common::ThreadPriority::Low);
        while (!stop.stop_requested()) {
            for (int i = 0; i < 30 && !stop.stop_requested(); ++i) {
                std::this_thread::sleep_for(std::chrono::seconds{1});
            }
            if (!stop.stop_requested()) {
                HintColdBacking();
            }
        }
    }};
};

struct Nx2NativeObjects {
    struct Memory {
        u64 size{};
        u64 address{};
        u64 bound_size{};
        bool bound{};
    };
    struct Image {
        u32 memory{};
        std::array<u32, 16> preference{};
        u64 size{};
        u32 count{1};
        u64 offset{};
        bool window_pool{};
        bool decoder{};
        std::shared_ptr<std::mutex> decoder_mutex;
    };
    struct Mapping {
        u32 memory;
        u32 image;
        u32 address_space;
        u64 first;
        u64 last;
        u64 lease;
    };

    std::optional<u32> TakeMemoryId() {
        if (next_memory == ~u32{0}) {
            return std::nullopt;
        }
        return next_memory++;
    }

    std::optional<u32> TakeImageIds(u32 count) {
        if (count == 0 || count > ~u32{0} - next_image) {
            return std::nullopt;
        }
        const u32 first = next_image;
        next_image += count;
        return first;
    }

    static void WarnOutsideMemory(const char* where, u32 image, u64 offset, u64 size,
                                  u64 memory_size) {
        static std::atomic<bool> warned{};
        if (!warned.exchange(true, std::memory_order_relaxed)) {
            LOG_WARNING(Service,
                        "nx2:gsv {} decoder image {} at {:#x}+{:#x} outside its memory of {:#x}: "
                        "skipped",
                        where, image, offset, size, memory_size);
        }
    }

    static u64 Limit(const Memory& memory) {
        return memory.bound ? std::min(memory.size, memory.bound_size) : memory.size;
    }

    static bool Holds(const Memory& memory, u64 offset, u64 size) {
        const u64 limit = Limit(memory);
        return offset <= limit && size <= limit - offset;
    }

    bool IsOtherImage(u32 id) {
        std::scoped_lock lk{mutex};
        const auto image = images.find(id);
        return image != images.end() && !(image->second.decoder && image->second.decoder_mutex);
    }

    std::shared_ptr<std::mutex> DecoderMutex(u32 id) {
        std::scoped_lock lk{mutex};
        const auto image = images.find(id);
        if (image == images.end() || !image->second.decoder) {
            return nullptr;
        }
        return image->second.decoder_mutex;
    }

    template <class Predicate>
    std::vector<u64> TakeMappingLeases(Predicate predicate) {
        std::vector<u64> leases;
        std::erase_if(mappings, [&](const Mapping& mapping) {
            if (!predicate(mapping)) {
                return false;
            }
            leases.push_back(mapping.lease);
            return true;
        });
        return leases;
    }

    template <class Predicate>
    void ReleaseMappings(Predicate predicate) {
        for (const u64 lease : TakeMappingLeases(predicate)) {
            Nvidia::Devices::Nx2GpuMemoryRegistry::Get().ReleaseNative(lease);
        }
    }

    ~Nx2NativeObjects() {
        ReleaseMappings([](const Mapping&) { return true; });
    }

    std::mutex mutex;
    std::vector<Mapping> mappings;
    std::map<u32, Memory> memories;
    std::map<u32, Image> images;
    u32 next_memory{1};
    u32 next_image{1};
};

class INx2ChatGsvSession final : public ServiceFramework<INx2ChatGsvSession> {
public:
    explicit INx2ChatGsvSession(Core::System& system_)
        : ServiceFramework{system_, "nx2:chat:gsv"}, m_context{system_, "nx2:chat:gsv"} {
        RegisterHandlersTipc({
            {1, &INx2ChatGsvSession::GetEventId, "GetEventId (guessed)"},
            {11, &INx2ChatGsvSession::GetEvent, "GetEvent (guessed)"},
            {103, &INx2ChatGsvSession::Succeed, "OpenVirtualDisplay"},
            {121, &INx2ChatGsvSession::Succeed, "CreateMetadataPool"},
        });
    }

    ~INx2ChatGsvSession() override {
        for (auto& [id, event] : m_events) {
            m_context.CloseEvent(event);
        }
    }

private:
    void GetEventId(HLERequestContext& ctx) {
        LOG_WARNING(Service, "(STUBBED) nx2:chat:gsv TIPC 1, returning id 0");
        TipcReplyWords(ctx, {0});
    }

    void GetEvent(HLERequestContext& ctx) {
        const u32 id = ctx.CommandBuffer()[2];
        LOG_WARNING(Service, "(STUBBED) nx2:chat:gsv TIPC 11 id={}, returning an event", id);
        auto*& event = m_events[id];
        if (event == nullptr) {
            event = m_context.CreateEvent(fmt::format("nx2:chat:gsv:Event{}", id));
        }
        IPC::ResponseBuilder rb{ctx, 2, 1, 0};
        rb.Push(ResultSuccess);
        rb.PushCopyObjects(ctx, event->GetReadableEvent());
    }

    void Succeed(HLERequestContext& ctx) {
        const auto* w = ctx.CommandBuffer();
        LOG_DEBUG(Service, "nx2:chat:gsv TIPC {} [2]={:#x} [3]={:#x} [4]={:#x}", ctx.GetCommand(), w[2],
                  w[3], w[4]);
        IPC::ResponseBuilder rb{ctx, 2};
        rb.Push(ResultSuccess);
    }

    KernelHelpers::ServiceContext m_context;
    std::map<u32, Kernel::KEvent*> m_events;
};

class INx2CameraSession final : public ServiceFramework<INx2CameraSession> {
public:
    explicit INx2CameraSession(Core::System& system_)
        : ServiceFramework{system_, "nx2:camera"}, m_context{system_, "nx2:camera"} {
        RegisterHandlers({
            {3, &INx2CameraSession::OpenCamera, "OpenCamera"},
            {21, &INx2CameraSession::GetCameraEvent, "GetCameraEvent"},
            {29, &INx2CameraSession::CheckImagePreference, "CheckImagePreference"},
        });
        m_event = m_context.CreateEvent("nx2:camera:Event");
    }

    ~INx2CameraSession() override {
        m_context.CloseEvent(m_event);
    }

private:
    void OpenCamera(HLERequestContext& ctx) {
        WarnCompatibilityReply(ctx, "success with camera id 0 without an accessory backend");
        IPC::ResponseBuilder rb{ctx, 4};
        rb.Push(ResultSuccess);
        rb.Push<u64>(0);
    }

    void GetCameraEvent(HLERequestContext& ctx) {
        WarnCompatibilityReply(ctx, "success with an event that never signals");
        IPC::ResponseBuilder rb{ctx, 2, 1};
        rb.Push(ResultSuccess);
        rb.PushCopyObjects(ctx, m_event->GetReadableEvent());
    }

    void CheckImagePreference(HLERequestContext& ctx) {
        WarnCompatibilityReply(ctx, "success without validating the image preference");
        IPC::ResponseBuilder rb{ctx, 2};
        rb.Push(ResultSuccess);
    }

    KernelHelpers::ServiceContext m_context;
    Kernel::KEvent* m_event;
};

class INx2Vi2Session final : public ServiceFramework<INx2Vi2Session> {
public:
    explicit INx2Vi2Session(Core::System& system_, std::shared_ptr<Nx2NativeObjects> objects_)
        : ServiceFramework{system_, "nx2:vi2"}, m_context{system_, "nx2:vi2"},
          m_objects{std::move(objects_)} {
        RegisterHandlersTipc({
            {0, &INx2Vi2Session::Handshake, "Handshake"},
            {1, &INx2Vi2Session::ReturnOne, "GetNotificationCount"},
            {3, &INx2Vi2Session::ReturnOne, "GetNativeEventCount"},
            {5, &INx2Vi2Session::GetTimestampRecorderCount, "GetTimestampRecorderCount"},
            {11, &INx2Vi2Session::GetNotificationEvent, "GetNotificationEvent"},
            {21, &INx2Vi2Session::GetNotifications, "GetNotifications"},
            {31, &INx2Vi2Session::AcquireNativeEvent, "AcquireNativeEvent"},
            {32, &INx2Vi2Session::DuplicateNativeEvent, "DuplicateNativeEvent"},
            {101, &INx2Vi2Session::OpenDisplay, "OpenDisplay"},
            {102, &INx2Vi2Session::CloseDisplay, "CloseDisplay"},
            {201, &INx2Vi2Session::RegisterClientState, "RegisterClientState"},
            {202, &INx2Vi2Session::UnregisterClientState, "UnregisterClientState"},
            {261, &INx2Vi2Session::BindVsync, "BindDisplayVsyncEvent"},
            {262, &INx2Vi2Session::UnbindNativeEvent, "UnbindDisplayVsyncEvent"},
            {263, &INx2Vi2Session::BindChange, "BindDisplayRefreshRateEvent"},
            {264, &INx2Vi2Session::UnbindNativeEvent, "UnbindDisplayRefreshRateEvent"},
            {265, &INx2Vi2Session::BindChange, "BindDisplayHdrStatusEvent"},
            {266, &INx2Vi2Session::UnbindNativeEvent, "UnbindDisplayHdrStatusEvent"},
            {267, &INx2Vi2Session::BindChange, "BindDisplayHdrPaperWhiteEvent"},
            {268, &INx2Vi2Session::UnbindNativeEvent, "UnbindDisplayHdrPaperWhiteEvent"},
            {269, &INx2Vi2Session::BindChange, "BindDisplayBufferMaxResolutionEvent"},
            {270, &INx2Vi2Session::UnbindNativeEvent, "UnbindDisplayBufferMaxResolutionEvent"},
            {271, &INx2Vi2Session::BindChange, "BindDisplayModeCapabilityEvent"},
            {272, &INx2Vi2Session::UnbindNativeEvent, "UnbindDisplayModeCapabilityEvent"},
            {103, &INx2Vi2Session::QueryDisplayRefreshRate, "QueryDisplayRefreshRate"},
            {104, &INx2Vi2Session::QueryDisplayHdrStatus, "QueryDisplayHdrStatus"},
            {105, &INx2Vi2Session::QueryDisplayHdrPaperWhite, "QueryDisplayHdrPaperWhite"},
            {212, &INx2Vi2Session::GetLayerBufferBits, "GetLayerBufferBits"},
            {106, &INx2Vi2Session::GetBufferMaxResolution, "GetBufferMaxResolution"},
            {228, &INx2Vi2Session::CancelClientBuffer, "CancelClientBuffer"},
            {229, &INx2Vi2Session::PresentClientBuffer, "PresentClientBuffer"},
            {13, &INx2Vi2Session::StubReplyZeroed, "Unknown13"},
            {51, &INx2Vi2Session::ReplySuccess, "ReserveTimestampRecorders"},
            {53, &INx2Vi2Session::GetRecordedTimestamps, "GetRecordedTimestamps"},
            {107, &INx2Vi2Session::QueryDisplayModeCapability, "QueryDisplayModeCapability"},
            {108, &INx2Vi2Session::StubReplyZeroed, "Unknown108"},
            {111, &INx2Vi2Session::ReplySuccess, "SetEndpointLayer"},
            {112, &INx2Vi2Session::ReplySuccess, "ClearEndpointLayer"},
            {113, &INx2Vi2Session::StubReplyZeroed, "Unknown113"},
            {230, &INx2Vi2Session::StubReplyZeroed, "Unknown230"},
            {231, &INx2Vi2Session::StubReplyZeroed, "Unknown231"},
            {232, &INx2Vi2Session::StubReplyZeroed, "Unknown232"},
            {251, &INx2Vi2Session::ReplySuccess, "AttachLayerToEndpoint"},
            {252, &INx2Vi2Session::ReplySuccess, "DetachLayerFromEndpoint"},
            {301, &INx2Vi2Session::ReplySuccess, "SetDisplayRefreshRateCapability"},
            {302, &INx2Vi2Session::StubReplyZeroed, "Unknown302"},
            {351, &INx2Vi2Session::ReplySuccess, "ApplyLayerPendingState"},
            {352, &INx2Vi2Session::StubReplyZeroed, "Unknown352"},
            {353, &INx2Vi2Session::StubReplyZeroed, "Unknown353"},
            {354, &INx2Vi2Session::StubReplyZeroed, "Unknown354"},
            {355, &INx2Vi2Session::StubReplyZeroed, "Unknown355"},
            {356, &INx2Vi2Session::StubReplyZeroed, "Unknown356"},
            {358, &INx2Vi2Session::StubReplyZeroed, "Unknown358"},
            {359, &INx2Vi2Session::StubReplyZeroed, "Unknown359"},
        });
    }

    ~INx2Vi2Session() override {
        {
            std::scoped_lock lk{m_vsync->mutex};
            m_vsync->events.clear();
        }
        if (m_vsync_timer) {
            system.CoreTiming().UnscheduleEvent(m_vsync_timer);
        }
        for (auto* event : m_events) {
            m_context.CloseEvent(event);
        }
    }

private:
    void Handshake(HLERequestContext& ctx) {
        TipcHandshake(ctx, "nx2:vi2");
    }

    void ReplySuccess(HLERequestContext& ctx) {
        WarnCompatibilityReply(ctx, "success without applying the requested state");
        TipcReplyWords(ctx, {});
    }

    void PresentClientBuffer(HLERequestContext& ctx) {
        const auto* w = ctx.CommandBuffer();
        ++m_presents;
        Core::g_nx2_present_count.fetch_add(1, std::memory_order_relaxed);
        if (m_presents <= 4 || (m_presents % 600) == 0) {
            LOG_INFO(Service, "nx2:vi2 229 present #{} token={:#x} slot={} image={}", m_presents,
                     u64{w[2]} | (u64{w[3]} << 32), w[4], w[5]);
        }
        static const std::optional<Nx2PresentWait> frames_ahead =
            ParseNx2FramesAhead(std::getenv("EDEN_NX2_FRAMES_AHEAD"));
        const auto entered = std::chrono::steady_clock::now();
        auto& syncpoints = system.Host1x().GetSyncpointManager();
        WaitForNx2Present(
            ChooseNx2PresentWait(frames_ahead,
                                 [this] { return system.GetApplicationProcessProgramID(); }),
            {~w[22], w[24]}, {m_previous_fence_id, m_previous_fence_value},
            [&](Nx2Fence fence, bool unless_gpu_waits) {
                return WaitForFrame(fence.id, fence.value, unless_gpu_waits);
            },
            [&](Nx2Fence fence) {
                return fence.id >= HostSyncpoints || syncpoints.IsReadyGuest(fence.id, fence.value);
            });
        m_previous_fence_id = ~w[22];
        m_previous_fence_value = w[24];
        const auto waited = std::chrono::steady_clock::now();
        Composite(w[5], ~w[22], w[24], w[6], w[7], w[8]);
        const auto composited = std::chrono::steady_clock::now();
        PaceToVblank(w[12]);
        const auto paced = std::chrono::steady_clock::now();
        if (Common::HitchDiagnostic::Enabled()) {
            const s64 trace_begin_ns = Common::HitchDiagnostic::NowNs();
            const auto ns = [](auto point) -> s64 {
                return std::chrono::duration_cast<std::chrono::nanoseconds>(
                           point.time_since_epoch()).count();
            };
            const Common::HitchDiagnostic::FrameTimes times{
                ns(entered), ns(waited), ns(composited), ns(paced)};
            const auto metrics = Common::HitchDiagnostic::MeasureFrame(
                times, m_hitch_previous ? &*m_hitch_previous : nullptr);
            if (!m_hitch_initialized) {
                m_hitch_initialized = true;
                const auto path = Common::FS::GetEdenPath(Common::FS::EdenPath::LogDir) /
                    fmt::format("hitch-frames-{:016x}-{}.csv", Settings::GetCurrentProgramID(),
                                times.entered);
                m_hitch_csv = std::make_unique<std::ofstream>(path);
                if (*m_hitch_csv) {
                    *m_hitch_csv << "present,entered_ns,waited_ns,composited_ns,paced_ns,gap_us,"
                                    "external_us,previous_service_us,fence_us,composite_us,pace_us,"
                                    "service_us\n";
                    LOG_INFO(Service, "Hitch trace frame CSV: {}", path.string());
                } else {
                    LOG_WARNING(Service, "Hitch trace cannot open frame CSV: {}", path.string());
                    m_hitch_csv.reset();
                }
            }
            if (m_hitch_csv) {
                *m_hitch_csv << m_presents << ',' << times.entered << ',' << times.waited << ','
                            << times.composited << ',' << times.paced << ',' << metrics.gap_us << ','
                            << metrics.external_us << ',' << metrics.previous_service_us << ','
                            << metrics.fence_us << ',' << metrics.composite_us << ','
                            << metrics.pace_us << ',' << metrics.service_us << '\n';
                if (m_presents % 120 == 0 || metrics.gap_us > 33'000 || metrics.fence_us > 20'000) {
                    m_hitch_csv->flush();
                }
            }
            if (m_hitch_reports < 128 &&
                (metrics.gap_us > 33'000 || metrics.fence_us > 20'000 ||
                 metrics.composite_us > 20'000 || metrics.pace_us > 33'000)) {
                ++m_hitch_reports;
                LOG_INFO(Service,
                         "Hitch present={} entered_ns={} waited_ns={} composited_ns={} paced_ns={} "
                         "gap_us={} external_us={} previous_service_us={} fence_us={} composite_us={} "
                         "pace_us={}",
                         m_presents, times.entered, times.waited, times.composited, times.paced,
                         metrics.gap_us, metrics.external_us, metrics.previous_service_us,
                         metrics.fence_us, metrics.composite_us, metrics.pace_us);
            }
            m_hitch_previous = times;
            const s64 trace_end_ns = Common::HitchDiagnostic::NowNs();
            if (trace_end_ns - trace_begin_ns > 5'000'000 && m_hitch_io_reports < 16) {
                ++m_hitch_io_reports;
                LOG_INFO(Service,
                         "Hitch profiler-io present={} start_ns={} end_ns={} duration_us={}",
                         m_presents, trace_begin_ns, trace_end_ns,
                         (trace_end_ns - trace_begin_ns) / 1000);
            }
        }
        {
            using us = std::chrono::microseconds;
            const auto to_us = [](auto d) -> long long {
                return std::chrono::duration_cast<us>(d).count();
            };
            m_stats.fence_us += to_us(waited - entered);
            m_stats.composite_us += to_us(composited - waited);
            m_stats.pace_us += to_us(paced - composited);
            m_stats.max_fence_us = (std::max<long long>)(m_stats.max_fence_us, static_cast<long long>(to_us(waited - entered)));
            if (m_stats.last_present != std::chrono::steady_clock::time_point{}) {
                const long long frame = to_us(entered - m_stats.last_present);
                m_stats.frame_us += frame;
                m_stats.max_frame_us = (std::max)(m_stats.max_frame_us, frame);
                m_stats.hitches += frame > 100'000 ? 1 : 0;
            }
            m_stats.last_present = entered;
            static const u32 window = [] {
                const char* value = std::getenv("EDEN_NX2_PRESENT_STATS");
                const unsigned long parsed = value != nullptr ? std::strtoul(value, nullptr, 10) : 0;
                return parsed >= 2 ? static_cast<u32>(parsed) : 600u;
            }();
            if (++m_stats.presents == window) {
                LOG_INFO(Service,
                         "nx2:vi2 last {} presents: frame {} us (max {}, {} over 100 ms), "
                         "blocked on the GPU fence {} us (max {}), composite {} us, vblank "
                         "pacing {} us",
                         window, m_stats.frame_us / (window - 1), m_stats.max_frame_us,
                         m_stats.hitches, m_stats.fence_us / window, m_stats.max_fence_us,
                         m_stats.composite_us / window, m_stats.pace_us / window);
                m_stats = {.last_present = entered};
            }
        }
        constexpr u64 AvailableSlots = 0x7fff;
        TipcReplyWords(ctx, {static_cast<u32>(AvailableSlots),
                             static_cast<u32>(AvailableSlots >> 32), 0, 0, 0, 0});
    }

    u32 m_wait_timeouts{};
    struct PresentStats {
        long long frame_us{}, fence_us{}, composite_us{}, pace_us{}, max_fence_us{};
        long long max_frame_us{}, hitches{};
        u32 presents{};
        std::chrono::steady_clock::time_point last_present{};
    } m_stats{};
    bool m_hitch_initialized{};
    u32 m_hitch_reports{};
    u32 m_hitch_io_reports{};
    std::unique_ptr<std::ofstream> m_hitch_csv;
    std::optional<Common::HitchDiagnostic::FrameTimes> m_hitch_previous;
    u32 m_previous_fence_id{~0U};
    u32 m_previous_fence_value{};

    std::chrono::steady_clock::time_point m_next_vblank{};
    Core::FrameStepFps m_frame_step;
    std::array<u32, Core::FrameStepFps::MaxStep> m_frame_step_counts{};
    u32 m_frame_step_presents{};
    std::chrono::steady_clock::time_point m_last_present{};
    u32 m_swap_word{};
    u32 m_swap_stable{};
    u32 m_swap_changes{};

    void PaceToVblank(u32 timing) {
        if (const u64 step_address = Settings::frame_step_address.load(std::memory_order_relaxed);
            step_address != 0) {
            const auto now = std::chrono::steady_clock::now();
            const u32 speed =
                Settings::values.use_speed_limit.GetValue() ? Settings::SpeedLimit() : 0;
            const u32 step = m_frame_step.Next(
                std::chrono::duration_cast<std::chrono::nanoseconds>(now - m_last_present).count(),
                speed);
            m_last_present = now;
            auto& memory = system.ApplicationMemory();
            if (memory.IsValidVirtualAddressRange(step_address, sizeof(u32))) {
                memory.Write32(step_address, step);
            }
            ++m_frame_step_counts[step - 1];
            if (++m_frame_step_presents % 1800 == 0) {
                LOG_INFO(Service, "Dynamic frame step, last 1800 presents: {} x1, {} x2",
                         m_frame_step_counts[0], m_frame_step_counts[1]);
                m_frame_step_counts = {};
            }
        }
        if (!Settings::values.use_speed_limit.GetValue() || Settings::SpeedLimit() == 0) {
            return;
        }
        static const u32 forced_interval = [] {
            const char* value = std::getenv("EDEN_NX2_SWAP_INTERVAL");
            return value ? static_cast<u32>(std::strtoul(value, nullptr, 10)) : 0U;
        }();
        static const u32 stable_presents = [] {
            const char* value = std::getenv("EDEN_NX2_SWAP_STABLE");
            return value ? static_cast<u32>(std::strtoul(value, nullptr, 10)) : 0U;
        }();
        const bool changed = timing != std::exchange(m_swap_word, timing);
        if (changed) {
            m_swap_stable = 0;
        } else if (m_swap_stable < stable_presents) {
            ++m_swap_stable;
        }
        const u32 requested_interval = std::clamp<u32>(timing >> 16, 1, 4);
        const u32 swap_interval = forced_interval != 0              ? forced_interval
                                  : m_swap_stable >= stable_presents ? requested_interval
                                                                     : 1;
        const u32 refresh_rate = (timing & 0xffff) >= 30 && (timing & 0xffff) <= 240 ? timing & 0xffff : 60;
        if (changed && m_swap_changes < 32) {
            ++m_swap_changes;
            LOG_INFO(Service, "nx2:vi2 present #{} swap interval {} at {} Hz (word 12 = {:#x})",
                     m_presents, swap_interval, refresh_rate, timing);
        }
        const u32 game_fps = Settings::GetActiveGameFps(system.GetApplicationProcessProgramID());
        const auto interval = std::chrono::nanoseconds{
            game_fps != 0 ? 100'000'000'000LL / game_fps / Settings::SpeedLimit()
                          : 100'000'000'000LL * swap_interval / refresh_rate / Settings::SpeedLimit()};
        const auto now = std::chrono::steady_clock::now();
        if (now > m_next_vblank + interval) {
            m_next_vblank = now;
        } else if (now < m_next_vblank) {
            const auto wait = std::chrono::duration_cast<std::chrono::nanoseconds>(m_next_vblank - now);
            static_cast<void>(Kernel::GetCurrentThread(kernel).Sleep(
                kernel, kernel.HardwareTimer().GetTick() + wait.count() + 2));
        }
        m_next_vblank += interval;
    }

    bool WaitForFrame(u32 fence_id, u32 fence_value, bool unless_gpu_waits = false) {
        if (fence_id >= HostSyncpoints) {
            return true;
        }
        auto& syncpoints = system.Host1x().GetSyncpointManager();
        const auto start = std::chrono::steady_clock::now();
        const auto deadline = start + std::chrono::milliseconds{4000};
        if (!syncpoints.IsReadyGuest(fence_id, fence_value)) {
            struct Wake {
                std::mutex mutex;
                std::condition_variable cv;
                bool done{};
            };
            auto wake = std::make_shared<Wake>();
            syncpoints.RegisterGuestAction(fence_id, fence_value, [wake] {
                {
                    std::scoped_lock lk{wake->mutex};
                    wake->done = true;
                }
                wake->cv.notify_all();
            });
            std::unique_lock lk{wake->mutex};
            bool gpu_waited = false;
            while (!wake->done && system.IsPoweredOn() &&
                   std::chrono::steady_clock::now() < deadline) {
                if (unless_gpu_waits) {
                    gpu_waited |= system.GPU().HasSuspendedChannels();
                    if (gpu_waited &&
                        std::chrono::steady_clock::now() - start > std::chrono::milliseconds{3}) {
                        return false;
                    }
                }
                wake->cv.wait_for(lk, std::chrono::milliseconds{unless_gpu_waits ? 1 : 50});
            }
        }
        if (unless_gpu_waits && !syncpoints.IsReadyGuest(fence_id, fence_value)) {
            return false;
        }
        if (!syncpoints.IsReadyGuest(fence_id, fence_value) && m_wait_timeouts++ < 64) {
            LOG_WARNING(Service, "nx2:vi2 present #{} fence ({}, {}) not reached in 4 s (now {})",
                        m_presents, fence_id, fence_value, syncpoints.GetGuestSyncpointValue(fence_id));
        }
        if (m_presents <= 8 || (m_presents % 600) == 0) {
            LOG_INFO(Service, "nx2:vi2 present #{} fence ({}, {}) now {}, waited {} us",
                     m_presents, fence_id, fence_value, syncpoints.GetGuestSyncpointValue(fence_id),
                     std::chrono::duration_cast<std::chrono::microseconds>(
                         std::chrono::steady_clock::now() - start)
                         .count());
        }
        return syncpoints.IsReadyGuest(fence_id, fence_value);
    }

    void Composite(u32 image_id, u32 fence_id, u32 fence_value, u32 crop_origin, u32 crop_end,
                   u32 flags) {
        NotifyHdrChange();
        u64 address{};
        Nx2ImageLayout layout{};
        Nx2NativeImageFormat image_format{};
        u32 image_word7{};
        {
            std::scoped_lock lk{m_objects->mutex};
            const auto image = m_objects->images.find(image_id);
            if (image == m_objects->images.end()) {
                return;
            }
            const auto memory = m_objects->memories.find(image->second.memory);
            if (memory == m_objects->memories.end() || memory->second.address == 0) {
                return;
            }
            address = memory->second.address;
            layout = Nx2CalculateImageLayout(image->second.preference.data());
            image_format = static_cast<Nx2NativeImageFormat>(image->second.preference[6]);
            image_word7 = image->second.preference[7];
        }
        const auto device = Nvidia::Devices::Nx2GpuMemoryRegistry::Get().DeviceAddressOf(address);
        if (!device) {
            LOG_WARNING(Service, "nx2:vi2 present: image {} at {:#x} has no device mapping",
                        image_id, address);
            return;
        }
        auto crop = Nx2PresentCrop(crop_origin, crop_end, flags, layout.width, layout.height);
        if ((flags & 2) == 0) {
            const u32 shown_size = crop_end;
            u32 crop_width = layout.width;
            u32 crop_height = layout.height;
            const u32 shown_width = (shown_size & 0xFFFF) + 1;
            const u32 shown_height = (shown_size >> 16) + 1;
            const bool has_shown_size = shown_size != 0 && shown_width <= layout.width &&
                                        shown_height <= layout.height;
            if (has_shown_size) {
                crop_width = shown_width;
                crop_height = shown_height;
            }
            if (!Settings::IsDockedMode()) {
                crop_width = (std::min)(crop_width, 1920U);
                crop_height = (std::min)(crop_height, 1080U);
            } else if (!has_shown_size &&
                       system.GetApplicationProcessProgramID() == Common::TitleId::MarioKartWorld &&
                       layout.width == 3840 && layout.height == 2160) {
                crop_width = 2560;
                crop_height = 1440;
            }
            crop = {0, 0, static_cast<int>(crop_width), static_cast<int>(crop_height)};
        }
        static const u32 env_crop_w = [] {
            const char* v = std::getenv("EDEN_NX2_CROP_WIDTH");
            return v ? static_cast<u32>(std::strtoul(v, nullptr, 10)) : 0U;
        }();
        static const u32 env_crop_h = [] {
            const char* v = std::getenv("EDEN_NX2_CROP_HEIGHT");
            return v ? static_cast<u32>(std::strtoul(v, nullptr, 10)) : 0U;
        }();
        if (env_crop_w != 0 && env_crop_h != 0) {
            crop = {0, 0, static_cast<int>(env_crop_w), static_cast<int>(env_crop_h)};
        }
        const u64 shown = (u64{layout.width} << 48) | (u64{layout.height} << 32) |
                          (static_cast<u64>(crop.GetWidth()) << 16) | crop.GetHeight();
        if (m_presents <= 4 || shown != m_shown_layout) {
            m_shown_layout = shown;
            LOG_INFO(Service, "nx2:vi2 composite image {} layout {}x{}, crop ({},{})-({},{}) "
                     "metadata {:08x} {:08x} {:08x}", image_id, layout.width, layout.height,
                     crop.left, crop.top, crop.right, crop.bottom, crop_origin, crop_end, flags);
        }
        std::vector<Tegra::FramebufferConfig> layers{Tegra::FramebufferConfig{
            .address = *device,
            .offset = 0,
            .width = layout.width,
            .height = layout.height,
            .stride = static_cast<u32>(
                layout.pitch / (image_format == Nx2NativeImageFormat::Rgba16Float ? 8 : 4)),
            .allocation_size = layout.size,
            .block_height_log2 = layout.block_height_log2 >= 3
                                     ? std::make_optional(layout.block_height_log2 - 3)
                                     : std::nullopt,
            .pixel_format = image_format == Nx2NativeImageFormat::Rgba16Float
                                ? android::PixelFormat::RgbaFp16
                            : image_format == Nx2NativeImageFormat::Rgb10A2
                                ? android::PixelFormat::Rgba1010102
                                : android::PixelFormat::Rgba8888,
            .transform_flags = Nx2PresentTransform(flags),
            .crop_rect = crop,
            .blending = Tegra::BlendMode::Opaque,
            .native_tiling = true,
            .color_space = Nx2NativeImageColorSpace(image_format, m_told_hdr.load()),
            .linear_unit_luminance = image_format == Nx2NativeImageFormat::Rgba16Float
                                         ? static_cast<u16>((image_word7 >> 8) & 0xFFFF)
                                         : u16{},
        }};
        std::vector<Nvidia::NvFence> fences;
        if (fence_id < HostSyncpoints) {
            fences.push_back({static_cast<s32>(fence_id), fence_value});
        }
        system.GPU().RequestComposite(std::move(layers), std::move(fences));
        CaptureFrame();
        DumpRanges();
        system.SpeedLimiter().DoSpeedLimiting(system.CoreTiming().GetGlobalTimeUs());
        system.GetPerfStats().EndSystemFrame();
        system.GetPerfStats().BeginSystemFrame();
    }

    void CaptureFrame() {
        static const char* const directory = std::getenv("EDEN_NX2_FRAME_CAPTURE");
        if (directory == nullptr || (m_presents % 120) != 1 || m_capture_pending->exchange(true)) {
            return;
        }
        const auto layout = Layout::DefaultFrameLayout(1280, 720);
        auto pixels = std::make_shared<std::vector<u8>>(layout.width * layout.height * 4);
        const std::string path =
            fmt::format("{}/nx2-frame-{:05}.tga", directory, m_presents);
        auto pending = m_capture_pending;
        system.GPU().Renderer().RequestScreenshot(
            pixels->data(),
            [pixels, layout, path, pending](bool invert_y) {
                std::array<u8, 18> header{};
                header[2] = 2;
                header[12] = static_cast<u8>(layout.width);
                header[13] = static_cast<u8>(layout.width >> 8);
                header[14] = static_cast<u8>(layout.height);
                header[15] = static_cast<u8>(layout.height >> 8);
                header[16] = 32;
                header[17] = invert_y ? 0x08 : 0x28;
                if (std::FILE* file = std::fopen(path.c_str(), "wb")) {
                    std::fwrite(header.data(), 1, header.size(), file);
                    std::fwrite(pixels->data(), 1, pixels->size(), file);
                    std::fclose(file);
                }
                pending->store(false);
            },
            layout);
    }

    void DumpRanges() {
        static const std::string spec = [] {
            const char* text = std::getenv("EDEN_NX2_DUMP");
            return text ? std::string{text} : std::string{};
        }();
        if (spec.empty() || m_presents != std::strtoull(spec.c_str(), nullptr, 10)) {
            return;
        }
        const char* const directory = std::getenv("EDEN_NX2_FRAME_CAPTURE");
        size_t position = spec.find(':');
        while (position != std::string::npos) {
            char* end{};
            const u64 address = std::strtoull(spec.c_str() + position + 1, &end, 16);
            const u64 size = *end == ':' ? std::strtoull(end + 1, &end, 16) : 0;
            position = spec.find(',', position + 1);
            const std::string path = fmt::format("{}/nx2-dump-{:x}.bin", directory ? directory : ".", address);
            static_cast<void>(system.GPU().RunOnGpuThread([&system = system, address, size, path] {
                std::vector<u8> bytes(size);
                for (u64 current = address; current < address + size;) {
                    const u64 chunk = std::min((current | 0xfff) + 1, address + size) - current;
                    if (const auto device = Nvidia::Devices::Nx2GpuMemoryRegistry::Get().DeviceAddressOf(current)) {
                        system.GPU().Renderer().ReadRasterizer()->FlushRegion(*device, chunk);
                        system.Host1x().MemoryManager().ReadBlock(*device, bytes.data() + (current - address), chunk);
                    }
                    current += chunk;
                }
                if (std::FILE* file = std::fopen(path.c_str(), "wb")) {
                    std::fwrite(bytes.data(), 1, bytes.size(), file);
                    std::fclose(file);
                }
                LOG_INFO(Service, "nx2: dumped {:#x} bytes at {:#x} to {}", size, address, path);
            }));
        }
    }

    void CancelClientBuffer(HLERequestContext& ctx) {
        constexpr u64 AvailableSlots = 0x7fff;
        TipcReplyWords(ctx, {static_cast<u32>(AvailableSlots),
                             static_cast<u32>(AvailableSlots >> 32), 0, 0, 0, 0});
    }

    void QueryDisplayModeCapability(HLERequestContext& ctx) {
        static const bool env_vrr = std::getenv("EDEN_NX2_VRR") != nullptr;
        std::array<u32, 6> words{};
        const u64 rates =
            Settings::DisplayRefreshRateFlags(Settings::values.vrr_display.GetValue() || env_vrr);
        words[0] = static_cast<u32>(rates);
        words[1] = static_cast<u32>(rates >> 32);
        LOG_INFO(Service, "nx2:vi2 107 display mode capability, refresh rate flags {:#x}", rates);
        TipcReplyWords(ctx, words);
    }
    void QueryDisplayRefreshRate(HLERequestContext& ctx) {
        TipcReplyWords(ctx, {60, 0});
    }

    Common::HdrOutput ResolveHostHdrOutput(std::optional<Common::DisplayHdrInfo>& display) {
        auto& monitor = Common::DisplayHdrMonitor::Instance();
        const bool vulkan =
            Settings::values.renderer_backend.GetValue() == Settings::RendererBackend::Vulkan;
        const auto mode = vulkan ? Settings::values.hdr_mode.GetValue() : Settings::HdrMode::Off;
#ifdef _WIN32
        if (mode != Settings::HdrMode::Off) {
            monitor.Watch(
                system.GPU().Renderer().GetRenderWindow().GetWindowInfo().render_surface);
        }
#endif
        display = monitor.Current();
        return Common::ResolveGuestHdrOutput(
            display, mode, Settings::values.hdr_peak_luminance.GetValue(),
            Settings::values.hdr_reference_white.GetValue(), monitor.PresentingHdr());
    }

    static u64 HdrOutputKey(const Common::HdrOutput& output) {
        return (u64{output.enabled} << 32) | (u64{output.peak_luminance} << 16) |
               output.reference_white;
    }

    static u32 HdrStatusKey(const Common::HdrOutput& output) {
        return (u32{output.enabled} << 16) | output.peak_luminance;
    }

    Common::HdrOutput HostHdrOutput() {
        std::optional<Common::DisplayHdrInfo> display;
        const auto output = ResolveHostHdrOutput(display);
        const u64 logged = HdrOutputKey(output);
        if (logged != m_logged_hdr_output) {
            m_logged_hdr_output = logged;
            LOG_INFO(Service,
                     "nx2:vi2 HDR status: {} peak {} nits, reference white {} nits (display: {}, "
                     "swapchain: {})",
                     output.enabled ? "HDR" : "SDR", output.peak_luminance, output.reference_white,
                     display ? fmt::format("hdr={} max {} nits, SDR white {} nits",
                                           display->hdr_enabled, display->max_luminance,
                                           display->sdr_white_level)
                             : std::string{"no host query"},
                     Common::DisplayHdrMonitor::Instance().PresentingHdr() ? "HDR" : "SDR");
        }
        return output;
    }

    void NotifyHdrChange() {
        const u64 generation = Common::DisplayHdrMonitor::Instance().Generation();
        if (generation == m_hdr_generation) {
            return;
        }
        m_hdr_generation = generation;
        if ((m_hdr_status_slots | m_hdr_white_slots) == 0) {
            return;
        }
        std::optional<Common::DisplayHdrInfo> display;
        const auto output = ResolveHostHdrOutput(display);
        u32 slots{};
        if (m_told_status && *m_told_status != HdrStatusKey(output)) {
            slots |= m_hdr_status_slots;
        }
        if (m_told_white && *m_told_white != output.reference_white) {
            slots |= m_hdr_white_slots;
        }
        if (slots == 0) {
            return;
        }
        LOG_INFO(Service, "nx2:vi2 display HDR state changed, signalling the game");
        for (u32 index = 0; index < m_native_events.size(); ++index) {
            if ((slots >> index) & 1 && m_native_events[index]) {
                m_native_events[index]->Signal(system.Kernel());
            }
        }
    }

    void QueryDisplayHdrPaperWhite(HLERequestContext& ctx) {
        const auto output = HostHdrOutput();
        m_told_white = output.reference_white;
        TipcReplyWords(ctx, {output.reference_white});
    }

    void QueryDisplayHdrStatus(HLERequestContext& ctx) {
        const auto output = HostHdrOutput();
        m_told_hdr = output.enabled;
        m_told_status = HdrStatusKey(output);
        TipcReplyWords(ctx, {output.enabled ? 2U : 1U, 0, output.peak_luminance});
    }

    void GetLayerBufferBits(HLERequestContext& ctx) {
        constexpr u64 AvailableSlots = 0x7fff;
        TipcReplyWords(ctx, {static_cast<u32>(AvailableSlots), static_cast<u32>(AvailableSlots >> 32)});
    }

    void ReturnOne(HLERequestContext& ctx) {
        WarnCompatibilityReply(ctx, "reports a provisional count of 1");
        TipcReplyWords(ctx, {1});
    }

    void GetBufferMaxResolution(HLERequestContext& ctx) {
        if (system.GetApplicationProcessProgramID() ==
            Common::TitleId::HyruleWarriorsAgeOfImprisonment) {
            TipcReplyWords(ctx, {1, 0});
            return;
        }
        const auto* packet = ctx.CommandBuffer();
        const u64 name = u64{packet[2]} | (u64{packet[3]} << 32);
        constexpr u64 DefaultDisplay = 0x00746c7561666564ULL;
        Result result = Kernel::ResultInvalidCombination;
        u64 mode{};
        if (packet[0] == 0x7a && packet[1] == 2) {
            result = Result{ErrorModule::VI, 7};
            if (name == DefaultDisplay) {
                static const char* forced = std::getenv("EDEN_VI2_MAX_RESOLUTION_MODE");
                mode = forced ? std::strtoull(forced, nullptr, 0) : Settings::IsDockedMode() ? 4 : 2;
                result = ResultSuccess;
            }
        }
        IPC::ResponseBuilder rb{ctx, 4};
        rb.Push(result.raw);
        rb.Push(mode);
    }

    void GetTimestampRecorderCount(HLERequestContext& ctx) {
        WarnCompatibilityReply(ctx, "reports a provisional limit of 7 timestamp recorders");
        TipcReplyWords(ctx, {7});
    }

    void GetRecordedTimestamps(HLERequestContext& ctx) {
        const u32* w = ctx.CommandBuffer();
        const u32 buffers = ((w[0] >> 20) & 0xf) + ((w[0] >> 24) & 0xf) + ((w[0] >> 28) & 0xf);
        const u32* data = w + 2 + 3 * buffers;
        const u64 bits = u64{data[1]} | (u64{data[2]} << 32);
        const std::size_t count = std::min<std::size_t>(
            {static_cast<std::size_t>(std::popcount(bits)), ctx.GetWriteBufferSize() / sizeof(u64), 8});
        std::array<u64, 8> stamps{};
        std::fill_n(stamps.begin(), count, system.CoreTiming().GetClockTicks());
        if (count != 0) {
            WarnCompatibilityReply(ctx, "returns query-time ticks for all checkpoints");
            ctx.WriteBuffer(stamps.data(), count * sizeof(u64));
        }
        const u64 bytes = count * sizeof(u64);
        TipcReplyWords(ctx, {static_cast<u32>(bytes), static_cast<u32>(bytes >> 32), 0});
    }

    void GetNotificationEvent(HLERequestContext& ctx) {
        if (!m_notification_event) {
            m_notification_event = m_context.CreateEvent(fmt::format("nx2:vi2:Notify{}", m_events.size()));
            m_events.push_back(m_notification_event);
        }
        if (AnyNotification()) {
            m_notification_event->Signal(system.Kernel());
        }
        IPC::ResponseBuilder rb{ctx, 2, 1, 0};
        rb.Push(ResultSuccess);
        rb.PushCopyObjects(ctx, m_notification_event->GetReadableEvent());
    }

    void GetNotifications(HLERequestContext& ctx) {
        const auto size = std::min<std::size_t>(ctx.GetWriteBufferSize(), sizeof(m_notifications));
        if (size != 0) {
            ctx.WriteBuffer(m_notifications.data(), size);
        }
        if (size >= sizeof(m_notifications)) {
            m_notifications.fill(0);
            if (m_notification_event) {
                m_notification_event->Clear(system.Kernel());
            }
        }
        IPC::ResponseBuilder rb{ctx, 2};
        rb.Push(ResultSuccess);
    }

    void OpenDisplay(HLERequestContext& ctx) {
        const auto* w = ctx.CommandBuffer();
        m_display_notification = w[4];
        IPC::ResponseBuilder rb{ctx, 2};
        rb.Push(ResultSuccess);
    }

    void CloseDisplay(HLERequestContext& ctx) {
        Notify(m_display_notification);
        IPC::ResponseBuilder rb{ctx, 2};
        rb.Push(ResultSuccess);
    }

    void RegisterClientState(HLERequestContext& ctx) {
        const auto* w = ctx.CommandBuffer();
        const u64 token = u64{w[2]} | (u64{w[3]} << 32);
        if (token != 0 && w[4] < m_notifications.size() * 32 && w[5] < m_notifications.size() * 32 &&
            w[4] != w[5]) {
            m_clients[token] = w[4];
        }
        IPC::ResponseBuilder rb{ctx, 2};
        rb.Push(ResultSuccess);
    }

    void UnregisterClientState(HLERequestContext& ctx) {
        const auto* w = ctx.CommandBuffer();
        const u64 token = u64{w[2]} | (u64{w[3]} << 32);
        const auto client = m_clients.find(token);
        if (client != m_clients.end()) {
            LOG_INFO(Service, "nx2:vi2 client {:#x} retired, notification {}", token, client->second);
            Notify(client->second);
            m_clients.erase(client);
        }
        IPC::ResponseBuilder rb{ctx, 2};
        rb.Push(ResultSuccess);
    }

    bool AnyNotification() const {
        return std::ranges::any_of(m_notifications, [](u32 bits) { return bits != 0; });
    }

    void Notify(u32 index) {
        if (index >= m_notifications.size() * 32) {
            return;
        }
        m_notifications[index / 32] |= 1U << (index % 32);
        if (m_notification_event) {
            m_notification_event->Signal(system.Kernel());
        }
    }

    std::map<u64, u32> m_clients;
    std::array<u32, 32> m_notifications{};
    u32 m_display_notification{};
    Kernel::KEvent* m_notification_event{};

    void AcquireNativeEvent(HLERequestContext& ctx) {
        const u32 index = ctx.CommandBuffer()[2];
        if (index >= m_native_events.size()) {
            LOG_ERROR(Service, "nx2:vi2 31 index {} out of range", index);
            IPC::ResponseBuilder rb{ctx, 2};
            rb.Push(ResultUnknown);
            return;
        }
        LOG_INFO(Service, "nx2:vi2 31 native event {}", index);
        ReplyNativeEvent(ctx, index);
    }

    void DuplicateNativeEvent(HLERequestContext& ctx) {
        const u32* words = ctx.CommandBuffer();
        u32 data = 2;
        if (words[1] >> 31) {
            const u32 descriptor = words[2];
            data = 3 + ((descriptor >> 1) & 0xf) + ((descriptor >> 5) & 0xf) + (descriptor & 1 ? 2 : 0);
        }
        const u32 index = words[data];
        if (index >= m_native_events.size()) {
            LOG_ERROR(Service, "nx2:vi2 32 index {} out of range", index);
            IPC::ResponseBuilder rb{ctx, 2};
            rb.Push(ResultUnknown);
            return;
        }
        LOG_INFO(Service, "nx2:vi2 32 native event {}", index);
        ReplyNativeEvent(ctx, index);
    }

    void BindVsync(HLERequestContext& ctx) {
        const u32 index = ctx.CommandBuffer()[4];
        LOG_INFO(Service, "nx2:vi2 261 native event {} -> vsync", index);
        if (index < m_native_events.size() && m_native_events[index]) {
            SetVsyncSlot(index, true);
            m_hdr_status_slots &= ~(1U << index);
            m_hdr_white_slots &= ~(1U << index);
        }
        TipcReplyWords(ctx, {});
    }

    void BindChange(HLERequestContext& ctx) {
        const u32 index = ctx.CommandBuffer()[4];
        LOG_INFO(Service, "nx2:vi2 {} native event {} -> change notification", ctx.GetCommand(), index);
        if (index < m_native_events.size() && m_native_events[index]) {
            SetVsyncSlot(index, false);
            const u32 command = ctx.GetCommand();
            m_hdr_status_slots &= ~(1U << index);
            m_hdr_white_slots &= ~(1U << index);
            if (command == 265) {
                m_hdr_status_slots |= 1U << index;
            } else if (command == 267) {
                m_hdr_white_slots |= 1U << index;
            }
            m_native_events[index]->Signal(system.Kernel());
        }
        TipcReplyWords(ctx, {});
    }

    void UnbindNativeEvent(HLERequestContext& ctx) {
        const u32 index = ctx.CommandBuffer()[4];
        LOG_INFO(Service, "nx2:vi2 {} native event {} unbound", ctx.GetCommand(), index);
        if (index < m_native_events.size() && m_native_events[index]) {
            SetVsyncSlot(index, false);
            m_hdr_status_slots &= ~(1U << index);
            m_hdr_white_slots &= ~(1U << index);
        }
        TipcReplyWords(ctx, {});
    }

    void ReplyNativeEvent(HLERequestContext& ctx, u32 index) {
        auto*& event = m_native_events[index];
        if (!event) {
            event = m_context.CreateEvent(fmt::format("nx2:vi2:Native{}", index));
            m_events.push_back(event);
            SetVsyncSlot(index, true);
            StartVsyncTimer();
        }
        IPC::ResponseBuilder rb{ctx, 2, 1, 0};
        rb.Push(ResultSuccess);
        rb.PushCopyObjects(ctx, event->GetReadableEvent());
    }

    void SetVsyncSlot(u32 index, bool on) {
        auto* event = m_native_events[index];
        std::scoped_lock lk{m_vsync->mutex};
        auto& list = m_vsync->events;
        const auto it = std::find(list.begin(), list.end(), event);
        if (on && it == list.end()) {
            list.push_back(event);
        } else if (!on && it != list.end()) {
            list.erase(it);
        }
    }

    void StartVsyncTimer() {
        if (!m_vsync_timer) {
            m_vsync_timer = Core::Timing::CreateEvent(
                "nx2:vi2 vsync",
                [vsync_state = m_vsync, &kernel = system.Kernel()](
                    s64, std::chrono::nanoseconds) -> std::optional<std::chrono::nanoseconds> {
                    std::scoped_lock lk{vsync_state->mutex};
                    for (auto* vsync : vsync_state->events) {
                        vsync->Signal(kernel);
                    }
                    return std::nullopt;
                });
            static const std::chrono::nanoseconds VblankInterval{[] {
                const char* text = std::getenv("EDEN_NX2_VSYNC_HZ");
                const long long hz = text ? (std::max)(std::strtoll(text, nullptr, 10), 1LL) : 60LL;
                return 1'000'000'000LL / hz;
            }()};
            system.CoreTiming().ScheduleLoopingEvent(VblankInterval, VblankInterval, m_vsync_timer);
        }
    }

    KernelHelpers::ServiceContext m_context;
    std::shared_ptr<Nx2NativeObjects> m_objects;
    std::vector<Kernel::KEvent*> m_events;
    std::array<Kernel::KEvent*, 8> m_native_events{};
    struct VsyncState {
        std::mutex mutex;
        std::vector<Kernel::KEvent*> events;
    };
    std::shared_ptr<VsyncState> m_vsync = std::make_shared<VsyncState>();
    std::shared_ptr<Core::Timing::EventType> m_vsync_timer;
    u64 m_presents{};
    u64 m_shown_layout{};
    u64 m_logged_hdr_output{~u64{}};
    u64 m_hdr_generation{};
    u32 m_hdr_status_slots{};
    u32 m_hdr_white_slots{};
    std::optional<u32> m_told_status;
    std::optional<u16> m_told_white;
    std::atomic<bool> m_told_hdr{};
    std::shared_ptr<std::atomic<bool>> m_capture_pending = std::make_shared<std::atomic<bool>>(false);
};

inline bool Nx2FirstVideoCommand(std::string_view service, u32 command) {
    static std::mutex mutex;
    static std::set<std::pair<std::string, u32>> seen;
    std::scoped_lock lk{mutex};
    return seen.emplace(std::string{service}, command).second;
}

class INx2VideoSession final : public ServiceFramework<INx2VideoSession> {
public:
    explicit INx2VideoSession(Core::System& system_, std::shared_ptr<Nx2NativeObjects> objects_,
                              const char* name)
        : ServiceFramework{system_, name}, m_context{system_, name},
          m_objects{std::move(objects_)} {
        RegisterHandlersTipc({
            {1, &INx2VideoSession::CreateDecoderService, "CreateVideoDecoderService"},
            {3, &INx2VideoSession::GetEvent, "GetEvent"},
            {6, &INx2VideoSession::Start, "Start"},
            {8, &INx2VideoSession::Flush, "Flush"},
            {101, &INx2VideoSession::Configure, "Configure"},
            {109, &INx2VideoSession::SubmitInput, "SubmitInputBuffer"},
            {115, &INx2VideoSession::Finalize, "Finalize"},
            {200, &INx2VideoSession::Succeed, "Initialize"},
            {201, &INx2VideoSession::Succeed, "InitializeWithFlag"},
            {202, &INx2VideoSession::Succeed, "InitializeWithFlagAndValue"},
            {207, &INx2VideoSession::Flush, "Stop"},
            {210, &INx2VideoSession::Succeed, "Unknown210"},
            {212, &INx2VideoSession::UnregisterBuffer, "UnregisterBuffer"},
            {213, &INx2VideoSession::GetOutputInfo, "GetOutputInfo"},
            {311, &INx2VideoSession::RegisterBuffer, "RegisterBuffer"},
            {314, &INx2VideoSession::ReleaseBuffer, "ReleaseBuffer"},
            {400, &INx2VideoSession::SubmitInput, "SubmitInputBufferWithInfo"},
        });
    }

    ~INx2VideoSession() override {
        m_ready->SetRunning(system.Kernel(), false);
        if (m_worker.joinable()) {
            {
                std::scoped_lock lk{m_mutex};
                m_quit = true;
            }
            m_cv.notify_all();
            m_worker.join();
        }
        {
            std::scoped_lock lk{m_ready->mutex};
            m_ready->event = nullptr;
        }
        if (m_ready_timer) {
            system.CoreTiming().UnscheduleEvent(m_ready_timer);
        }
        if (m_event != nullptr) {
            m_context.CloseEvent(m_event);
        }
        if (m_syncpoint != NoSyncpoint) {
            {
                std::scoped_lock lk{m_mutex};
                CompleteHandedFences();
            }
            NvdrvSyncpoints().FreeSyncpoint(m_syncpoint);
        }
    }

private:
    struct Input {
        std::vector<u8> data;
        u64 pts;
        bool end;
    };
    struct Decoded {
        std::optional<Tegra::Host1x::Nx2Picture> picture;
        u64 pts;
        bool end;
    };
    struct Output {
        u32 image;
        u32 width;
        u32 height;
        u64 pts;
        bool end;
        bool after_end;
    };
    struct Fence {
        u32 syncpoint;
        u32 value;
    };

    static constexpr u32 NoSyncpoint = ~0U;
    static constexpr size_t MaxQueuedInputs = 8;
    static constexpr size_t MaxDecodedAhead = 2;
    void Log(HLERequestContext& ctx, std::string_view what) {
        const auto* w = ctx.CommandBuffer();
        if (Nx2FirstVideoCommand(GetServiceName(), ctx.GetCommand())) {
            LOG_INFO(Service, "{} TIPC {} {} (first use): words {:08x}", GetServiceName(),
                     ctx.GetCommand(), what, fmt::join(std::span<const u32>{w, 12}, " "));
        } else if (static const bool trace = std::getenv("EDEN_NX2_VDEC_TRACE") != nullptr; trace) {
            LOG_INFO(Service, "{} TIPC {} {}: [2]={:#x} [3]={:#x} [4]={:#x} [5]={:#x}",
                     GetServiceName(), ctx.GetCommand(), what, w[2], w[3], w[4], w[5]);
        } else {
            LOG_DEBUG(Service, "{} TIPC {} {}: [2]={:#x} [3]={:#x} [4]={:#x} [5]={:#x}",
                      GetServiceName(), ctx.GetCommand(), what, w[2], w[3], w[4], w[5]);
        }
    }

    Nvidia::NvCore::SyncpointManager& NvdrvSyncpoints() {
        return system.ServiceManager()
            .GetService<Nvidia::NVDRV>("nvdrv", true)
            ->GetModule()
            ->GetContainer()
            .GetSyncpointManager();
    }

    void CreateDecoderService(HLERequestContext& ctx) {
        Log(ctx, "create decoder service");
        ReturnRawSession(system, ctx,
                         std::make_shared<INx2VideoSession>(system, m_objects, "nx2:vdecsvc"));
    }

    void Succeed(HLERequestContext& ctx) {
        Log(ctx, "");
        TipcReplyWords(ctx, {});
    }

    void Start(HLERequestContext& ctx) {
        Log(ctx, "start");
        {
            std::scoped_lock lk{m_mutex};
            m_input_ended = false;
            m_ready->room.store(!m_stream_ended && m_inputs.size() < MaxQueuedInputs,
                                std::memory_order_relaxed);
        }
        m_ready->SetRunning(system.Kernel(), true);
        m_ready->Signal(system.Kernel());
        TipcReplyWords(ctx, {});
    }

    void Configure(HLERequestContext& ctx) {
        const auto* w = ctx.CommandBuffer();
        std::vector<u8> configuration;
        if (!ctx.BufferDescriptorA().empty()) {
            const auto data = ctx.ReadBufferA(0);
            configuration.assign(data.begin(), data.end());
        }
        if (configuration.empty() && !ctx.BufferDescriptorX().empty()) {
            const auto data = ctx.ReadBufferX(0);
            configuration.assign(data.begin(), data.end());
        }
        Log(ctx, "configure");
        LOG_INFO(Service, "{} configure {} codec bytes {}x{} rate {}", GetServiceName(),
                 configuration.size(), w[5], w[6], w[7]);
        {
            std::scoped_lock lk{m_mutex};
            m_configuration = std::move(configuration);
            m_width = w[5];
            m_height = w[6];
        }
        if (!m_worker.joinable()) {
            m_worker = std::thread{[this] { DecodeLoop(); }};
        }
        TipcReplyWords(ctx, {});
    }

    void GetEvent(HLERequestContext& ctx) {
        Log(ctx, "event");
        if (m_event == nullptr) {
            m_event = m_context.CreateEvent(fmt::format("{}:Ready", GetServiceName()));
            {
                std::scoped_lock lk{m_ready->mutex};
                m_ready->event = m_event;
            }
            m_ready_timer = Core::Timing::CreateEvent(
                "nx2:vdec ready",
                [ready = m_ready, &kernel = system.Kernel()](
                    s64, std::chrono::nanoseconds) -> std::optional<std::chrono::nanoseconds> {
                    ready->Signal(kernel);
                    return std::nullopt;
                });
            constexpr std::chrono::nanoseconds ReadyInterval{std::chrono::milliseconds{4}};
            system.CoreTiming().ScheduleLoopingEvent(ReadyInterval, ReadyInterval, m_ready_timer);
        }
        m_ready->Signal(system.Kernel());
        IPC::ResponseBuilder rb{ctx, 2, 1, 0};
        rb.Push(ResultSuccess);
        rb.PushCopyObjects(ctx, m_event->GetReadableEvent());
    }

    std::array<u32, 4> HandOut(u32 image, std::optional<Fence> release_fence) {
        if (m_syncpoint == NoSyncpoint) {
            m_syncpoint = NvdrvSyncpoints().AllocateSyncpoint(false);
            m_sync_base = system.Host1x().GetSyncpointManager().GetGuestSyncpointValue(m_syncpoint);
            LOG_INFO(Service, "{} counts decoded frames on syncpoint {} from {}",
                     GetServiceName(), m_syncpoint, m_sync_base);
        }
        u32 value;
        bool signal_output = false;
        {
            std::scoped_lock lk{m_mutex};
            static const bool keep_pending = [] {
                const char* env = std::getenv("EDEN_NX2_VDEC_EOS_KEEP_PENDING");
                return env != nullptr && env[0] != '0';
            }();
            const bool bananza =
                system.GetApplicationProcessProgramID() == Common::TitleId::DonkeyKongBananza;
            if (!keep_pending && !bananza && release_fence && m_stream_ended &&
                m_inputs.empty() && m_decoded.empty()) {
                value = static_cast<u32>(
                    system.Host1x().GetSyncpointManager().GetGuestSyncpointValue(m_syncpoint));
                m_outputs.push_back({image, m_out_width, m_out_height, 0, true, true});
                signal_output = true;
                LOG_DEBUG(Service, "{} image {} released after the end of stream, handed back",
                          GetServiceName(), image);
            } else {
                m_free.push_back(image);
                if (release_fence) {
                    m_release_fences[image] = *release_fence;
                }
                value = m_sync_base + ++m_handed;
            }
        }
        if (signal_output) {
            m_ready->SignalOutput(system.Kernel());
        }
        m_cv.notify_one();
        return {~m_syncpoint, 0, value, 0};
    }

    bool RefuseNonDecoderImage(HLERequestContext& ctx, u32 image) {
        if (!m_objects->IsOtherImage(image)) {
            return false;
        }
        LOG_WARNING(Service, "{} {} refused: image {} is not a decoder image", GetServiceName(),
                    ctx.GetCommand(), image);
        TipcReplyResult(ctx, Kernel::ResultInvalidHandle);
        return true;
    }

    void RegisterBuffer(HLERequestContext& ctx) {
        Log(ctx, "register output");
        if (RefuseNonDecoderImage(ctx, ctx.CommandBuffer()[2])) {
            return;
        }
        const auto handle = HandOut(ctx.CommandBuffer()[2], std::nullopt);
        TipcReplyWords(ctx, {handle[0], handle[1], handle[2], handle[3]});
    }

    void ReleaseBuffer(HLERequestContext& ctx) {
        const auto* w = ctx.CommandBuffer();
        Log(ctx, "release output");
        if (RefuseNonDecoderImage(ctx, w[2])) {
            return;
        }
        const auto handle = HandOut(w[2], Fence{~w[4], w[6]});
        TipcReplyWords(ctx, {handle[0], handle[1], handle[2], handle[3]});
    }

    void UnregisterBuffer(HLERequestContext& ctx) {
        Log(ctx, "unregister output");
        const u32 image = ctx.CommandBuffer()[2];
        {
            std::scoped_lock lk{m_mutex};
            std::erase(m_free, image);
            m_release_fences.erase(image);
        }
        TipcReplyWords(ctx, {});
    }

    void SubmitInput(HLERequestContext& ctx) {
        const auto* w = ctx.CommandBuffer();
        const size_t words = 2 + 3 * ctx.BufferDescriptorA().size();
        const u64 pts = u64{w[words]} | (u64{w[words + 1]} << 32);
        const bool end = (w[words + 2] & 0xFF) != 0;
        Log(ctx, "submit");
        Input input{{}, pts, end};
        if (!ctx.BufferDescriptorA().empty()) {
            const auto data = ctx.ReadBufferA(0);
            input.data.assign(data.begin(), data.end());
        }
        {
            std::scoped_lock lk{m_mutex};
            m_inputs.push_back(std::move(input));
            m_stream_ended = false;
            m_input_ended = end;
            m_ready->room.store(!end && m_inputs.size() < MaxQueuedInputs, std::memory_order_relaxed);
        }
        m_cv.notify_one();
        const u64 id = ++m_submitted;
        TipcReplyWords(ctx, {static_cast<u32>(id), static_cast<u32>(id >> 32)});
    }

    void Flush(HLERequestContext& ctx) {
        Log(ctx, ctx.GetCommand() == 8 ? "flush" : "stop");
        if (ctx.GetCommand() == 207) {
            m_ready->SetRunning(system.Kernel(), false);
        }
        {
            std::scoped_lock lk{m_mutex};
            m_inputs.clear();
            std::erase_if(m_outputs, [](const Output& output) { return output.after_end; });
            m_flush = true;
            m_stream_ended = false;
            m_input_ended = false;
            m_ready->room.store(true, std::memory_order_relaxed);
            m_ready->output_ready.store(!m_outputs.empty(), std::memory_order_relaxed);
            if (ctx.GetCommand() == 207) {
                CompleteHandedFences();
            }
        }
        m_cv.notify_one();
        TipcReplyWords(ctx, {});
    }

    void Finalize(HLERequestContext& ctx) {
        Log(ctx, "finalize");
        m_ready->SetRunning(system.Kernel(), false);
        {
            std::scoped_lock lk{m_mutex};
            CompleteHandedFences();
        }
        TipcReplyWords(ctx, {});
    }

    void CompleteHandedFences() {
        if (m_syncpoint == NoSyncpoint) {
            return;
        }
        auto& syncpoints = system.Host1x().GetSyncpointManager();
        const u32 target = m_sync_base + m_handed;
        u32 current = static_cast<u32>(syncpoints.GetGuestSyncpointValue(m_syncpoint));
        while (static_cast<s32>(target - current) > 0) {
            syncpoints.IncrementGuest(m_syncpoint);
            ++current;
        }
    }

    void GetOutputInfo(HLERequestContext& ctx) {
        Log(ctx, "output info");
        std::optional<Output> output;
        {
            std::scoped_lock lk{m_mutex};
            if (!m_outputs.empty()) {
                output = m_outputs.front();
                m_outputs.pop_front();
            }
            m_ready->output_ready.store(!m_outputs.empty(), std::memory_order_relaxed);
        }
        if (!output) {
            IPC::ResponseBuilder rb{ctx, 2};
            rb.PushRaw<u32>(0x1c286f);
            return;
        }
        const u64 pts_ns = output->pts * 1000;
        TipcReplyWords(ctx, {output->image, output->width, output->height, output->width,
                             output->height, 0, static_cast<u32>(pts_ns),
                             static_cast<u32>(pts_ns >> 32), output->end ? 1U : 0U, 0, 0, 0, 0,
                             0, 0, 0});
    }

    void DecodeLoop() {
        Common::SetCurrentThreadName("nx2:vdec");
        std::unique_ptr<Tegra::Host1x::Nx2VideoDecoder> decoder;
        std::vector<Tegra::Host1x::Nx2Picture> pictures;
        std::vector<u8> bytes;
        std::vector<u8> tiled_bytes;
        std::unique_lock lk{m_mutex};
        while (true) {
            m_cv.wait(lk, [&] {
                return m_quit || m_flush || (!m_decoded.empty() && !m_free.empty()) ||
                       (!m_inputs.empty() && m_decoded.size() < MaxDecodedAhead);
            });
            if (m_quit) {
                return;
            }
            if (m_flush) {
                m_flush = false;
                m_decoded.clear();
                m_last_decoded_pts = 0;
                m_end_queued = false;
                if (decoder) {
                    lk.unlock();
                    decoder->Reset();
                    lk.lock();
                }
                continue;
            }
            if (!m_decoded.empty() && !m_free.empty()) {
                Decoded frame = std::move(m_decoded.front());
                m_decoded.pop_front();
                const u32 image = m_free.front();
                m_free.pop_front();
                std::optional<Fence> fence;
                if (const auto it = m_release_fences.find(image); it != m_release_fences.end()) {
                    fence = it->second;
                    m_release_fences.erase(it);
                }
                lk.unlock();
                if (fence) {
                    WaitForRelease(*fence);
                }
                const auto [width, height] =
                    WriteImage(decoder.get(), image, frame, bytes, tiled_bytes);
                lk.lock();
                m_outputs.push_back({image, width, height, frame.pts, frame.end, false});
                m_out_width = width;
                m_out_height = height;
                if (frame.end) {
                    m_stream_ended = true;
                    m_ready->room.store(false, std::memory_order_relaxed);
                }
                system.Host1x().GetSyncpointManager().IncrementGuest(m_syncpoint);
                m_ready->SignalOutput(system.Kernel());
                ++m_frames_out;
                if (m_frames_out == 1 || (m_frames_out % 600) == 0 || frame.end) {
                    LOG_INFO(Service, "{} frame {} ({}x{}, pts {} us{}) in image {}",
                             GetServiceName(), m_frames_out, width, height, frame.pts,
                             frame.end ? ", end of stream" : "", image);
                }
                continue;
            }
            Input input = std::move(m_inputs.front());
            m_inputs.pop_front();
            if (!m_stream_ended && !m_input_ended) {
                m_ready->room.store(m_inputs.size() < MaxQueuedInputs, std::memory_order_relaxed);
            }
            if ((!decoder || !decoder->IsOpen()) &&
                !Tegra::Host1x::ParseNx2VideoConfiguration(m_configuration)) {
                const std::string_view text{reinterpret_cast<const char*>(m_configuration.data()),
                                            m_configuration.size()};
                std::string_view codec;
                for (const std::string_view candidate : {"video/avc", "video/vp9", "video/vp8"}) {
                    if (text.find(candidate) != std::string_view::npos) {
                        codec = candidate;
                        break;
                    }
                }
                if (codec.empty() && Tegra::Host1x::IsH264Stream(input.data)) {
                    codec = "video/avc";
                }
                if (!codec.empty()) {
                    LOG_INFO(Service, "{} {}-byte configuration without a codec, using \"{}\"",
                             GetServiceName(), m_configuration.size(), codec);
                    m_configuration.assign(codec.begin(), codec.end());
                }
            }
            const auto configuration = m_configuration;
            lk.unlock();
            if (!decoder || !std::ranges::equal(decoder->Configuration(), configuration)) {
                decoder = std::make_unique<Tegra::Host1x::Nx2VideoDecoder>(configuration);
            }
            pictures.clear();
            decoder->Decode(input.data, input.pts, pictures);
            if (input.end) {
                decoder->Drain(pictures);
            }
            lk.lock();
            if (m_flush) {
                continue;
            }
            for (auto& picture : pictures) {
                const u64 pts = picture.pts;
                m_last_decoded_pts = pts;
                m_decoded.push_back({std::move(picture), pts, false});
            }
            if (!input.end && !pictures.empty()) {
                m_end_queued = false;
            }
            if (input.end && !m_end_queued) {
                m_decoded.push_back({std::nullopt, m_last_decoded_pts, true});
                m_end_queued = true;
            }
        }
    }

    void WaitForRelease(const Fence& fence) {
        if (fence.syncpoint >= HostSyncpoints) {
            return;
        }
        auto& syncpoints = system.Host1x().GetSyncpointManager();
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds{100};
        while (!syncpoints.IsReadyGuest(fence.syncpoint, fence.value) &&
               std::chrono::steady_clock::now() < deadline) {
            std::this_thread::sleep_for(std::chrono::milliseconds{1});
        }
    }

    std::pair<u32, u32> WriteImage(Tegra::Host1x::Nx2VideoDecoder* decoder, u32 image_id,
                                   const Decoded& frame, std::vector<u8>& bytes,
                                   std::vector<u8>& tiled_bytes) {
        const auto image_mutex = m_objects->DecoderMutex(image_id);
        if (!image_mutex) {
            if (m_objects->IsOtherImage(image_id)) {
                static std::atomic<bool> warned{};
                if (!warned.exchange(true, std::memory_order_relaxed)) {
                    LOG_WARNING(Service,
                                "nx2:vdec frame for image {}, not a decoder image: skipped",
                                image_id);
                }
            }
            return {m_width, m_height};
        }
        std::unique_lock image_lock{*image_mutex};
        u64 address{};
        Nx2DecoderImageLayout layout{};
        {
            std::scoped_lock lk{m_objects->mutex};
            const auto image = m_objects->images.find(image_id);
            if (image == m_objects->images.end() || !image->second.decoder ||
                image->second.decoder_mutex != image_mutex) {
                return {m_width, m_height};
            }
            layout = Nx2CalculateDecoderImageLayout(image->second.preference.data());
            const auto memory = m_objects->memories.find(image->second.memory);
            if (memory != m_objects->memories.end() && memory->second.address != 0 &&
                !Nx2NativeObjects::Holds(memory->second, image->second.offset, layout.size)) {
                Nx2NativeObjects::WarnOutsideMemory("write", image_id, image->second.offset,
                                                    layout.size,
                                                    Nx2NativeObjects::Limit(memory->second));
            } else if (memory != m_objects->memories.end() && memory->second.address != 0) {
                address = memory->second.address + image->second.offset;
            }
        }
        if (!frame.picture || decoder == nullptr || address == 0 ||
            system.ApplicationProcess() == nullptr) {
            return {std::min(m_width, layout.width), std::min(m_height, layout.height)};
        }
        const u32 width = std::min(frame.picture->width, layout.width);
        const u32 height = std::min(frame.picture->height, layout.height);
        bytes.resize(layout.size);
        decoder->Render(*frame.picture, layout.format, width, height, layout.pitch,
                        layout.chroma_offset, bytes);
        DumpFrame(bytes, layout, width, height);
        auto& memory = system.ApplicationMemory();
        if (layout.block_linear) {
            tiled_bytes.assign(layout.size, 0);
            Tegra::Texture::SwizzleSubrect(tiled_bytes, bytes, 4, layout.width, layout.height, 1,
                                           0, 0, width, height, layout.gob_height_log2, 0,
                                           static_cast<u32>(layout.pitch), true);
            memory.WriteBlock(address, tiled_bytes.data(), tiled_bytes.size());
            if (const auto device =
                    Nvidia::Devices::Nx2GpuMemoryRegistry::Get().DeviceAddressOf(address)) {
                system.GPU().InvalidateRegion(*device, tiled_bytes.size());
            }
            return {width, height};
        }
        memory.WriteBlock(address, bytes.data(), layout.pitch * height);
        if (layout.format == Tegra::Host1x::Nx2PictureFormat::Nv12) {
            memory.WriteBlock(address + layout.chroma_offset, bytes.data() + layout.chroma_offset,
                              layout.pitch * ((height + 1) / 2));
        }
        if (const auto device = Nvidia::Devices::Nx2GpuMemoryRegistry::Get().DeviceAddressOf(address)) {
            system.GPU().InvalidateRegion(*device, layout.size);
        }
        return {width, height};
    }

    void DumpFrame(const std::vector<u8>& bytes, const Nx2DecoderImageLayout& layout, u32 width,
                   u32 height) {
        static const char* const directory = std::getenv("EDEN_NX2_VDEC_DUMP");
        if (directory == nullptr || (m_frames_out % 120) != 0) {
            return;
        }
        const u32 bpp = layout.format == Tegra::Host1x::Nx2PictureFormat::Nv12 ? 1 : 4;
        const u32 w = width / 4;
        const u32 h = height / 4;
        const std::string path = fmt::format("{}/nx2-vdec-{:05}.pgm", directory, m_frames_out + 1);
        if (std::FILE* file = std::fopen(path.c_str(), "wb")) {
            std::fprintf(file, "P5 %u %u 255\n", w, h);
            for (u32 y = 0; y < h; ++y) {
                for (u32 x = 0; x < w; ++x) {
                    std::fputc(bytes[y * 4 * layout.pitch + x * 4 * bpp], file);
                }
            }
            std::fclose(file);
        }
        if (layout.format != Tegra::Host1x::Nx2PictureFormat::Nv12) {
            const std::string color_path =
                fmt::format("{}/nx2-vdec-{:05}.ppm", directory, m_frames_out + 1);
            if (std::FILE* file = std::fopen(color_path.c_str(), "wb")) {
                std::fprintf(file, "P6 %u %u 255\n", w, h);
                const bool bgra = layout.format == Tegra::Host1x::Nx2PictureFormat::Bgra8;
                for (u32 y = 0; y < h; ++y) {
                    for (u32 x = 0; x < w; ++x) {
                        const u8* pixel = bytes.data() + y * 4 * layout.pitch + x * 16;
                        std::fputc(pixel[bgra ? 2 : 0], file);
                        std::fputc(pixel[1], file);
                        std::fputc(pixel[bgra ? 0 : 2], file);
                    }
                }
                std::fclose(file);
            }
        }
    }

    KernelHelpers::ServiceContext m_context;
    std::shared_ptr<Nx2NativeObjects> m_objects;
    Kernel::KEvent* m_event{};
    std::shared_ptr<Nx2VideoReadyState> m_ready = std::make_shared<Nx2VideoReadyState>();
    std::shared_ptr<Core::Timing::EventType> m_ready_timer;
    u64 m_submitted{};
    u32 m_syncpoint{NoSyncpoint};
    u32 m_sync_base{};

    std::mutex m_mutex;
    std::condition_variable m_cv;
    std::vector<u8> m_configuration;
    u32 m_width{};
    u32 m_height{};
    u32 m_out_width{};
    u32 m_out_height{};
    u32 m_handed{};
    u64 m_frames_out{};
    std::deque<Input> m_inputs;
    std::deque<Decoded> m_decoded;
    std::deque<u32> m_free;
    std::map<u32, Fence> m_release_fences;
    std::deque<Output> m_outputs;
    u64 m_last_decoded_pts{};
    bool m_stream_ended{};
    bool m_end_queued{};
    bool m_input_ended{};
    bool m_flush{};
    bool m_quit{};
    std::thread m_worker;
};

class INx2GraphicsSystemSession final : public ServiceFramework<INx2GraphicsSystemSession> {
public:
    explicit INx2GraphicsSystemSession(
        Core::System& system_,
        std::shared_ptr<Nx2NativeObjects> objects_ = std::make_shared<Nx2NativeObjects>())
        : ServiceFramework{system_, "nx2:gsv"}, m_objects{std::move(objects_)},
          m_context{system_, "nx2:gsv"} {
        RegisterHandlersTipc({
            {4, &INx2GraphicsSystemSession::Stub, "Boot (Switch 2, guessed)"},
            {5, &INx2GraphicsSystemSession::Stub, "Unknown5"},
            {101, &INx2GraphicsSystemSession::Stub, "Unknown101"},
            {202, &INx2GraphicsSystemSession::OpenSyncptSession, "OpenSyncptSession"},
            {204, &INx2GraphicsSystemSession::AttachSyncptMemory, "AttachSyncptMemory"},
            {305, &INx2GraphicsSystemSession::OpenViSession, "OpenViSession"},
            {497, &INx2GraphicsSystemSession::OpenGpuSession, "OpenGpuSession (guessed)"},
            {1121, &INx2GraphicsSystemSession::OpenGpuTimeSession, "OpenGpuTimeSession"},
            {111, &INx2GraphicsSystemSession::CreateNativeMemory, "CreateNativeMemory"},
            {112, &INx2GraphicsSystemSession::DestroyNativeMemory, "DestroyNativeMemory"},
            {114, &INx2GraphicsSystemSession::BindNativeMemory, "BindNativeMemory"},
            {115, &INx2GraphicsSystemSession::ConfigureNativeMemory, "ConfigureNativeMemory"},
            {314, &INx2GraphicsSystemSession::ConfigureWindowImagePool, "DestroyNativeWindowAliasImagePool"},
            {315, &INx2GraphicsSystemSession::ConfigureWindowImagePool, "CreateNativeWindowAliasImagePool"},
            {423, &INx2GraphicsSystemSession::BindNativeGpuMemory, "BindNativeGpuMemory"},
            {429, &INx2GraphicsSystemSession::CreateNativeImage, "CreateNativeImage"},
            {430, &INx2GraphicsSystemSession::DestroyNativeImage, "DestroyNativeImage"},
            {426, &INx2GraphicsSystemSession::QueryNativeImage, "MapNativeImage"},
            {427, &INx2GraphicsSystemSession::UnmapNativeImage, "UnmapNativeImage"},
            {428, &INx2GraphicsSystemSession::QueryNativeImage, "QueryNativeImage"},
            {435, &INx2GraphicsSystemSession::CalculateNativeImageSize, "CalculateNativeImageSize"},
            {1402, &INx2GraphicsSystemSession::OpenNvsrvSession, "OpenNvsrvSession (guessed)"},
            {1510, &INx2GraphicsSystemSession::CalculateRequirements, "CalculateRequirements"},
            {991, &INx2GraphicsSystemSession::CalculateDecoderImagePoolBuffer,
             "CalculateDecoderImagePoolBuffer"},
            {901, &INx2GraphicsSystemSession::Stub, "VideoInitialize (guessed)"},
            {903, &INx2GraphicsSystemSession::Stub, "VideoFinalize"},
            {902, &INx2GraphicsSystemSession::OpenVideoSession, "OpenVideoDecoderSession (guessed)"},
            {905, &INx2GraphicsSystemSession::OpenVideoSession, "OpenVideoDecoderSessionWithFlag"},
            {906, &INx2GraphicsSystemSession::OpenVideoSession, "OpenVideoDecoderSessionWithVersion"},
            {1001, &INx2GraphicsSystemSession::Stub, "VideoInitialize2 (guessed)"},
            {1002, &INx2GraphicsSystemSession::OpenVideoSession, "OpenVideoDecoderSession2 (guessed)"},
            {601, &INx2GraphicsSystemSession::Stub, "CameraInitialize"},
            {602, &INx2GraphicsSystemSession::OpenCameraSession, "OpenCameraContext"},
            {1201, &INx2GraphicsSystemSession::Stub, "ChatInitialize (guessed)"},
            {1202, &INx2GraphicsSystemSession::OpenChatSession, "OpenChatSession (guessed)"},
            {1211, &INx2GraphicsSystemSession::CreateNativeImage, "CreateChatImagePool (guessed)"},
            {1291, &INx2GraphicsSystemSession::CalculateChatImagePoolSize,
             "CalculateChatImagePoolSize (guessed)"},
            {911, &INx2GraphicsSystemSession::CreateDecoderImage, "CreateDecoderImage"},
            {912, &INx2GraphicsSystemSession::DestroyNativeImage, "DestroyDecoderImage"},
            {961, &INx2GraphicsSystemSession::GetCpuImageDescriptor, "GetCpuUserImageDescriptor"},
            {11, &INx2GraphicsSystemSession::RegisterClientHandle, "RegisterClientHandle"},
            {113, &INx2GraphicsSystemSession::StubReplyZeroed, "Unknown113"},
            {120, &INx2GraphicsSystemSession::StubReplyZeroed, "Unknown120"},
            {121, &INx2GraphicsSystemSession::StubReplyZeroed, "Unknown121"},
            {122, &INx2GraphicsSystemSession::StubReplyZeroed, "Unknown122"},
            {123, &INx2GraphicsSystemSession::StubReplyZeroed, "Unknown123"},
            {124, &INx2GraphicsSystemSession::StubReplyZeroed, "Unknown124"},
            {125, &INx2GraphicsSystemSession::StubReplyZeroed, "Unknown125"},
            {126, &INx2GraphicsSystemSession::GetSessionFlag, "GetSessionFlag"},
            {131, &INx2GraphicsSystemSession::StubReplyZeroed, "Unknown131"},
            {133, &INx2GraphicsSystemSession::StubReplyZeroed, "Unknown133"},
            {187, &INx2GraphicsSystemSession::StubReplyZeroed, "Unknown187"},
            {201, &INx2GraphicsSystemSession::CheckPermission, "CheckPermission201"},
            {211, &INx2GraphicsSystemSession::StubReplyZeroed, "Unknown211"},
            {212, &INx2GraphicsSystemSession::StubReplyZeroed, "Unknown212"},
            {213, &INx2GraphicsSystemSession::StubReplyZeroed, "Unknown213"},
            {214, &INx2GraphicsSystemSession::StubReplyZeroed, "Unknown214"},
            {215, &INx2GraphicsSystemSession::StubReplyZeroed, "Unknown215"},
            {301, &INx2GraphicsSystemSession::CheckPermission, "CheckPermission301"},
            {303, &INx2GraphicsSystemSession::StubReplyZeroed, "Unknown303"},
            {311, &INx2GraphicsSystemSession::CreateNativeImage, "CreateFeatureImagePool311"},
            {312, &INx2GraphicsSystemSession::DestroyNativeImage, "DestroyFeatureImagePool312"},
            {321, &INx2GraphicsSystemSession::CreateNativeImage, "CreateFeatureImagePool321"},
            {361, &INx2GraphicsSystemSession::GetCpuImageDescriptor, "GetFeatureCpuImageDescriptor361"},
            {391, &INx2GraphicsSystemSession::CalculateChatImagePoolSize, "CalculateFeatureImagePoolSize391"},
            {401, &INx2GraphicsSystemSession::CheckPermission, "CheckPermission401"},
            {402, &INx2GraphicsSystemSession::CheckPermission, "CheckPermission402"},
            {403, &INx2GraphicsSystemSession::CheckPermission, "CheckPermission403"},
            {424, &INx2GraphicsSystemSession::StubReplyZeroed, "Unknown424"},
            {425, &INx2GraphicsSystemSession::StubReplyZeroed, "Unknown425"},
            {434, &INx2GraphicsSystemSession::AttachGpuAddressSpace, "AttachGpuAddressSpace"},
            {436, &INx2GraphicsSystemSession::StubReplyZeroed, "Unknown436"},
            {461, &INx2GraphicsSystemSession::StubReplyZeroed, "Unknown461"},
            {462, &INx2GraphicsSystemSession::StubReplyZeroed, "Unknown462"},
            {463, &INx2GraphicsSystemSession::StubReplyZeroed, "Unknown463"},
            {464, &INx2GraphicsSystemSession::StubReplyZeroed, "Unknown464"},
            {465, &INx2GraphicsSystemSession::StubReplyZeroed, "Unknown465"},
            {466, &INx2GraphicsSystemSession::StubReplyZeroed, "Unknown466"},
            {467, &INx2GraphicsSystemSession::StubReplyZeroed, "Unknown467"},
            {468, &INx2GraphicsSystemSession::StubReplyZeroed, "Unknown468"},
            {493, &INx2GraphicsSystemSession::StubReplyZeroed, "Unknown493"},
            {494, &INx2GraphicsSystemSession::CheckPermission, "CheckPermission494"},
            {603, &INx2GraphicsSystemSession::ReplySuccess, "CameraFinalize"},
            {612, &INx2GraphicsSystemSession::DestroyNativeImage, "DestroyFeatureImagePool612"},
            {613, &INx2GraphicsSystemSession::StubReplyZeroed, "Unknown613"},
            {614, &INx2GraphicsSystemSession::StubReplyZeroed, "Unknown614"},
            {615, &INx2GraphicsSystemSession::CreateNativeImage, "CreateFeatureImagePool615"},
            {691, &INx2GraphicsSystemSession::CalculateChatImagePoolSize, "CalculateFeatureImagePoolSize691"},
            {801, &INx2GraphicsSystemSession::CheckPermission, "CheckPermission801"},
            {802, &INx2GraphicsSystemSession::StubReplyZeroed, "Unknown802"},
            {803, &INx2GraphicsSystemSession::StubReplyZeroed, "Unknown803"},
            {811, &INx2GraphicsSystemSession::CreateNativeImage, "CreateFeatureImagePool811"},
            {812, &INx2GraphicsSystemSession::DestroyNativeImage, "DestroyFeatureImagePool812"},
            {813, &INx2GraphicsSystemSession::StubReplyZeroed, "Unknown813"},
            {814, &INx2GraphicsSystemSession::StubReplyZeroed, "Unknown814"},
            {861, &INx2GraphicsSystemSession::GetCpuImageDescriptor, "GetFeatureCpuImageDescriptor861"},
            {891, &INx2GraphicsSystemSession::CalculateChatImagePoolSize, "CalculateFeatureImagePoolSize891"},
            {1003, &INx2GraphicsSystemSession::ReplySuccess, "VideoFinalize2"},
            {1011, &INx2GraphicsSystemSession::StubReplyZeroed, "Unknown1011"},
            {1012, &INx2GraphicsSystemSession::StubReplyZeroed, "Unknown1012"},
            {1091, &INx2GraphicsSystemSession::StubReplyZeroed, "Unknown1091"},
            {1101, &INx2GraphicsSystemSession::CheckPermission, "CheckPermission1101"},
            {1102, &INx2GraphicsSystemSession::CheckPermission, "CheckPermission1102"},
            {1111, &INx2GraphicsSystemSession::SetFeatureVersion, "SetFeatureVersion"},
            {1112, &INx2GraphicsSystemSession::StubReplyZeroed, "Unknown1112"},
            {1113, &INx2GraphicsSystemSession::StubReplyZeroed, "Unknown1113"},
            {1203, &INx2GraphicsSystemSession::StubReplyZeroed, "Unknown1203"},
            {1212, &INx2GraphicsSystemSession::DestroyNativeImage, "DestroyFeatureImagePool1212"},
            {1501, &INx2GraphicsSystemSession::CheckPermission, "CheckPermission1501"},
            {1502, &INx2GraphicsSystemSession::CheckPermission, "CheckPermission1502"},
            {1503, &INx2GraphicsSystemSession::CheckPermission, "CheckPermission1503"},
            {1601, &INx2GraphicsSystemSession::CheckPermission, "CheckPermission1601"},
            {1602, &INx2GraphicsSystemSession::StubReplyZeroed, "Unknown1602"},
            {1603, &INx2GraphicsSystemSession::StubReplyZeroed, "Unknown1603"},
            {1611, &INx2GraphicsSystemSession::CreateNativeImage, "CreateFeatureImagePool1611"},
            {1612, &INx2GraphicsSystemSession::DestroyNativeImage, "DestroyFeatureImagePool1612"},
            {1691, &INx2GraphicsSystemSession::CalculateChatImagePoolSize, "CalculateFeatureImagePoolSize1691"},
        });
    }

    ~INx2GraphicsSystemSession() override {
        if (m_syncpt_memory != nullptr) {
            system.Host1x().GetSyncpointManager().SetGuestMirror({});
        }
        if (m_syncpt_poll) {
            system.CoreTiming().UnscheduleEvent(m_syncpt_poll);
        }
        for (auto* event : m_syncpt_events) {
            if (event != nullptr) {
                m_context.CloseEvent(event);
            }
        }
    }

private:
    void CheckPermission(HLERequestContext& ctx) {
        LOG_DEBUG(Service, "nx2:gsv TIPC {} permission check", ctx.GetCommand());
        TipcReplyWords(ctx, {});
    }

    void GetSessionFlag(HLERequestContext& ctx) {
        WarnCompatibilityReply(ctx, "returns an unverified session flag value of 0");
        TipcReplyWords(ctx, {0});
    }

    void AttachGpuAddressSpace(HLERequestContext& ctx) {
        const u32 id = ctx.CommandBuffer()[2];
        LOG_INFO(Service, "nx2:gsv TIPC 434 address space {:#x}", id);
        m_address_spaces.insert(id);
        TipcReplyWords(ctx, {});
    }

    void RegisterClientHandle(HLERequestContext& ctx) {
        if (m_client_handle_registered) {
            LOG_WARNING(Service, "nx2:gsv TIPC 11 called twice");
            IPC::ResponseBuilder rb{ctx, 2};
            rb.Push(ResultUnknown);
            return;
        }
        m_client_handle_registered = true;
        TipcReplyWords(ctx, {});
    }

    void SetFeatureVersion(HLERequestContext& ctx) {
        const u32 value = ctx.CommandBuffer()[2];
        if (std::exchange(m_feature_version, value) != value) {
            LOG_INFO(Service, "nx2:gsv TIPC 1111 value {:#x}", value);
        }
        TipcReplyWords(ctx, {});
    }

    std::set<u32> m_address_spaces;
    bool m_client_handle_registered = false;
    u32 m_feature_version = ~0U;

    static size_t TipcDataOffset(const u32* cmd_buf) {
        if ((cmd_buf[1] & 0x80000000) == 0) {
            return 2;
        }
        const u32 desc = cmd_buf[2];
        return 3 + ((desc & 1) ? 2 : 0) + ((desc >> 1) & 0xF) + ((desc >> 5) & 0xF);
    }

    void ReplySuccess(HLERequestContext& ctx) {
        TipcReplyWords(ctx, {});
    }

    void Stub(HLERequestContext& ctx) {
        WarnCompatibilityReply(ctx, "result-only success without implementing the command");
        IPC::ResponseBuilder rb{ctx, 2};
        rb.Push(ResultSuccess);
    }

    void OpenVideoSession(HLERequestContext& ctx) {
        const auto* w = ctx.CommandBuffer();
        const bool second = ctx.GetCommand() == 1002;
        LOG_INFO(Service, "nx2:gsv TIPC {} [2]={:#x} [3]={:#x} [4]={:#x}, returning a video decoder session",
                 ctx.GetCommand(), w[2], w[3], w[4]);
        ReturnRawSession(system, ctx,
                         std::make_shared<INx2VideoSession>(system, m_objects,
                                                            second ? "nx2:vdec2" : "nx2:vdec"));
    }

    void OpenCameraSession(HLERequestContext& ctx) {
        WarnCompatibilityReply(ctx, "opens a camera session without an accessory backend");
        ReturnRawSession(system, ctx, std::make_shared<INx2CameraSession>(system));
    }

    void OpenChatSession(HLERequestContext& ctx) {
        LOG_WARNING(Service, "(STUBBED) nx2:gsv TIPC 1202, returning a nx2:chat session");
        ReturnRawSession(system, ctx, std::make_shared<INx2ChatGsvSession>(system));
    }

    void OpenSyncptSession(HLERequestContext& ctx) {
        LOG_WARNING(Service, "(STUBBED) nx2:gsv TIPC 202, returning a nx2:syncpt session");
        ReturnRawSession(system, ctx, std::make_shared<INx2SyncptSession>(system));
    }

    void OpenGpuTimeSession(HLERequestContext& ctx) {
        ReturnRawSession(system, ctx, std::make_shared<INx2GpuTimeSession>(system));
    }

    static constexpr u32 SyncptValuesOffset = 0x40;
    static constexpr u32 SyncptRoSummaryOffset = 0x1040;
    static constexpr u32 SyncptRoBitsOffset = 0x1100;
    static constexpr u32 SyncptRwSummaryOffset = 0x0;
    static constexpr u32 SyncptRwBitsOffset = 0x100;
    void AttachSyncptMemory(HLERequestContext& ctx) {
        std::scoped_lock lock{m_syncpt_mutex};
        const auto* cmd_buf = ctx.CommandBuffer();
        const size_t data = TipcDataOffset(cmd_buf);
        const u32 version_requested = cmd_buf[data];
        const u32 max_syncpoints = std::min<u32>(cmd_buf[data + 1], (0x1000 - 0x40) / 8);
        LOG_DEBUG(Service, "nx2:gsv TIPC 204, version={} max_syncpoints={:#x}",
                  version_requested, max_syncpoints);

        auto rw = ctx.GetObjectFromHandle<Kernel::KTransferMemory>(ctx.GetCopyHandle(0));
        auto ro = ctx.GetObjectFromHandle<Kernel::KTransferMemory>(ctx.GetCopyHandle(1));
        if (rw.IsNotNull() && ro.IsNotNull() && ro->GetSize() >= 0x2000) {
            m_syncpt_memory = &ro->GetOwner()->GetMemory();
            m_syncpt_rw = GetInteger(rw->GetSourceAddress());
            m_syncpt_ro = GetInteger(ro->GetSourceAddress());
            m_syncpt_count = max_syncpoints;
            auto& memory = *m_syncpt_memory;
            memory.Write32(m_syncpt_ro + 0x00, 1);
            WarnCompatibilityReply(ctx, "writes an unverified syncpoint page word at +4 as 0");
            memory.Write32(m_syncpt_ro + 0x04, 0);
            memory.Write32(m_syncpt_ro + 0x08, max_syncpoints);
            memory.Write32(m_syncpt_ro + 0x0c, SyncptValuesOffset);
            memory.Write32(m_syncpt_ro + 0x10, SyncptRwSummaryOffset);
            memory.Write32(m_syncpt_ro + 0x14, SyncptRoSummaryOffset);
            memory.Write32(m_syncpt_ro + 0x18, SyncptRwBitsOffset);
            memory.Write32(m_syncpt_ro + 0x1c, SyncptRoBitsOffset);
            system.Host1x().GetSyncpointManager().SetGuestMirror(
                [memory = m_syncpt_memory, values = m_syncpt_ro + SyncptValuesOffset,
                 count = std::min(m_syncpt_count, HostSyncpoints)](u32 id, u32 value) {
                    if (id < count) {
                        memory->Write64(values + u64{id} * 8, value);
                    }
                });
            if (!m_syncpt_poll) {
                m_syncpt_poll = Core::Timing::CreateEvent(
                    "nx2:gsv:SyncptPoll",
                    [this](s64, std::chrono::nanoseconds) -> std::optional<std::chrono::nanoseconds> {
                        PollSyncpts();
                        return std::nullopt;
                    });
                system.CoreTiming().ScheduleLoopingEvent(SyncptPollInterval, SyncptPollInterval,
                                                         m_syncpt_poll);
            }
        } else {
            LOG_ERROR(Service, "nx2:gsv TIPC 204: missing syncpt transfer memory");
        }

        if (m_syncpt_events[0] == nullptr) {
            m_syncpt_events[0] = m_context.CreateEvent("nx2:gsv:SyncptRequest");
            m_syncpt_events[1] = m_context.CreateEvent("nx2:gsv:SyncptNotify");
        }
        IPC::ResponseBuilder rb{ctx, 2, 2, 0};
        rb.Push(ResultSuccess);
        rb.PushCopyObjects(ctx, *m_syncpt_events[0]);
        rb.PushCopyObjects(ctx, m_syncpt_events[1]->GetReadableEvent());
    }

    void PollSyncpts() {
        std::scoped_lock lock{m_syncpt_mutex};
        if (m_syncpt_memory == nullptr) {
            return;
        }
        auto& manager = system.Host1x().GetSyncpointManager();
        bool acked = false;
        const u32 words = (m_syncpt_count + 63) / 64;
        for (u32 w = 0; w < words; ++w) {
            const u64 rw_bits = m_syncpt_memory->Read64(m_syncpt_rw + SyncptRwBitsOffset + w * 8);
            const u64 ro_address = m_syncpt_ro + SyncptRoBitsOffset + w * 8;
            if (m_syncpt_memory->Read64(ro_address) != rw_bits) {
                m_syncpt_memory->Write64(ro_address, rw_bits);
                acked = true;
            }
            if (w < HostSyncpoints / 64 && (rw_bits & manager.TakeMovedGuest(w)) != 0) {
                acked = true;
            }
        }
        m_syncpt_memory->Write64(m_syncpt_ro + SyncptRoSummaryOffset,
                                 m_syncpt_memory->Read64(m_syncpt_rw + SyncptRwSummaryOffset));
        if (acked) {
            m_syncpt_events[1]->Signal(system.Kernel());
        }
    }

    void CalculateRequirements(HLERequestContext& ctx) {
        const auto* w = ctx.CommandBuffer();
        const auto layout = Nx2CalculateImageLayout(w + 2);
        LOG_DEBUG(Service, "nx2:gsv 1510 kind={} {}x{} block={} pitch={:#x} format={} -> size={:#x} align={:#x}",
                  w[3], layout.width, layout.height, layout.block_height_log2, layout.pitch, w[8],
                  layout.size, layout.alignment);
        TipcReplyWords(ctx, {static_cast<u32>(layout.size), static_cast<u32>(layout.size >> 32),
                             static_cast<u32>(layout.alignment),
                             static_cast<u32>(layout.alignment >> 32)});
    }

    void CalculateDecoderImagePoolBuffer(HLERequestContext& ctx) {
        const auto* w = ctx.CommandBuffer();
        const u32 count = std::max<u32>(w[18], 1);
        const auto checked = Nx2CheckedDecoderPool(w + 2, count);
        if (!checked) {
            const auto asked = Nx2CalculateDecoderImageLayout(w + 2);
            LOG_WARNING(Service, "nx2:gsv 991 decoder image pool refused: code={} {}x{} count={}",
                        asked.code, asked.width, asked.height, count);
            TipcReplyResult(ctx, Kernel::ResultOutOfMemory);
            return;
        }
        const auto& layout = *checked;
        const u64 size = layout.size * count;
        const u64 alignment = 64 * 128;
        LOG_INFO(Service, "nx2:gsv 991 decoder image pool code={} {}x{} count={} -> size={:#x}",
                 layout.code, layout.width, layout.height, count, size);
        TipcReplyWords(ctx, {static_cast<u32>(size), static_cast<u32>(size >> 32),
                             static_cast<u32>(alignment), static_cast<u32>(alignment >> 32)});
    }

    void CalculateNativeImageSize(HLERequestContext& ctx) {
        const auto* w = ctx.CommandBuffer();
        const u64 size = Nx2CalculateImageLayout(w + 2).size * std::max<u32>(w[18], 1);
        LOG_DEBUG(Service, "nx2:gsv 435 count={} -> size={:#x}", w[18], size);
        TipcReplyWords(ctx, {static_cast<u32>(size), static_cast<u32>(size >> 32)});
    }

    static u64 Pair(const u32* w, size_t i) {
        return u64{w[i]} | (u64{w[i + 1]} << 32);
    }

    void CreateNativeMemory(HLERequestContext& ctx) {
        const auto* w = ctx.CommandBuffer();
        const u64 size = Pair(w, 3);
        std::scoped_lock lk{m_objects->mutex};
        const auto taken = m_objects->TakeMemoryId();
        if (!taken) {
            LOG_WARNING(Service, "nx2:gsv 111 CreateNativeMemory refused: no memory ids left");
            TipcReplyResult(ctx, Kernel::ResultOutOfResource);
            return;
        }
        const u32 id = *taken;
        m_objects->memories[id] = {size, 0};
        LOG_INFO(Service, "nx2:gsv 111 CreateNativeMemory mode={} size={:#x} -> id {}", w[2] & 0xFF,
                 size, id);
        TipcReplyWords(ctx, {id});
    }

    void DestroyNativeMemory(HLERequestContext& ctx) {
        const u32 id = ctx.CommandBuffer()[2];
        std::vector<std::shared_ptr<std::mutex>> image_mutexes;
        {
            std::scoped_lock lk{m_objects->mutex};
            for (const auto& [image_id, image] : m_objects->images) {
                if (image.memory == id && image.decoder_mutex) {
                    image_mutexes.push_back(image.decoder_mutex);
                }
            }
        }
        std::vector<std::unique_lock<std::mutex>> image_locks;
        image_locks.reserve(image_mutexes.size());
        for (const auto& image_mutex : image_mutexes) {
            image_locks.emplace_back(*image_mutex);
        }
        std::vector<u64> leases;
        {
            std::scoped_lock lk{m_objects->mutex};
            leases = m_objects->TakeMappingLeases(
                [id](const auto& mapping) { return mapping.memory == id; });
            m_objects->memories.erase(id);
        }
        image_locks.clear();
        for (const u64 lease : leases) {
            Nvidia::Devices::Nx2GpuMemoryRegistry::Get().ReleaseNative(lease);
        }
        LOG_DEBUG(Service, "nx2:gsv 112 DestroyNativeMemory id {}", id);
        TipcReplyWords(ctx, {});
    }

    void ConfigureNativeMemory(HLERequestContext& ctx) {
        TipcReplyWords(ctx, {0, 0});
    }

    void BindNativeMemory(HLERequestContext& ctx) {
        const auto* w = ctx.CommandBuffer();
        if (!BindMemory(w[2], Pair(w, 3), Pair(w, 5), "114")) {
            TipcReplyResult(ctx, Kernel::ResultInvalidHandle);
            return;
        }
        TipcReplyWords(ctx, {});
    }

    void BindNativeGpuMemory(HLERequestContext& ctx) {
        const auto* w = ctx.CommandBuffer();
        LOG_DEBUG(Service, "nx2:gsv 423 parent={} offset={:#x}", w[7], Pair(w, 8));
        if (!BindMemory(w[2], Pair(w, 3), Pair(w, 5), "423")) {
            TipcReplyResult(ctx, Kernel::ResultInvalidHandle);
            return;
        }
        TipcReplyWords(ctx, {});
    }

    bool BindMemory(u32 id, u64 address, u64 size, const char* command) {
        std::scoped_lock lk{m_objects->mutex};
        const auto found = m_objects->memories.find(id);
        if (found == m_objects->memories.end()) {
            LOG_WARNING(Service, "nx2:gsv {} refused: no native memory {}", command, id);
            return false;
        }
        auto& memory = found->second;
        if (memory.bound && memory.address == address && memory.bound_size == size) {
            return true;
        }
        m_objects->ReleaseMappings([id](const auto& mapping) { return mapping.memory == id; });
        memory.address = address;
        memory.bound_size = size;
        memory.bound = true;
        if (memory.size == 0) {
            memory.size = size;
        }
        LOG_INFO(Service, "nx2:gsv {} bind native memory {} at {:#x}+{:#x}", command, id, address,
                 size);
        return true;
    }

    void CreateNativeImage(HLERequestContext& ctx) {
        const auto* w = ctx.CommandBuffer();
        std::scoped_lock lk{m_objects->mutex};
        const u32 count = std::max<u32>(w[18], 1);
        const auto taken =
            count <= Nx2MaxNativeImages ? m_objects->TakeImageIds(count) : std::nullopt;
        if (!taken) {
            LOG_WARNING(Service, "nx2:gsv {} native image refused: count={}", ctx.GetCommand(),
                        count);
            TipcReplyResult(ctx, Kernel::ResultOutOfResource);
            return;
        }
        const u32 id = *taken;
        auto& image = m_objects->images[id];
        image.count = count;
        image.memory = w[19];
        std::copy_n(w + 2, image.preference.size(), image.preference.begin());
        image.size = Nx2CalculateImageLayout(w + 2).size;
        LOG_INFO(Service,
                 "nx2:gsv {} CreateNativeImage memory={} count={} size={:#x} format={} "
                 "word7={:#x} -> id {}",
                 ctx.GetCommand(), w[19], w[18], image.size, image.preference[6],
                 image.preference[7], id);
        TipcReplyWords(ctx, {id});
    }

    void CalculateChatImagePoolSize(HLERequestContext& ctx) {
        const auto* w = ctx.CommandBuffer();
        const auto layout = Nx2CalculateImageLayout(w + 2);
        const u64 size = layout.size * std::max<u32>(w[18], 1);
        LOG_DEBUG(Service, "nx2:gsv 1291 {}x{} count={} -> size={:#x}", layout.width,
                  layout.height, w[18], size);
        TipcReplyWords(ctx, {static_cast<u32>(size), static_cast<u32>(size >> 32),
                             static_cast<u32>(layout.alignment),
                             static_cast<u32>(layout.alignment >> 32)});
    }

    void QueryNativeImage(HLERequestContext& ctx) {
        using Nvidia::Devices::Nx2GpuMappingTable;
        const u32 handle = ctx.CommandBuffer()[2];
        const bool map = ctx.GetCommand() == 426;
        std::scoped_lock lk{m_objects->mutex};
        std::array<u32, 16> preference{};
        u64 image_offset = 0;
        u64 memory_address = 0;
        bool decoder_image = false;
        auto it = m_objects->images.upper_bound(handle);
        if (it == m_objects->images.begin()) {
            InvalidNativeImage(ctx);
            return;
        }
        --it;
        const auto& image = it->second;
        const u64 index = handle - it->first;
        if (index >= image.count || image.size == 0 ||
            index > (std::numeric_limits<u64>::max() - image.offset) / image.size) {
            InvalidNativeImage(ctx);
            return;
        }
        preference = image.preference;
        decoder_image = image.decoder;
        image_offset = image.offset + index * image.size;
        auto layout = Nx2CalculateImageLayout(preference.data());
        if (decoder_image) {
            const auto decoder_layout = Nx2CalculateDecoderImageLayout(preference.data());
            if (decoder_layout.block_linear) {
                layout.pitch = decoder_layout.pitch;
                layout.block_height_log2 = decoder_layout.gob_height_log2 + 3;
                layout.size = decoder_layout.size;
            }
        }
        u64 gpu_address = 0;
        u64 last_address = image_offset;
        if (map) {
            const auto memory_it = m_objects->memories.find(image.memory);
            if (memory_it == m_objects->memories.end()) {
                InvalidNativeImage(ctx);
                return;
            }
            const auto& memory = memory_it->second;
            memory_address = memory.address;
            const u64 bound = Nx2NativeObjects::Limit(memory);
            const auto range = Nx2GpuMappingTable::ImageRange(memory_address, bound, image_offset,
                                                            layout.size);
            if (!range || layout.size != image.size ||
                layout.size > std::numeric_limits<u32>::max()) {
                InvalidNativeImage(ctx);
                return;
            }
            gpu_address = memory_address + image_offset;
            last_address = gpu_address + layout.size - 1;
            const auto lease = Nvidia::Devices::Nx2GpuMemoryRegistry::Get().AcquireNative(
                range->gpu, range->size);
            if (!lease) {
                InvalidNativeImage(ctx);
                return;
            }
            m_objects->mappings.push_back(
                {image.memory, handle, ctx.CommandBuffer()[4], gpu_address, last_address, *lease});
        }
        std::array<u32, 37> words{};
        words[0] = static_cast<u32>(gpu_address);
        words[1] = static_cast<u32>(gpu_address >> 32);
        words[2] = static_cast<u32>(last_address);
        words[3] = static_cast<u32>(last_address >> 32);
        u32* const desc = words.data() + 4;
        desc[0] = 1;
        desc[1] = preference[1];
        desc[2] = preference[2];
        desc[4] = layout.block_height_log2;
        desc[5] = static_cast<u32>(layout.pitch / 64);
        desc[8] = 1;
        desc[9] = 1;
        desc[11] = static_cast<u32>(layout.size);
        WarnCompatibilityReply(ctx, "returns unverified native-image block height and pitch fields");
        if (Nx2ImageTrace()) {
            LOG_INFO(Service,
                     "nx2:gsv {} handle={} {}x{} size={:#x} gpu={:#x} block_height_log2={} "
                     "pitch_bytes={} pitch_gobs={}",
                     ctx.GetCommand(), handle, layout.width, layout.height, layout.size, gpu_address,
                     desc[4], layout.pitch, desc[5]);
        }
        IPC::ResponseBuilder rb{ctx, static_cast<u32>(2 + words.size())};
        rb.PushRaw<u32>(ResultSuccess.raw);
        for (const u32 w : words) {
            rb.Push<u32>(w);
        }
    }

    static void InvalidNativeImage(HLERequestContext& ctx) {
        IPC::ResponseBuilder rb{ctx, 2};
        rb.PushRaw<u32>(0x100f3);
    }

    void UnmapNativeImage(HLERequestContext& ctx) {
        const auto* words = ctx.CommandBuffer();
        const u64 first = Pair(words, 4);
        const u64 last = Pair(words, 6);
        std::scoped_lock lk{m_objects->mutex};
        const auto it = std::find_if(m_objects->mappings.begin(), m_objects->mappings.end(),
                                     [&](const auto& mapping) {
            return mapping.image == words[2] && mapping.address_space == words[3] &&
                   mapping.first == first && mapping.last == last;
        });
        if (it == m_objects->mappings.end()) {
            InvalidNativeImage(ctx);
            return;
        }
        Nvidia::Devices::Nx2GpuMemoryRegistry::Get().ReleaseNative(it->lease);
        m_objects->mappings.erase(it);
        TipcReplyWords(ctx, {});
    }

    void CreateDecoderImage(HLERequestContext& ctx) {
        const auto* w = ctx.CommandBuffer();
        const u32 count = std::max<u32>(w[18], 1);
        const auto checked = Nx2CheckedDecoderPool(w + 2, count);
        if (!checked) {
            const auto asked = Nx2CalculateDecoderImageLayout(w + 2);
            LOG_WARNING(Service, "nx2:gsv 911 decoder images refused: code={} {}x{} count={}",
                        asked.code, asked.width, asked.height, count);
            TipcReplyResult(ctx, Kernel::ResultOutOfMemory);
            return;
        }
        const auto& layout = *checked;
        std::scoped_lock lk{m_objects->mutex};
        const auto memory = m_objects->memories.find(w[19]);
        if (memory == m_objects->memories.end() ||
            !Nx2NativeObjects::Holds(memory->second, 0, layout.size * count)) {
            LOG_WARNING(Service,
                        "nx2:gsv 911 decoder images refused: code={} {}x{} count={} do not fit "
                        "memory {}",
                        layout.code, layout.width, layout.height, count, w[19]);
            TipcReplyResult(ctx, Kernel::ResultInvalidSize);
            return;
        }
        const auto taken = m_objects->TakeImageIds(count);
        if (!taken) {
            LOG_WARNING(Service, "nx2:gsv 911 decoder images refused: no image ids left");
            TipcReplyResult(ctx, Kernel::ResultOutOfResource);
            return;
        }
        const u32 first = *taken;
        for (u32 i = 0; i < count; ++i) {
            auto& image = m_objects->images[first + i];
            image.memory = w[19];
            std::copy_n(w + 2, image.preference.size(), image.preference.begin());
            image.size = layout.size;
            image.offset = layout.size * i;
            image.decoder = true;
            image.decoder_mutex = std::make_shared<std::mutex>();
        }
        LOG_INFO(Service, "nx2:gsv 911 decoder images {}..{} code={} {}x{} in memory {}", first,
                 first + count - 1, layout.code, layout.width, layout.height, w[19]);
        TipcReplyWords(ctx, {first});
    }

    void GetCpuImageDescriptor(HLERequestContext& ctx) {
        const u32 id = ctx.CommandBuffer()[2];
        std::array<u32, 32> words{};
        {
            std::scoped_lock lk{m_objects->mutex};
            const auto image = m_objects->images.find(id);
            if (image != m_objects->images.end() && image->second.decoder) {
                const auto layout = Nx2CalculateDecoderImageLayout(image->second.preference.data());
                words = Nx2DecoderCpuImageDescriptor(layout, image->second.offset);
            }
        }
        if (Nx2FirstVideoCommand("nx2:gsv", 961) || words[0] == 0) {
            LOG_INFO(Service, "nx2:gsv 961 image {} -> kind {:#x} offset {:#x} pitch {:#x}", id,
                     words[0], words[2], words[4]);
        }
        TipcReplyWords(ctx, words);
    }

    void DestroyNativeImage(HLERequestContext& ctx) {
        const u32 id = ctx.CommandBuffer()[2];
        const auto image_mutex = m_objects->DecoderMutex(id);
        std::unique_lock<std::mutex> image_lock;
        if (image_mutex) {
            image_lock = std::unique_lock{*image_mutex};
        }
        std::vector<u64> leases;
        {
            std::scoped_lock lk{m_objects->mutex};
            if (const auto it = m_objects->images.find(id); it != m_objects->images.end()) {
                const u32 count = it->second.count;
                leases = m_objects->TakeMappingLeases([id, count](const auto& mapping) {
                    return mapping.image >= id && mapping.image - id < count;
                });
            }
            m_objects->images.erase(id);
        }
        if (image_lock.owns_lock()) {
            image_lock.unlock();
        }
        for (const u64 lease : leases) {
            Nvidia::Devices::Nx2GpuMemoryRegistry::Get().ReleaseNative(lease);
        }
        TipcReplyWords(ctx, {});
    }

    void ConfigureWindowImagePool(HLERequestContext& ctx) {
        const u32 id = ctx.CommandBuffer()[2];
        const bool create = ctx.GetCommand() == 315;
        std::scoped_lock lk{m_objects->mutex};
        if (auto it = m_objects->images.find(id); it != m_objects->images.end()) {
            it->second.window_pool = create;
        }
        LOG_INFO(Service, "nx2:gsv {} window image pool image {}", ctx.GetCommand(), id);
        TipcReplyWords(ctx, {});
    }

    void OpenViSession(HLERequestContext& ctx) {
        const auto* cmd_buf = ctx.CommandBuffer();
        const size_t data = TipcDataOffset(cmd_buf);
        LOG_WARNING(Service, "(STUBBED) nx2:gsv TIPC 305 arg={:#x}, returning a nx2:vi2 session",
                    u64{cmd_buf[data]} | (u64{cmd_buf[data + 1]} << 32));
        ReturnRawSession(system, ctx, std::make_shared<INx2Vi2Session>(system, m_objects));
    }

    void OpenGpuSession(HLERequestContext& ctx) {
        const auto* cmd_buf = ctx.CommandBuffer();
        const size_t data = TipcDataOffset(cmd_buf);
        LOG_WARNING(Service, "(STUBBED) nx2:gsv TIPC 497 arg={:#x}, returning a nx2:gpu session",
                    u64{cmd_buf[data]} | (u64{cmd_buf[data + 1]} << 32));
        ReturnRawSession(system, ctx, std::make_shared<INx2GpuSession>(system));
    }

    void OpenNvsrvSession(HLERequestContext& ctx) {
        LOG_WARNING(Service, "(STUBBED) nx2:gsv TIPC 1402, returning an nvdrv-backed nx2:nvsrv session");
        auto module = system.ServiceManager().GetService<Nvidia::NVDRV>("nvdrv", true)->GetModule();
        auto nvsrv = std::make_shared<Nvidia::NVDRV>(system, module, "nx2:nvsrv");
        nvsrv->InitializeForProcess(ctx.GetThread().GetOwnerProcess());
        ReturnRawSession(system, ctx, std::move(nvsrv));
    }

    static constexpr std::chrono::nanoseconds SyncptPollInterval{std::chrono::microseconds{500}};

    std::shared_ptr<Nx2NativeObjects> m_objects;
    KernelHelpers::ServiceContext m_context;
    std::array<Kernel::KEvent*, 2> m_syncpt_events{};
    std::mutex m_syncpt_mutex;
    Core::Memory::Memory* m_syncpt_memory{};
    u64 m_syncpt_rw{};
    u64 m_syncpt_ro{};
    u32 m_syncpt_count{};
    std::shared_ptr<Core::Timing::EventType> m_syncpt_poll;
};

}

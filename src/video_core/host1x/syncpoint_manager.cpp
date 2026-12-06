// SPDX-FileCopyrightText: Copyright 2025 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-FileCopyrightText: 2021 yuzu Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <vector>
#include "common/logging.h"
#include "common/scope_exit.h"
#include "video_core/host1x/syncpoint_manager.h"

namespace Tegra {

namespace Host1x {

// Set while this thread runs due actions; a cancel from inside one must not wait for itself.
static thread_local bool running_on_this_thread = false;

// The puller's fence action and the 3D sync_info register take the syncpoint id from the guest's
// command stream (24 and 16 bits): an id past the table indexed unrelated memory as an action list
// and crashed in Increment.
bool SyncpointManager::IsValidSyncpoint(u32 syncpoint_id) {
    if (syncpoint_id < SyncpointManager::NUM_MAX_SYNCPOINTS) [[likely]] {
        return true;
    }
    static std::atomic_flag logged;
    if (!logged.test_and_set()) {
        LOG_ERROR(HW_GPU, "Syncpoint {} is out of range, ignored (logged once)",
                  syncpoint_id);
    }
    return false;
}

SyncpointManager::ActionHandle SyncpointManager::RegisterAction(
    std::atomic<u32>& syncpoint, std::list<RegisteredAction>& action_storage, u32 expected_value,
    std::function<void()>&& action) {
    if (syncpoint.load(std::memory_order_acquire) >= expected_value) {
        action();
        return {};
    }

    std::scoped_lock lk(guard);
    if (syncpoint.load(std::memory_order_relaxed) >= expected_value) {
        action();
        return {};
    }
    auto it = action_storage.begin();
    while (it != action_storage.end()) {
        if (it->expected_value >= expected_value) {
            break;
        }
        ++it;
    }
    return action_storage.emplace(it, expected_value, ++last_action_id, std::move(action))->id;
}

void SyncpointManager::DeregisterAction(std::list<RegisteredAction>& action_storage,
                                        const ActionHandle& handle) {
    if (handle == 0) {
        return; // It ran inside RegisterAction
    }
    std::unique_lock lk(guard);

    for (auto it = action_storage.begin(); it != action_storage.end(); it++) {
        if (it->id == handle) {
            action_storage.erase(it);
            return;
        }
    }
    if (running_on_this_thread) {
        return;
    }
    const auto is_pending = [&] {
        for (const auto* batch : due_batches) {
            for (const auto& action : batch->actions) {
                if (action.id == handle) {
                    return !action.done.load(std::memory_order_seq_cst);
                }
            }
        }
        return false;
    };
    if (!is_pending()) {
        return;
    }
    deregister_waiters.fetch_add(1, std::memory_order_seq_cst);
    SCOPE_EXIT {
        deregister_waiters.fetch_sub(1, std::memory_order_seq_cst);
    };
    actions_done_cv.wait(lk, [&] { return !is_pending(); });
}

void SyncpointManager::DeregisterGuestAction(u32 syncpoint_id, const ActionHandle& handle) {
    if (!IsValidSyncpoint(syncpoint_id)) {
        return;
    }
    DeregisterAction(guest_action_storage[syncpoint_id], handle);
}

void SyncpointManager::DeregisterHostAction(u32 syncpoint_id, const ActionHandle& handle) {
    if (!IsValidSyncpoint(syncpoint_id)) {
        return;
    }
    DeregisterAction(host_action_storage[syncpoint_id], handle);
}

void SyncpointManager::IncrementGuest(u32 syncpoint_id) {
    if (!IsValidSyncpoint(syncpoint_id)) {
        return;
    }
    Increment(syncpoints_guest[syncpoint_id], wait_guest_cv, guest_action_storage[syncpoint_id],
              syncpoint_id);
}

void SyncpointManager::SetGuestMirror(GuestMirror mirror) {
    std::scoped_lock lk(guard);
    guest_mirror = std::move(mirror);
    if (guest_mirror) {
        for (u32 id = 0; id < NUM_MAX_SYNCPOINTS; ++id) {
            guest_mirror(id, syncpoints_guest[id].load(std::memory_order_acquire));
        }
    }
}

void SyncpointManager::IncrementHost(u32 syncpoint_id) {
    if (!IsValidSyncpoint(syncpoint_id)) {
        return;
    }
    Increment(syncpoints_host[syncpoint_id], wait_host_cv, host_action_storage[syncpoint_id]);
}

void SyncpointManager::WaitGuest(u32 syncpoint_id, u32 expected_value) {
    if (!IsValidSyncpoint(syncpoint_id)) {
        return;
    }
    Wait(syncpoints_guest[syncpoint_id], wait_guest_cv, expected_value);
}

void SyncpointManager::WaitHost(u32 syncpoint_id, u32 expected_value) {
    if (!IsValidSyncpoint(syncpoint_id)) {
        return;
    }
    Wait(syncpoints_host[syncpoint_id], wait_host_cv, expected_value);
}

bool SyncpointManager::WaitHost(u32 syncpoint_id, u32 expected_value,
                                const std::stop_token& stop_token) {
    if (!IsValidSyncpoint(syncpoint_id)) {
        return true;
    }
    std::atomic<u32>& syncpoint = syncpoints_host[syncpoint_id];
    const auto reached = [&] {
        return syncpoint.load(std::memory_order_acquire) >= expected_value;
    };
    if (reached()) {
        return true;
    }
    const std::stop_callback wake{stop_token, [this] {
        std::scoped_lock lk(guard);
        wait_host_cv.notify_all();
    }};
    std::unique_lock lk(guard);
    wait_host_cv.wait(lk, [&] { return reached() || stop_token.stop_requested(); });
    return reached();
}

bool SyncpointManager::WaitHostFor(u32 syncpoint_id, u32 expected_value,
                                   std::chrono::milliseconds timeout) {
    if (!IsValidSyncpoint(syncpoint_id)) {
        return true;
    }
    const auto& syncpoint = syncpoints_host[syncpoint_id];
    const auto reached = [&] { return syncpoint.load(std::memory_order_acquire) >= expected_value; };
    if (reached()) {
        return true;
    }
    std::unique_lock lk(guard);
    return wait_host_cv.wait_for(lk, timeout, reached);
}

bool SyncpointManager::WaitHostFor(u32 syncpoint_id, u32 expected_value,
                                   std::chrono::milliseconds timeout,
                                   const std::stop_token& stop_token) {
    if (!IsValidSyncpoint(syncpoint_id)) {
        return true;
    }
    const auto& syncpoint = syncpoints_host[syncpoint_id];
    const auto reached = [&] { return syncpoint.load(std::memory_order_acquire) >= expected_value; };
    if (reached()) {
        return true;
    }
    if (stop_token.stop_requested()) {
        return false;
    }
    const std::stop_callback wake{stop_token, [this] {
        std::scoped_lock lk(guard);
        wait_host_cv.notify_all();
    }};
    std::unique_lock lk(guard);
    wait_host_cv.wait_for(lk, timeout, [&] { return reached() || stop_token.stop_requested(); });
    return reached();
}

void SyncpointManager::Increment(std::atomic<u32>& syncpoint, std::condition_variable& wait_cv,
                                 std::list<RegisteredAction>& action_storage,
                                 std::optional<u32> mirrored_id) {
    DueBatch due;
    {
        std::scoped_lock lk(guard);
        if (mirrored_id && guest_mirror) {
            guest_mirror(*mirrored_id, syncpoint.load(std::memory_order_relaxed) + 1);
        }
        const u32 new_value{syncpoint.fetch_add(1, std::memory_order_acq_rel) + 1};
        if (mirrored_id) {
            guest_moved[*mirrored_id / 64].fetch_or(u64{1} << (*mirrored_id % 64),
                                                    std::memory_order_acq_rel);
        }
        auto it = action_storage.begin();
        while (it != action_storage.end() && it->expected_value <= new_value) {
            due.actions.splice(due.actions.end(), action_storage, it++);
        }
        if (!due.actions.empty()) {
            due_batches.push_back(&due);
        }
        wait_cv.notify_all();
    }
    if (due.actions.empty()) {
        return;
    }
    const bool outer = running_on_this_thread;
    running_on_this_thread = true;
    SCOPE_EXIT {
        running_on_this_thread = outer;
        std::scoped_lock lk(guard);
        std::erase(due_batches, &due);
        actions_done_cv.notify_all();
    };
    for (auto& registered : due.actions) {
        registered.action();
        registered.done.store(true, std::memory_order_seq_cst);
        if (deregister_waiters.load(std::memory_order_seq_cst) != 0) {
            std::scoped_lock lk(guard);
            actions_done_cv.notify_all();
        }
    }
}

void SyncpointManager::Wait(std::atomic<u32>& syncpoint, std::condition_variable& wait_cv,
                            u32 expected_value) {
    const auto pred = [&]() { return syncpoint.load(std::memory_order_acquire) >= expected_value; };
    if (pred()) {
        return;
    }

    std::unique_lock lk(guard);
    wait_cv.wait(lk, pred);
}

} // namespace Host1x

} // namespace Tegra

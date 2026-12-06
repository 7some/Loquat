// SPDX-FileCopyrightText: 2021 yuzu Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <functional>
#include <list>
#include <optional>
#include <mutex>
#include <stop_token>
#include <vector>

#include "common/common_types.h"
#include "core/test_seam_config.h"

namespace Tegra {

namespace Host1x {

class SyncpointManager {
public:
    static constexpr size_t NUM_MAX_SYNCPOINTS = 192;

    /// False (logged once) for an id past the tables; such ids come from guest data.
    static bool IsValidSyncpoint(u32 syncpoint_id);

    u32 GetGuestSyncpointValue(u32 id) const {
        return syncpoints_guest[id].load(std::memory_order_acquire);
    }

    u32 GetHostSyncpointValue(u32 id) const {
        return syncpoints_host[id].load(std::memory_order_acquire);
    }

    struct RegisteredAction {
        explicit RegisteredAction(u32 expected_value_, u64 id_, std::function<void()>&& action_)
            : expected_value{expected_value_}, id{id_}, action{std::move(action_)} {}
        u32 expected_value;
        u64 id;
        std::function<void()> action;
        std::atomic<bool> done{false};
    };
    /// Id of a registered action; 0 for one that already ran when it was registered. A list
    /// iterator could not tell a freed node from a later action allocated at its address.
    using ActionHandle = u64;

    template <typename Func>
    ActionHandle RegisterGuestAction(u32 syncpoint_id, u32 expected_value, Func&& action) {
        if (!IsValidSyncpoint(syncpoint_id)) {
            // No such syncpoint to wait on: count it as reached, or a composite never runs.
            action();
            return {};
        }
        return RegisterAction(syncpoints_guest[syncpoint_id], guest_action_storage[syncpoint_id],
                              expected_value, std::move(action));
    }

    template <typename Func>
    ActionHandle RegisterHostAction(u32 syncpoint_id, u32 expected_value, Func&& action) {
        if (!IsValidSyncpoint(syncpoint_id)) {
            action();
            return {};
        }
        return RegisterAction(syncpoints_host[syncpoint_id], host_action_storage[syncpoint_id],
                              expected_value, std::move(action));
    }

    void DeregisterGuestAction(u32 syncpoint_id, const ActionHandle& handle);

    void DeregisterHostAction(u32 syncpoint_id, const ActionHandle& handle);

    void IncrementGuest(u32 syncpoint_id);

    /// Called with a syncpoint's guest value after every guest increment, before the actions
    /// it meets run (empty to stop). Switch 2 clients read syncpoint values from a page the
    /// gsv service fills, and an action may wake a client that reads it right away.
    /// Setting one calls it for every syncpoint first, so the mirror alone keeps the page exact.
    using GuestMirror = std::function<void(u32 syncpoint_id, u32 value)>;
    void SetGuestMirror(GuestMirror mirror);

    /// Bits of the guest syncpoints 64 * word .. 64 * word + 63 incremented since the last call.
    u64 TakeMovedGuest(u32 word) {
        return guest_moved[word].exchange(0, std::memory_order_acq_rel);
    }

    void IncrementHost(u32 syncpoint_id);

    void WaitGuest(u32 syncpoint_id, u32 expected_value);

    void WaitHost(u32 syncpoint_id, u32 expected_value);

    bool WaitHost(u32 syncpoint_id, u32 expected_value, const std::stop_token& stop_token);

    bool WaitHostFor(u32 syncpoint_id, u32 expected_value, std::chrono::milliseconds timeout);

    bool WaitHostFor(u32 syncpoint_id, u32 expected_value, std::chrono::milliseconds timeout,
                     const std::stop_token& stop_token);

    bool IsReadyGuest(u32 syncpoint_id, u32 expected_value) const {
        return !IsValidSyncpoint(syncpoint_id) ||
               syncpoints_guest[syncpoint_id].load(std::memory_order_acquire) >= expected_value;
    }

    bool IsReadyHost(u32 syncpoint_id, u32 expected_value) const {
        return !IsValidSyncpoint(syncpoint_id) ||
               syncpoints_host[syncpoint_id].load(std::memory_order_acquire) >= expected_value;
    }

#if ORCHID_TEST_SEAMS
    size_t PendingHostActionCountForTest(u32 syncpoint_id) {
        if (!IsValidSyncpoint(syncpoint_id)) {
            return 0;
        }
        std::scoped_lock lk(guard);
        return host_action_storage[syncpoint_id].size();
    }
#endif

private:
    void Increment(std::atomic<u32>& syncpoint, std::condition_variable& wait_cv,
                   std::list<RegisteredAction>& action_storage,
                   std::optional<u32> mirrored_id = std::nullopt);

    ActionHandle RegisterAction(std::atomic<u32>& syncpoint,
                                std::list<RegisteredAction>& action_storage, u32 expected_value,
                                std::function<void()>&& action);

    void DeregisterAction(std::list<RegisteredAction>& action_storage, const ActionHandle& handle);

    void Wait(std::atomic<u32>& syncpoint, std::condition_variable& wait_cv, u32 expected_value);

    std::array<std::atomic<u32>, NUM_MAX_SYNCPOINTS> syncpoints_guest{};
    std::array<std::atomic<u32>, NUM_MAX_SYNCPOINTS> syncpoints_host{};

    std::array<std::list<RegisteredAction>, NUM_MAX_SYNCPOINTS> guest_action_storage;
    std::array<std::list<RegisteredAction>, NUM_MAX_SYNCPOINTS> host_action_storage;

    std::mutex guard;
    u64 last_action_id{}; ///< Guarded by guard
    GuestMirror guest_mirror; ///< Guarded by `guard`.
    std::array<std::atomic<u64>, (NUM_MAX_SYNCPOINTS + 63) / 64> guest_moved{};
    std::condition_variable wait_guest_cv;
    std::condition_variable wait_host_cv;
    std::condition_variable actions_done_cv;
    struct DueBatch {
        std::list<RegisteredAction> actions;
    };
    std::vector<DueBatch*> due_batches;
    std::atomic<u32> deregister_waiters{};
};

} // namespace Host1x

} // namespace Tegra

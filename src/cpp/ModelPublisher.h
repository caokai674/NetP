#pragma once

#include "../common.h"

#include <bpf/bpf.h>
#include <atomic>
#include <cstdint>
#include <cstring>

/*
 * ModelPublisher implements two-slot transactional model publication.
 *
 * Each slot and the selector map value contain a bpf_spin_lock on the eBPF side.
 * Userspace supplies the wire-compatible value and updates it with BPF_F_LOCK:
 *
 *   1. write {generation, complete weights} to the inactive slot under its lock
 *   2. publish {active_slot, generation} under the selector lock
 *
 * The dataplane acquires the same locks while copying selector/weights into a
 * per-CPU snapshot. This gives an explicit synchronization contract across CPU
 * architectures and prevents slot reuse from producing mixed-generation reads.
 *
 * One trainer thread owns this object, so no userspace mutex is required.
 */
class ModelPublisher {
public:
    using UpdateFn = int (*)(int, const void *, const void *, __u64);

    ModelPublisher(int weight_map_fd,
                   int model_state_map_fd,
                   UpdateFn update_fn = bpf_map_update_elem)
        : weight_map_fd_(weight_map_fd),
          model_state_map_fd_(model_state_map_fd),
          update_fn_(update_fn) {}

    bool initialize(const struct model_weights& weights) {
        if (!valid()) {
            return false;
        }

        const std::uint32_t slot0 = 0;
        const std::uint32_t slot1 = 1;
        const std::uint32_t state_key = 0;

        struct model_slot_wire initial_slot = {};
        initial_slot.generation = 0;
        std::memcpy(&initial_slot.weights, &weights, sizeof(weights));

        if (update_fn_(weight_map_fd_, &slot0, &initial_slot, BPF_F_LOCK) != 0) {
            return false;
        }
        if (update_fn_(weight_map_fd_, &slot1, &initial_slot, BPF_F_LOCK) != 0) {
            return false;
        }

        struct model_publish_state_wire state = {};
        state.active_slot = 0;
        state.generation = 0;
        if (update_fn_(model_state_map_fd_, &state_key, &state, BPF_F_LOCK) != 0) {
            return false;
        }

        active_slot_ = 0;
        generation_ = 0;
        initialized_ = true;
        return true;
    }

    bool publish(const struct model_weights& weights) {
        if (!initialized_ || !valid()) {
            return false;
        }

        const std::uint32_t next_slot =
            active_slot_.load(std::memory_order_relaxed) ^ 1u;
        const std::uint32_t next_generation =
            generation_.load(std::memory_order_relaxed) + 1u;

        struct model_slot_wire slot_value = {};
        slot_value.generation = next_generation;
        std::memcpy(&slot_value.weights, &weights, sizeof(weights));

        if (update_fn_(weight_map_fd_, &next_slot, &slot_value, BPF_F_LOCK) != 0) {
            return false;
        }

        const std::uint32_t state_key = 0;
        struct model_publish_state_wire next_state = {};
        next_state.active_slot = next_slot;
        next_state.generation = next_generation;

        if (update_fn_(model_state_map_fd_, &state_key, &next_state, BPF_F_LOCK) != 0) {
            return false;
        }

        active_slot_ = next_slot;
        generation_ = next_generation;
        return true;
    }

    bool initialized() const { return initialized_; }
    std::uint32_t active_slot() const {
        return active_slot_.load(std::memory_order_acquire);
    }
    std::uint32_t generation() const {
        return generation_.load(std::memory_order_acquire);
    }

private:
    bool valid() const {
        return weight_map_fd_ >= 0 && model_state_map_fd_ >= 0 &&
               update_fn_ != nullptr;
    }

    int weight_map_fd_ = -1;
    int model_state_map_fd_ = -1;
    UpdateFn update_fn_ = nullptr;
    std::atomic<std::uint32_t> active_slot_{0};
    std::atomic<std::uint32_t> generation_{0};
    bool initialized_ = false;
};

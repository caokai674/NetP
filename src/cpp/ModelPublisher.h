#pragma once

#include "../common.h"

#include <bpf/bpf.h>
#include <cstdint>

/*
 * ModelPublisher implements two-slot transactional model publication:
 *
 *   1. mark the inactive slot epoch odd (writer in progress)
 *   2. write the complete model to the inactive weight slot
 *   3. mark that slot epoch even (complete generation)
 *   4. publish {active_slot, generation} through model_state_map
 *
 * If step 1 fails, the active model is untouched.
 * If step 2 fails, the new bytes remain in the inactive slot and the kernel
 * continues using the previous active slot. A later publish safely overwrites
 * that inactive slot and retries the selector switch.
 *
 * One trainer thread owns this object, so no userspace lock is required.
 */
class ModelPublisher {
public:
    using UpdateFn = int (*)(int, const void *, const void *, __u64);

    ModelPublisher(int weight_map_fd,
                   int model_state_map_fd,
                   int model_epoch_map_fd,
                   UpdateFn update_fn = bpf_map_update_elem)
        : weight_map_fd_(weight_map_fd),
          model_state_map_fd_(model_state_map_fd),
          model_epoch_map_fd_(model_epoch_map_fd),
          update_fn_(update_fn) {}

    bool initialize(const struct model_weights& weights) {
        if (!valid()) {
            return false;
        }

        const std::uint32_t slot0 = 0;
        const std::uint32_t slot1 = 1;
        const std::uint32_t state_key = 0;
        const std::uint32_t epoch0 = 0;

        /* Seed both slots so either selector value is immediately valid. */
        if (update_fn_(weight_map_fd_, &slot0, &weights, BPF_ANY) != 0) {
            return false;
        }
        if (update_fn_(weight_map_fd_, &slot1, &weights, BPF_ANY) != 0) {
            return false;
        }
        if (update_fn_(model_epoch_map_fd_, &slot0, &epoch0, BPF_ANY) != 0) {
            return false;
        }
        if (update_fn_(model_epoch_map_fd_, &slot1, &epoch0, BPF_ANY) != 0) {
            return false;
        }

        struct model_publish_state state = {};
        state.active_slot = 0;
        state.generation = 0;
        if (update_fn_(model_state_map_fd_, &state_key, &state, BPF_ANY) != 0) {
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

        const std::uint32_t next_slot = active_slot_ ^ 1u;
        const std::uint32_t next_generation = generation_ + 2u;
        const std::uint32_t write_epoch = next_generation - 1u; /* odd = writer active */

        if (update_fn_(model_epoch_map_fd_, &next_slot, &write_epoch, BPF_ANY) != 0) {
            return false;
        }
        if (update_fn_(weight_map_fd_, &next_slot, &weights, BPF_ANY) != 0) {
            return false;
        }
        if (update_fn_(model_epoch_map_fd_, &next_slot, &next_generation, BPF_ANY) != 0) {
            return false;
        }

        const std::uint32_t state_key = 0;
        struct model_publish_state next_state = {};
        next_state.active_slot = next_slot;
        next_state.generation = next_generation;

        if (update_fn_(model_state_map_fd_, &state_key, &next_state, BPF_ANY) != 0) {
            return false;
        }

        active_slot_ = next_slot;
        generation_ = next_state.generation;
        return true;
    }

    bool initialized() const { return initialized_; }
    std::uint32_t active_slot() const { return active_slot_; }
    std::uint32_t generation() const { return generation_; }

private:
    bool valid() const {
        return weight_map_fd_ >= 0 && model_state_map_fd_ >= 0 &&
               model_epoch_map_fd_ >= 0 && update_fn_ != nullptr;
    }

    int weight_map_fd_ = -1;
    int model_state_map_fd_ = -1;
    int model_epoch_map_fd_ = -1;
    UpdateFn update_fn_ = nullptr;
    std::uint32_t active_slot_ = 0;
    std::uint32_t generation_ = 0;
    bool initialized_ = false;
};

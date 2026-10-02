#include "../src/cpp/ModelPublisher.h"

#include <cassert>
#include <cstdint>
#include <cstring>
#include <iostream>
#include <vector>

namespace {

constexpr int kWeightFd = 10;
constexpr int kStateFd = 11;

struct Call {
    int fd = -1;
    std::uint32_t key = 0;
    struct model_slot_wire slot = {};
    struct model_publish_state_wire state = {};
    __u64 flags = 0;
};

std::vector<Call> calls;
int fail_call = -1;
int call_index = 0;

int mock_update(int fd, const void *key, const void *value, __u64 flags) {
    ++call_index;
    if (call_index == fail_call) {
        return -1;
    }

    Call c;
    c.fd = fd;
    c.key = *static_cast<const std::uint32_t *>(key);
    c.flags = flags;
    if (fd == kWeightFd) {
        std::memcpy(&c.slot, value, sizeof(c.slot));
    } else if (fd == kStateFd) {
        std::memcpy(&c.state, value, sizeof(c.state));
    } else {
        return -1;
    }
    calls.push_back(c);
    return 0;
}

struct model_weights make_weights(short marker) {
    struct model_weights w = {};
    w.w1[0][0] = marker;
    w.b2[0] = static_cast<short>(marker + 1);
    return w;
}

void reset_mock(int fail_at = -1) {
    calls.clear();
    fail_call = fail_at;
    call_index = 0;
}

void test_initialize_seeds_both_locked_slots_before_selector() {
    reset_mock();
    ModelPublisher p(kWeightFd, kStateFd, mock_update);
    auto w = make_weights(10);

    assert(p.initialize(w));
    assert(p.initialized());
    assert(p.active_slot() == 0);
    assert(p.generation() == 0);
    assert(calls.size() == 3);

    assert(calls[0].fd == kWeightFd && calls[0].key == 0);
    assert(calls[0].flags == BPF_F_LOCK);
    assert(calls[0].slot.generation == 0);
    assert(calls[0].slot.weights.w1[0][0] == 10);

    assert(calls[1].fd == kWeightFd && calls[1].key == 1);
    assert(calls[1].flags == BPF_F_LOCK);
    assert(calls[1].slot.generation == 0);

    assert(calls[2].fd == kStateFd && calls[2].key == 0);
    assert(calls[2].flags == BPF_F_LOCK);
    assert(calls[2].state.active_slot == 0);
    assert(calls[2].state.generation == 0);
}

void test_publish_alternates_locked_slots_and_generation() {
    reset_mock();
    ModelPublisher p(kWeightFd, kStateFd, mock_update);
    assert(p.initialize(make_weights(1)));

    reset_mock();
    assert(p.publish(make_weights(20)));
    assert(calls.size() == 2);
    assert(calls[0].fd == kWeightFd && calls[0].key == 1);
    assert(calls[0].flags == BPF_F_LOCK);
    assert(calls[0].slot.generation == 1);
    assert(calls[0].slot.weights.w1[0][0] == 20);
    assert(calls[1].fd == kStateFd && calls[1].flags == BPF_F_LOCK);
    assert(calls[1].state.active_slot == 1);
    assert(calls[1].state.generation == 1);
    assert(p.active_slot() == 1);
    assert(p.generation() == 1);

    reset_mock();
    assert(p.publish(make_weights(30)));
    assert(calls[0].fd == kWeightFd && calls[0].key == 0);
    assert(calls[0].slot.generation == 2);
    assert(calls[1].state.active_slot == 0);
    assert(calls[1].state.generation == 2);
    assert(p.active_slot() == 0);
    assert(p.generation() == 2);
}

void test_weight_write_failure_keeps_active_model() {
    reset_mock();
    ModelPublisher p(kWeightFd, kStateFd, mock_update);
    assert(p.initialize(make_weights(1)));

    reset_mock(1);
    assert(!p.publish(make_weights(40)));
    assert(calls.empty());
    assert(p.active_slot() == 0);
    assert(p.generation() == 0);
}

void test_selector_failure_keeps_old_active_model_and_retries_same_slot() {
    reset_mock();
    ModelPublisher p(kWeightFd, kStateFd, mock_update);
    assert(p.initialize(make_weights(1)));

    reset_mock(2);
    assert(!p.publish(make_weights(50)));
    assert(calls.size() == 1);
    assert(calls[0].fd == kWeightFd && calls[0].key == 1);
    assert(calls[0].slot.generation == 1);
    assert(p.active_slot() == 0);
    assert(p.generation() == 0);

    reset_mock();
    assert(p.publish(make_weights(60)));
    assert(calls.size() == 2);
    assert(calls[0].fd == kWeightFd && calls[0].key == 1);
    assert(calls[0].slot.generation == 1);
    assert(calls[0].slot.weights.w1[0][0] == 60);
    assert(calls[1].state.active_slot == 1);
    assert(calls[1].state.generation == 1);
}

}  // namespace

int main() {
    test_initialize_seeds_both_locked_slots_before_selector();
    test_publish_alternates_locked_slots_and_generation();
    test_weight_write_failure_keeps_active_model();
    test_selector_failure_keeps_old_active_model_and_retries_same_slot();
    std::cout << "ModelPublisher tests passed\n";
    return 0;
}

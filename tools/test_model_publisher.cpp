#include "../src/cpp/ModelPublisher.h"

#include <cassert>
#include <cstdint>
#include <cstring>
#include <iostream>
#include <vector>

namespace {

constexpr int kWeightFd = 10;
constexpr int kStateFd = 11;
constexpr int kEpochFd = 12;

struct Call {
    int fd = -1;
    std::uint32_t key = 0;
    struct model_weights weights = {};
    struct model_publish_state state = {};
    std::uint32_t epoch = 0;
};

std::vector<Call> calls;
int fail_call = -1;
int call_index = 0;

int mock_update(int fd, const void *key, const void *value, __u64) {
    ++call_index;
    if (call_index == fail_call) {
        return -1;
    }

    Call c;
    c.fd = fd;
    c.key = *static_cast<const std::uint32_t *>(key);
    if (fd == kWeightFd) {
        std::memcpy(&c.weights, value, sizeof(c.weights));
    } else if (fd == kStateFd) {
        std::memcpy(&c.state, value, sizeof(c.state));
    } else if (fd == kEpochFd) {
        std::memcpy(&c.epoch, value, sizeof(c.epoch));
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

void test_initialize_seeds_both_slots_before_selector() {
    reset_mock();
    ModelPublisher p(kWeightFd, kStateFd, kEpochFd, mock_update);
    auto w = make_weights(10);

    assert(p.initialize(w));
    assert(p.initialized());
    assert(p.active_slot() == 0);
    assert(p.generation() == 0);
    assert(calls.size() == 5);
    assert(calls[0].fd == kWeightFd && calls[0].key == 0);
    assert(calls[1].fd == kWeightFd && calls[1].key == 1);
    assert(calls[2].fd == kEpochFd && calls[2].key == 0 && calls[2].epoch == 0);
    assert(calls[3].fd == kEpochFd && calls[3].key == 1 && calls[3].epoch == 0);
    assert(calls[4].fd == kStateFd && calls[4].key == 0);
    assert(calls[4].state.active_slot == 0);
    assert(calls[4].state.generation == 0);
}

void test_publish_alternates_inactive_slots_and_generation() {
    reset_mock();
    ModelPublisher p(kWeightFd, kStateFd, kEpochFd, mock_update);
    assert(p.initialize(make_weights(1)));

    calls.clear();
    call_index = 0;

    assert(p.publish(make_weights(20)));
    assert(calls.size() == 4);
    assert(calls[0].fd == kEpochFd && calls[0].key == 1 && calls[0].epoch == 1);
    assert(calls[1].fd == kWeightFd && calls[1].key == 1);
    assert(calls[2].fd == kEpochFd && calls[2].key == 1 && calls[2].epoch == 2);
    assert(calls[3].fd == kStateFd);
    assert(calls[3].state.active_slot == 1);
    assert(calls[3].state.generation == 2);
    assert(p.active_slot() == 1);
    assert(p.generation() == 2);

    calls.clear();
    call_index = 0;

    assert(p.publish(make_weights(30)));
    assert(calls[0].fd == kEpochFd && calls[0].key == 0 && calls[0].epoch == 3);
    assert(calls[1].fd == kWeightFd && calls[1].key == 0);
    assert(calls[2].fd == kEpochFd && calls[2].key == 0 && calls[2].epoch == 4);
    assert(calls[3].state.active_slot == 0);
    assert(calls[3].state.generation == 4);
    assert(p.active_slot() == 0);
    assert(p.generation() == 4);
}

void test_weight_write_failure_keeps_active_model() {
    reset_mock();
    ModelPublisher p(kWeightFd, kStateFd, kEpochFd, mock_update);
    assert(p.initialize(make_weights(1)));

    reset_mock(2);
    assert(!p.publish(make_weights(40)));
    assert(calls.size() == 1);
    assert(calls[0].fd == kEpochFd && calls[0].key == 1 && calls[0].epoch == 1);
    assert(p.active_slot() == 0);
    assert(p.generation() == 0);
}

void test_selector_failure_keeps_old_active_model_and_retries_same_slot() {
    reset_mock();
    ModelPublisher p(kWeightFd, kStateFd, kEpochFd, mock_update);
    assert(p.initialize(make_weights(1)));

    reset_mock(4);
    assert(!p.publish(make_weights(50)));
    assert(calls.size() == 3);
    assert(calls[0].fd == kEpochFd && calls[0].epoch == 1);
    assert(calls[1].fd == kWeightFd && calls[1].key == 1);
    assert(calls[2].fd == kEpochFd && calls[2].epoch == 2);
    assert(p.active_slot() == 0);
    assert(p.generation() == 0);

    reset_mock();
    assert(p.publish(make_weights(60)));
    assert(calls[0].fd == kEpochFd && calls[0].key == 1 && calls[0].epoch == 1);
    assert(calls[1].fd == kWeightFd && calls[1].key == 1);
    assert(calls[2].fd == kEpochFd && calls[2].epoch == 2);
    assert(calls[3].state.active_slot == 1);
    assert(calls[3].state.generation == 2);
}

}  // namespace

int main() {
    test_initialize_seeds_both_slots_before_selector();
    test_publish_alternates_inactive_slots_and_generation();
    test_weight_write_failure_keeps_active_model();
    test_selector_failure_keeps_old_active_model_and_retries_same_slot();
    std::cout << "ModelPublisher tests passed\n";
    return 0;
}

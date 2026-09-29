#pragma once

#include <bpf/bpf.h>
#include <bpf/libbpf.h>
#include <linux/types.h>
#include <cerrno>
#include <cstdint>
#include <vector>
#include <type_traits>

/*
 * Read one u64 value from a BPF_MAP_TYPE_PERCPU_ARRAY and sum all possible CPUs.
 *
 * The kernel/userspace ABI for per-CPU maps requires a buffer containing one
 * value for every possible CPU. u64 already satisfies the required 8-byte
 * stride/alignment, so a contiguous vector is sufficient.
 */
template <typename KeyT, typename ValueT>
static inline int bpf_percpu_u64_lookup_sum(int map_fd, const KeyT *key, ValueT *out) {
    static_assert(std::is_integral<KeyT>::value && sizeof(KeyT) == sizeof(__u32),
                  "per-cpu stats key must be a 32-bit integer");
    static_assert(std::is_integral<ValueT>::value && sizeof(ValueT) == sizeof(__u64),
                  "per-cpu stats output must be a 64-bit integer");

    if (map_fd < 0 || key == nullptr || out == nullptr) {
        errno = EINVAL;
        return -1;
    }

    static const int possible_cpus = libbpf_num_possible_cpus();
    if (possible_cpus <= 0) {
        errno = EINVAL;
        return -1;
    }

    thread_local std::vector<__u64> values(static_cast<size_t>(possible_cpus));

    if (bpf_map_lookup_elem(map_fd, key, values.data()) != 0) {
        *out = static_cast<ValueT>(0);
        return -1;
    }

    __u64 total = 0;
    for (const __u64 v : values) {
        total += v;
    }
    *out = static_cast<ValueT>(total);
    return 0;
}

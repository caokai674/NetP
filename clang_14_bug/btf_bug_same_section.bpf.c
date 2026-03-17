/*
 * 测试 1：多个静态数组在同一 .rodata section（默认行为）
 * 预期：BTF 偏移量可能都为 0（bug 表现）
 */
#include "../src/bpf/vmlinux.h"
#include <bpf/bpf_helpers.h>

/* 两个数组，不指定 section，默认都在 .rodata */
static const __u8 array_a[16] = {
    1, 2, 3, 4, 5, 6, 7, 8,
    9, 10, 11, 12, 13, 14, 15, 16
};

static const __u8 array_b[32] = {
    100, 101, 102, 103, 104, 105, 106, 107,
    108, 109, 110, 111, 112, 113, 114, 115,
    116, 117, 118, 119, 120, 121, 122, 123,
    124, 125, 126, 127, 128, 129, 130, 131
};

static const __u8 array_c[8] = {
    200, 201, 202, 203, 204, 205, 206, 207
};

SEC("xdp")
int test_prog(struct xdp_md *ctx) {
    __u32 idx = ctx->data & 0xF;
    
    /* 使用所有数组，防止被优化掉 */
    __u8 val_a = array_a[idx & 0xF];
    __u8 val_b = array_b[idx & 0x1F];
    __u8 val_c = array_c[idx & 0x7];
    
    return val_a + val_b + val_c;
}

char LICENSE[] SEC("license") = "GPL";

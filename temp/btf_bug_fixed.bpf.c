/*
 * 测试 Clang 14 BTF Bug 的修复方案：显式指定 section
 * 
 * 通过 __attribute__((section(".rodata.xxx"))) 显式指定 section，
 * 避免编译器的常量合并优化，使 BTF 与 ELF section 保持一致。
 */
#include "../src/bpf/vmlinux.h"
#include <bpf/bpf_helpers.h>

/* 显式指定不同的 section 名称 */
static volatile const __u8 array_small[8] __attribute__((section(".rodata.small"))) = {
    1, 2, 3, 4, 5, 6, 7, 8
};

static volatile const __u8 array_medium[16] __attribute__((section(".rodata.medium"))) = {
    10, 11, 12, 13, 14, 15, 16, 17,
    18, 19, 20, 21, 22, 23, 24, 25
};

static volatile const __u8 array_large[65] __attribute__((section(".rodata.large"))) = {
      0,   0,   0,   0,   0,   0,   0,   0,
      0,   0,   0,   1,   1,   1,   1,   1,
      2,   2,   3,   4,   5,   6,   8,  10,
     12,  15,  18,  22,  27,  32,  38,  44,
     50,  56,  62,  68,  73,  78,  82,  85,
     88,  90,  92,  94,  95,  96,  97,  98,
     98,  99,  99,  99,  99,  99, 100, 100,
    100, 100, 100, 100, 100, 100, 100, 100,
    100
};

SEC("xdp")
int test_prog(struct xdp_md *ctx) {
    __u32 idx = bpf_get_prandom_u32();
    
    __u8 val_a = array_small[idx & 0x7];
    __u8 val_b = array_medium[idx & 0xF];
    __u8 val_c = array_large[idx % 65];
    
    return val_a + val_b + val_c;
}

char LICENSE[] SEC("license") = "GPL";

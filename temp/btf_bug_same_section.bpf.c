/*
 * 测试 Clang 14 BTF Bug：多个静态数组不指定 section
 * 
 * 预期 Bug 表现：
 *   1. ELF 中出现 .rodata.cstXX sections（如 .rodata.cst8, .rodata.cst16）
 *   2. BTF DATASEC 声称 ".rodata"（size=0）
 *   3. BTF 中所有变量的 offset 都错误地为 0
 *   4. libbpf 加载时 BTF 验证失败
 */
#include "../src/bpf/vmlinux.h"
#include <bpf/bpf_helpers.h>

/* 不指定 section，让编译器自动合并到 .rodata.cstXX */
static volatile const __u8 array_small[8] = {
    1, 2, 3, 4, 5, 6, 7, 8
};

static volatile const __u8 array_medium[16] = {
    10, 11, 12, 13, 14, 15, 16, 17,
    18, 19, 20, 21, 22, 23, 24, 25
};

static volatile const __u8 array_large[65] = {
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

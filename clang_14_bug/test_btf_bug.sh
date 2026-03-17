#!/bin/bash
# 测试 Clang 14 BTF 偏移量 bug

set -e
cd /opt/net/temp

VMLINUX="../src/bpf/vmlinux.h"
CLANG_FLAGS="-O2 -g -target bpf -D__TARGET_ARCH_x86"

echo "=========================================="
echo "Clang 版本："
clang --version | head -1
echo "=========================================="

echo ""
echo "【测试 1】多个数组在同一 .rodata section（默认行为）"
echo "=========================================="

clang $CLANG_FLAGS -c btf_bug_same_section.bpf.c -o btf_bug_same_section.bpf.o

echo ""
echo "--- Section 信息 ---"
llvm-readelf -S btf_bug_same_section.bpf.o | grep -E "rodata|Name"

echo ""
echo "--- BTF 中的 DATASEC 信息 ---"
bpftool btf dump file btf_bug_same_section.bpf.o | grep -A 50 "DATASEC" | head -60

echo ""
echo ""
echo "【测试 2】多个数组在不同 section（workaround）"
echo "=========================================="

clang $CLANG_FLAGS -c btf_bug_separate_section.bpf.c -o btf_bug_separate_section.bpf.o

echo ""
echo "--- Section 信息 ---"
llvm-readelf -S btf_bug_separate_section.bpf.o | grep -E "rodata|Name"

echo ""
echo "--- BTF 中的 DATASEC 信息 ---"
bpftool btf dump file btf_bug_separate_section.bpf.o | grep -A 50 "DATASEC" | head -60

echo ""
echo ""
echo "【详细对比】BTF VAR 偏移量"
echo "=========================================="
echo ""
echo "--- 同一 section 的 VAR 偏移量 ---"
bpftool btf dump file btf_bug_same_section.bpf.o format raw | grep -E "VAR|DATASEC" | head -20

echo ""
echo "--- 不同 section 的 VAR 偏移量 ---"
bpftool btf dump file btf_bug_separate_section.bpf.o format raw | grep -E "VAR|DATASEC" | head -20

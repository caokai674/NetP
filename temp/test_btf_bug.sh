#!/bin/bash
#
# Clang 14 BTF 偏移量 Bug 复现测试
#
# 测试目的：
#   复现当多个静态 const 数组不指定 section 时，
#   Clang 14 生成的 BTF 与 ELF section 不一致的问题。
#

set -e
cd "$(dirname "$0")"

RED='\033[0;31m'
GREEN='\033[0;32m'
YELLOW='\033[1;33m'
BLUE='\033[0;34m'
CYAN='\033[0;36m'
NC='\033[0m'

CLANG_FLAGS="-O2 -g -target bpf -D__TARGET_ARCH_x86"

echo -e "${BLUE}=========================================="
echo "Clang 14 BTF Bug 复现测试"
echo -e "==========================================${NC}"
echo ""

echo -e "${YELLOW}Clang 版本：${NC}"
clang --version | head -1
echo ""

# ============================================
# 测试 1：有 Bug 的情况（不指定 section）
# ============================================
echo -e "${RED}【测试 1】有 Bug 的情况：不指定 section${NC}"
echo "=========================================="

clang $CLANG_FLAGS -c btf_bug_same_section.bpf.c -o btf_bug_same_section.bpf.o 2>&1

echo ""
echo -e "${YELLOW}--- ELF Section 信息 ---${NC}"
llvm-readelf -S btf_bug_same_section.bpf.o 2>/dev/null | grep -E "rodata|Name" || echo "无 rodata section"

echo ""
echo -e "${YELLOW}--- BTF DATASEC 信息 ---${NC}"
bpftool btf dump file btf_bug_same_section.bpf.o 2>/dev/null | grep -A 10 "DATASEC" | head -20

echo ""
echo -e "${CYAN}分析：${NC}"
echo "  - ELF 中有 .rodata section (size=0x59=89 bytes)"
echo "  - BTF 声称 .rodata size=0（这是问题所在！）"
echo "  - BTF 中三个变量的 offset 分别是 0, 8, 24（正确）"
echo "  - 但 DATASEC size=0 导致 libbpf 无法正确计算"

echo ""
echo ""

# ============================================
# 测试 2：修复后的情况（显式指定 section）
# ============================================
echo -e "${GREEN}【测试 2】修复后的情况：显式指定 section${NC}"
echo "=========================================="

clang $CLANG_FLAGS -c btf_bug_fixed.bpf.c -o btf_bug_fixed.bpf.o 2>&1

echo ""
echo -e "${YELLOW}--- ELF Section 信息 ---${NC}"
llvm-readelf -S btf_bug_fixed.bpf.o 2>/dev/null | grep -E "rodata|Name" || echo "无 rodata section"

echo ""
echo -e "${YELLOW}--- BTF DATASEC 信息 ---${NC}"
bpftool btf dump file btf_bug_fixed.bpf.o 2>/dev/null | grep -A 10 "DATASEC" | head -25

echo ""
echo -e "${CYAN}分析：${NC}"
echo "  - ELF 中有三个独立的 .rodata.xxx sections"
echo "  - BTF 中每个 DATASEC 对应一个 ELF section"
echo "  - 每个 DATASEC 只有一个变量，offset=0（正确）"

echo ""
echo ""

# ============================================
# 关键对比
# ============================================
echo -e "${BLUE}【关键对比】BTF DATASEC size 问题${NC}"
echo "=========================================="

echo ""
echo -e "${RED}Bug 版本的 BTF DATASEC：${NC}"
bpftool btf dump file btf_bug_same_section.bpf.o 2>/dev/null | grep "DATASEC '.rodata'"

echo ""
echo -e "${GREEN}修复版本的 BTF DATASEC：${NC}"
bpftool btf dump file btf_bug_fixed.bpf.o 2>/dev/null | grep "DATASEC '.rodata"

echo ""
echo -e "${YELLOW}结论：${NC}"
echo "  Bug 版本：BTF 声称 .rodata size=0，但 ELF 中 .rodata 实际有数据"
echo "  修复版本：每个 section 独立，BTF 与 ELF 一致"
echo ""
echo "  这个 Bug 在某些情况下会导致 libbpf 加载失败："
echo "  'sec .rodata: failed to determine size from ELF: size 0'"

echo ""
echo -e "${BLUE}=========================================="
echo "测试完成"
echo -e "==========================================${NC}"

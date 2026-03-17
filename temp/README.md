# Clang 14 BTF Bug 复现测试

## Bug 概述

当多个静态 `const` 数组不指定 section 时，Clang 14 生成的 BTF 与 ELF section 信息不一致。

## Bug 表现

| 项目 | Bug 版本 | 修复版本 |
|------|----------|----------|
| ELF Section | `.rodata` (size=0x59) | `.rodata.small`, `.rodata.medium`, `.rodata.large` |
| BTF DATASEC | `.rodata` size=0 | 三个独立的 DATASEC |
| 变量 offset | 0, 8, 24（正确） | 每个都是 0（正确） |

## 关键问题

```
BTF DATASEC '.rodata' size=0 vlen=3
```

BTF 声称 `.rodata` 的 size=0，但 ELF 中 `.rodata` 实际有 89 字节数据。

这会导致 libbpf 在某些情况下加载失败：
```
sec '.rodata': failed to determine size from ELF: size 0
```

## 文件说明

- `btf_bug_same_section.bpf.c` - 有 Bug 的版本（不指定 section）
- `btf_bug_fixed.bpf.c` - 修复后的版本（显式指定 section）
- `test_btf_bug.sh` - 测试脚本

## 运行测试

```bash
cd /opt/net/temp
./test_btf_bug.sh
```

## 解决方法

使用 `__attribute__((section(".rodata.xxx")))` 显式指定 section 名称：

```c
// 有 Bug
static const __u8 array[65] = { ... };

// 修复后
static const __u8 array[65] __attribute__((section(".rodata.sigmoid"))) = { ... };
```

## 参考

- 此 Bug 在 Clang 15+ 已修复
- Debian 12 的 apt 仓库中 Clang 14 仍是最新版本（截至 2026 年 1 月）

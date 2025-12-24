# NetPredictor V-Max+ 项目概览

## 项目目的
基于内核态边缘智能的网络拥塞预判与主动补偿系统，使用 eBPF 实现纳秒级实时推理。

## 技术栈
- **内核态**: eBPF/TC (C, BPF helpers)
- **用户态**: C++ (libbpf, POSIX threads)
- **构建工具**: Make, Clang/LLVM
- **目标平台**: Debian 12, Linux 5.17+

## 关键文件
- `src/common.h`: 共享数据结构和常量定义
- `src/bpf/core.bpf.c`: eBPF 内核程序（推理、门控、克隆）
- `src/cpp/main.cpp`: 用户态控制程序（训练、探测、配额管理）
- `src/cpp/TinyNN.h`: 神经网络实现

## 编译命令
```bash
make clean && make
```

## 运行命令
```bash
sudo src/cpp/netpredictor eth0
```

## 代码风格
- C/C++ 混合，注释使用中文
- eBPF 代码需要满足验证器要求
- 使用定点数算术（避免内核态浮点）

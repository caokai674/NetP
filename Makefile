# ==============================================================================
# NetPredictor Makefile
# 基于 eBPF 的网络拥塞预测系统 - 构建脚本
#
# 这个Makefile负责编译整个NetPredictor项目，包括:
# 1. 生成vmlinux.h (内核类型定义)
# 2. 编译eBPF内核态程序 (core.bpf.c -> core.bpf.o)
# 3. 编译C++用户态程序 (main.cpp -> netpredictor)
#
# 使用方法:
#   make           # 编译所有组件
#   make run       # 编译并运行 (需要sudo)
#   make clean     # 清理编译产物
#   make help      # 显示帮助信息
# ==============================================================================

# ==============================================================================
# 编译器和工具配置
# 使用 ?= 允许用户通过环境变量覆盖默认值
# ==============================================================================

CLANG ?= clang             # LLVM C编译器
                           # 用于编译eBPF程序
                           # 必须使用Clang，GCC不支持eBPF后端

LLC ?= llc                 # LLVM静态编译器
                           # 可选，用于将LLVM IR转换为目标代码

BPFTOOL ?= /usr/sbin/bpftool  # BPF工具
                              # 用于生成vmlinux.h
                              # 从内核BTF信息提取类型定义

# ==============================================================================
# eBPF编译标志
# 这些标志专门用于编译eBPF字节码
# ==============================================================================

BPF_CFLAGS := -O2 -g -Wall -target bpf -D__TARGET_ARCH_x86
#             │    │  │     │           │
#             │    │  │     │           └─ 定义目标架构为x86
#             │    │  │     │              某些辅助函数需要知道架构
#             │    │  │     │
#             │    │  │     └─ 指定目标为BPF字节码
#             │    │  │        这是Clang的交叉编译选项
#             │    │  │
#             │    │  └─ 开启所有警告
#             │    │     帮助发现潜在问题
#             │    │
#             │    └─ 生成调试信息
#             │       便于使用bpftool调试
#             │
#             └─ 优化级别2
#                eBPF程序必须优化，否则可能超出指令限制

# ==============================================================================
# C++编译器深度优化配置
# 用于编译用户态程序 (针对神经网络矩阵运算优化)
# ==============================================================================

CXX := g++                 # GNU C++编译器
                           # 也可以使用clang++

CXXFLAGS := -O3 -g -Wall -std=c++17 \
            -march=native \
            -flto \
            -ffast-math \
            -fno-plt \
            -m64
# -O3:           开启最高级优化
# -march=native: 自动识别当前CPU指令集 (AVX2, AVX-512等)，对神经网络矩阵运算至关重要
# -flto:         开启链接时优化，允许编译器跨文件进行函数内联
# -ffast-math:   牺牲极小的浮点精确度换取大幅运算加速 (适合AI训练)
# -fno-plt:      减少动态库调用开销
# -m64:          确保64位环境运行

# ==============================================================================
# 链接库
# 用户态程序需要链接的动态库
# ==============================================================================

LDFLAGS := -lbpf -lelf -pthread -flto
#          │     │       │       │
#          │     │       │       └─ 链接时优化 (需与CXXFLAGS -flto配合)
#          │     │       │
#          │     │       └─ POSIX线程库 (Omega: 侧信道探测线程)
#          │     │
#          │     └─ libelf: ELF文件解析库
#          │        libbpf依赖此库读取.o文件
#          │
#          └─ libbpf: BPF用户态库
#             提供加载和管理eBPF程序的API

# ==============================================================================
# 目标文件路径定义
# 集中管理所有输出文件的路径
# ==============================================================================

BPF_OBJ := src/bpf/core.bpf.o    # eBPF目标文件
                                  # 编译后的BPF字节码
                                  # 将被加载到内核中执行

USER_BIN := netpredictor         # 用户态可执行文件
                                  # 控制程序的最终输出（项目根目录）

UPLOAD_BIN := upload              # 上行流量测试工具
                                  # 跨平台 iperf3 客户端封装

VMLINUX := src/bpf/vmlinux.h     # 内核类型定义头文件
                                  # 包含所有内核数据结构
                                  # 如sk_buff, tcp_sock等

# ==============================================================================
# 伪目标声明
# .PHONY告诉make这些不是真实的文件名
# ==============================================================================

.PHONY: all clean vmlinux help run

# ==============================================================================
# 默认目标: all
# 编译整个项目
# ==============================================================================

all: $(VMLINUX) $(BPF_OBJ) $(USER_BIN)
	# 编译完成后打印成功信息
	@echo ""
	@echo "=========================================="
	@echo "  Build completed successfully!"
	@echo "=========================================="
	@echo "Run with: sudo $(USER_BIN) [interface]"
	@echo "Example:  sudo $(USER_BIN) eth0"
	@echo ""

# ==============================================================================
# 目标: vmlinux.h
# 从内核BTF信息生成C头文件
#
# BTF (BPF Type Format) 是内核自描述的类型信息
# bpftool从/sys/kernel/btf/vmlinux读取BTF并生成C头文件
# 这使eBPF程序可以访问内核数据结构
# ==============================================================================

$(VMLINUX):
	# 打印进度信息
	@echo "[GEN] Generating vmlinux.h from kernel BTF..."

	# 从内核BTF生成C头文件
	# btf dump: 导出BTF信息
	# file /sys/kernel/btf/vmlinux: 内核BTF文件路径
	# format c: 输出C语言格式
	$(BPFTOOL) btf dump file /sys/kernel/btf/vmlinux format c > $@
	# $@ 是自动变量，代表当前目标 ($(VMLINUX))

# ==============================================================================
# 目标: core.bpf.o
# 编译eBPF内核态程序
#
# 依赖:
# - core.bpf.c: eBPF源代码
# - common.h: 共享数据结构
# - vmlinux.h: 内核类型定义
# ==============================================================================

$(BPF_OBJ): src/bpf/core.bpf.c src/common.h $(VMLINUX)
	# 打印进度信息
	@echo "[BPF] Compiling eBPF program..."

	# 使用Clang编译eBPF程序
	# -c: 只编译不链接 (eBPF程序不需要链接)
	# $<: 第一个依赖文件 (core.bpf.c)
	# -o $@: 输出到目标文件
	$(CLANG) $(BPF_CFLAGS) -c $< -o $@

	# 验证编译结果
	@echo "[BPF] Verifying eBPF object..."

	# 使用llvm-objdump查看ELF节信息
	# 可以看到.maps节 (BPF Maps) 和tc节 (TC程序)
	@llvm-objdump -h $@ | head -20

# ==============================================================================
# 目标: netpredictor
# 编译用户态C++程序
#
# 依赖:
# - main.cpp: 主程序源码
# - TinyNN.h: 神经网络实现
# - common.h: 共享数据结构
# ==============================================================================

$(USER_BIN): src/cpp/main.cpp src/cpp/TinyNN.h src/common.h
	# 打印进度信息
	@echo "[C++] Compiling user-space program..."

	# 使用g++编译C++程序
	# -o $@: 输出可执行文件
	# $<: 第一个依赖文件 (main.cpp)
	# $(LDFLAGS): 链接libbpf和libelf
	$(CXX) $(CXXFLAGS) -o $@ $< $(LDFLAGS)

# ==============================================================================
# 目标: upload
# 编译上行流量测试工具 (跨平台)
# ==============================================================================

$(UPLOAD_BIN): upload.cpp
	@echo "[C++] Compiling upload tool..."
	$(CXX) -O2 -Wall -std=c++17 -o $@ $<
	@echo "[OK] upload built successfully"

# ==============================================================================
# 目标: clean
# 清理编译产物 (保留vmlinux.h)
# ==============================================================================

clean:
	@echo "[CLEAN] Removing build artifacts..."

	# 删除编译产物
	rm -f $(BPF_OBJ) $(USER_BIN)

	# 提示vmlinux.h和upload被保留
	# 因为生成vmlinux.h比较耗时，upload是独立工具
	@echo "Note: vmlinux.h and upload are preserved. Use 'make cleanall' to remove them."

# ==============================================================================
# 目标: cleanall
# 清理所有生成的文件，包括vmlinux.h
# ==============================================================================

cleanall: clean
	rm -f $(VMLINUX) $(UPLOAD_BIN)

# ==============================================================================
# 目标: vmlinux
# 强制重新生成vmlinux.h
# 当内核更新后需要执行此目标
# ==============================================================================

vmlinux:
	rm -f $(VMLINUX)       # 先删除旧文件
	$(MAKE) $(VMLINUX)     # 再重新生成

# ==============================================================================
# 目标: run
# 编译并运行程序 (需要root权限)
# ==============================================================================

run: all
	@echo "Starting NetPredictor..."

	# 使用sudo运行，因为需要:
	# 1. 加载eBPF程序到内核
	# 2. 附加到网卡TC钩子
	# 3. 访问/sys/kernel/debug/tracing
	sudo $(USER_BIN)

# ==============================================================================
# 目标: help
# 显示帮助信息
# ==============================================================================

help:
	@echo "NetPredictor Build System"
	@echo ""
	@echo "Targets:"
	@echo "  all      - Build everything (default)"
	@echo "  clean    - Remove build artifacts"
	@echo "  cleanall - Remove all generated files including vmlinux.h"
	@echo "  vmlinux  - Regenerate vmlinux.h"
	@echo "  run      - Build and run (requires sudo)"
	@echo "  upload   - Build upload tool (iperf3 wrapper)"
	@echo "  help     - Show this help"
	@echo ""
	@echo "Usage:"
	@echo "  make           # Build the project"
	@echo "  sudo make run  # Build and run"
	@echo "  make upload    # Build upload tool"
	@echo ""

# ==============================================================================
# Makefile 结构总结:
#
# 依赖关系图:
#
#   ┌─────────────┐
#   │   vmlinux.h │ ← bpftool btf dump
#   └──────┬──────┘
#          │
#          ↓
#   ┌─────────────┐     ┌────────────┐
#   │ core.bpf.c  │────→│ core.bpf.o │ ← clang (target bpf)
#   └─────────────┘     └────────────┘
#          │
#   ┌──────┴──────┐
#   │  common.h   │
#   └──────┬──────┘
#          │
#   ┌─────────────┐     ┌─────────────┐
#   │  main.cpp   │────→│ netpredictor│ ← g++ + libbpf
#   │  TinyNN.h   │     └─────────────┘
#   └─────────────┘
#
# 编译流程:
# 1. 生成vmlinux.h (需要内核支持BTF)
# 2. 编译eBPF程序为.o文件
# 3. 编译用户态程序为可执行文件
#
# 运行要求:
# - 需要root权限
# - 内核版本 >= 5.x (支持BTF和CO-RE)
# - 已安装: clang, libbpf-dev, linux-headers
# ==============================================================================

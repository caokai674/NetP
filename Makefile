# 使用方法:
#   make           # 编译所有组件
#   make run       # 编译并运行 (需要sudo)
#   make cleanall  # 同时删除vmlinux.h
#   make upload
#   make clean     # 清理编译产物
#   make help      # 显示帮助信息
# ==============================================================================
CLANG ?= clang             # LLVM C编译器
                           # 用于编译eBPF程序
                           # 必须使用Clang，GCC不支持eBPF后端

LLC ?= llc

BPFTOOL ?= /usr/sbin/bpftool  # BPF工具，用于生成vmlinux.h

BPF_CFLAGS := -O2 -g -Wall -target bpf -D__TARGET_ARCH_x86



CXX := g++

CXXFLAGS := -O3 -g -Wall -std=c++17 \
            -march=native \
            -flto \
            -ffast-math \
            -fno-plt \
            -m64



LDFLAGS := -lbpf -lelf -pthread -flto


BPF_OBJ := src/bpf/core.bpf.o    # eBPF目标文件


USER_BIN := netpredictor         # 用户态可执行文件


UPLOAD_BIN := upload              # 上行流量测试工具


VMLINUX := src/bpf/vmlinux.h     # 内核类型定义头文件


.PHONY: all clean vmlinux help run



all: $(VMLINUX) $(BPF_OBJ) $(USER_BIN)
	# 编译完成后打印成功信息
	@echo ""
	@echo "=========================================="
	@echo "  Build completed successfully!"
	@echo "=========================================="
	@echo "Run with: sudo $(USER_BIN) [interface]"
	@echo "Example:  sudo $(USER_BIN) eth0"
	@echo ""



$(VMLINUX):

	@echo "[GEN] Generating vmlinux.h from kernel BTF..."
	$(BPFTOOL) btf dump file /sys/kernel/btf/vmlinux format c > $@




$(BPF_OBJ): src/bpf/core.bpf.c src/common.h $(VMLINUX)

	@echo "[BPF] Compiling eBPF program..."

	$(CLANG) $(BPF_CFLAGS) -c $< -o $@


	@echo "[BPF] Verifying eBPF object..."

	@llvm-objdump -h $@ | head -20



$(USER_BIN): src/cpp/main.cpp src/cpp/TinyNN.h src/common.h

	@echo "[C++] Compiling user-space program..."

	$(CXX) $(CXXFLAGS) -o $@ $< $(LDFLAGS)



$(UPLOAD_BIN): upload.cpp
	@echo "[C++] Compiling upload tool..."
	$(CXX) -O2 -Wall -std=c++17 -o $@ $<
	@echo "[OK] upload built successfully"



clean:
	@echo "[CLEAN] Removing build artifacts..."

	rm -f $(BPF_OBJ) $(USER_BIN)

	@echo "Note: vmlinux.h and upload are preserved. Use 'make cleanall' to remove them."


cleanall: clean
	rm -f $(VMLINUX) $(UPLOAD_BIN)



vmlinux:
	rm -f $(VMLINUX)       # 先删除旧文件
	$(MAKE) $(VMLINUX)     # 再重新生成

run: all
	@echo "Starting NetPredictor..."

	# 使用sudo运行，因为需要:
	# 1. 加载eBPF程序到内核
	# 2. 附加到网卡TC钩子
	# 3. 访问/sys/kernel/debug/tracing
	sudo $(USER_BIN)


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

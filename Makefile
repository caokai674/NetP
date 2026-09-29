CLANG ?= clang
LLC ?= llc
BPFTOOL ?= /usr/sbin/bpftool

BPF_CFLAGS := -O2 -g -Wall -target bpf -D__TARGET_ARCH_x86

CXX := g++

CXXFLAGS := -O3 -g -Wall -std=c++17 \
            -march=native \
            -flto=auto \
            -ffast-math \
            -fno-plt \
            -m64

LDFLAGS := -lbpf -lelf -pthread -flto=auto

BPF_OBJ := src/bpf/core.bpf.o
USER_BIN := netpredictor
UPLOAD_BIN := upload
VMLINUX := src/bpf/vmlinux.h
USER_HEADERS := src/common.h \
                src/cpp/TinyNN.h \
                src/cpp/Dashboard.h \
                src/cpp/AdaptiveGating.h \
                src/cpp/ConfusionMatrixController.h \
                src/cpp/BpfStats.h \
                src/cpp/ModelPublisher.h

.PHONY: all clean vmlinux help run

all: $(VMLINUX) $(BPF_OBJ) $(USER_BIN)

$(VMLINUX):
	$(BPFTOOL) btf dump file /sys/kernel/btf/vmlinux format c > $@

$(BPF_OBJ): src/bpf/core.bpf.c src/common.h $(VMLINUX)
	$(CLANG) $(BPF_CFLAGS) -c $< -o $@
	@llvm-objdump -h $@ | head -20

$(USER_BIN): src/cpp/main.cpp $(USER_HEADERS)
	$(CXX) $(CXXFLAGS) -o $@ $< $(LDFLAGS)

$(UPLOAD_BIN): upload.cpp
	$(CXX) -O2 -Wall -std=c++17 -o $@ $<

clean:
	rm -f $(BPF_OBJ) $(USER_BIN)
	@echo "Note: vmlinux.h is preserved. Use 'make cleanall' to remove it."

cleanall: clean
	rm -f $(VMLINUX) $(UPLOAD_BIN)

vmlinux:
	rm -f $(VMLINUX)
	$(MAKE) $(VMLINUX)

run: all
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

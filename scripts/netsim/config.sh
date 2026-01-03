#!/bin/bash
# =============================================================================
# 网络模拟器 - 全局配置
# =============================================================================

# 颜色定义
export RED='\033[0;31m'
export GREEN='\033[0;32m'
export YELLOW='\033[1;33m'
export BLUE='\033[0;34m'
export CYAN='\033[0;36m'
export MAGENTA='\033[0;35m'
export WHITE='\033[1;37m'
export NC='\033[0m'
export BOLD='\033[1m'
export DIM='\033[2m'

# 临时文件
export NETSIM_DIR="/tmp/netsim"
export PHASE_FILE="$NETSIM_DIR/phase.txt"
export MODE_FILE="$NETSIM_DIR/mode.txt"
export PROBE_FILE="$NETSIM_DIR/probe.txt"
export RUNNING_FLAG="$NETSIM_DIR/running"
export CURRENT_CONFIG="$NETSIM_DIR/current.txt"

# 默认参数
export DEFAULT_INTERFACE="lo"
export DEFAULT_DURATION=120
export DEFAULT_MODE="congestion"

# 探测目标
get_probe_target() {
    local iface="$1"
    if [ "$iface" = "lo" ]; then
        echo "127.0.0.1"
    else
        echo "114.114.114.114"
    fi
}

# 初始化目录
init_netsim_dir() {
    mkdir -p "$NETSIM_DIR"
    rm -f "$PHASE_FILE" "$MODE_FILE" "$PROBE_FILE" "$CURRENT_CONFIG"
}

# 清理函数
cleanup_netsim() {
    local iface="$1"
    rm -f "$RUNNING_FLAG"
    sleep 0.3
    tc qdisc del dev "$iface" root 2>/dev/null || true
    rm -rf "$NETSIM_DIR"
}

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
sanitize_netsim_id() {
    local raw="${1:-default}"
    printf '%s' "$raw" | tr -c 'A-Za-z0-9._-' '_'
}

set_netsim_run_id() {
    local raw="${1:-default}"
    local safe
    safe="$(sanitize_netsim_id "$raw")"

    export NETSIM_RUN_ID="$raw"
    export NETSIM_DIR="${NETSIM_BASE_DIR:-/tmp}/netsim_${safe}"
    export PHASE_FILE="$NETSIM_DIR/phase.txt"
    export MODE_FILE="$NETSIM_DIR/mode.txt"
    export PROBE_FILE="$NETSIM_DIR/probe.txt"
    export RUNNING_FLAG="$NETSIM_DIR/running"
    export CURRENT_CONFIG="$NETSIM_DIR/current.txt"
}

set_netsim_run_id "${NETSIM_RUN_ID:-default}"

# 默认参数
export DEFAULT_INTERFACE="lo"
export DEFAULT_DURATION=120
export DEFAULT_MODE="congestion"

# lo 接口基础限速（50Mbps = 50000 kbit/s）
# 回环接口带宽无限，需要人为限制才能产生真实的队列拥塞
export LO_BASE_RATE_KBIT=50000

# 获取接口的有效限速（考虑 lo 基础限速）
# 参数：$1 - 接口名, $2 - 目标速率 (kbit/s)
# 返回：有效速率 (kbit/s) = min(目标速率, lo基础限速)
get_effective_rate() {
    local iface="$1"
    local target_rate="$2"
    
    if [ "$iface" = "lo" ]; then
        # lo 接口：取 min(目标速率, 基础限速)
        if [ "$target_rate" -gt "$LO_BASE_RATE_KBIT" ]; then
            echo "$LO_BASE_RATE_KBIT"
        else
            echo "$target_rate"
        fi
    else
        # 物理接口：直接使用目标速率
        echo "$target_rate"
    fi
}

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
    rm -rf "$NETSIM_DIR"
    mkdir -p "$NETSIM_DIR"
}

# 清理函数
cleanup_netsim() {
    local iface="$1"
    rm -f "$RUNNING_FLAG"
    sleep 0.3
    tc qdisc del dev "$iface" root 2>/dev/null || true
    rm -rf "$NETSIM_DIR"
}

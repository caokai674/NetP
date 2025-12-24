#!/bin/bash
# =============================================================================
# NetPredictor 生产环境模拟器
#
# 模拟真实生产环境的网络条件和流量模式：
# - 动态变化的网络质量（延迟、丢包随时间波动）
# - 多种流量类型（HTTP、TCP、UDP、大小包混合）
# - 突发流量和拥塞事件
# - 实时监控和统计
#
# 使用：sudo ./scripts/production_sim.sh [接口] [持续时间(秒)]
# 示例：sudo ./scripts/production_sim.sh wlp6s0 60
# =============================================================================

set -e

# =============================================================================
# 配置
# =============================================================================
INTERFACE="${1:-lo}"
DURATION="${2:-60}"
PROJECT_DIR="$(cd "$(dirname "$0")/.." && pwd)"

# 颜色
RED='\033[0;31m'
GREEN='\033[0;32m'
YELLOW='\033[1;33m'
BLUE='\033[0;34m'
CYAN='\033[0;36m'
MAGENTA='\033[0;35m'
NC='\033[0m'
BOLD='\033[1m'

# 流量目标
if [ "$INTERFACE" = "lo" ]; then
    TARGET_IP="127.0.0.1"
    TARGET_HOST="localhost"
else
    TARGET_IP="8.8.8.8"
    TARGET_HOST="www.baidu.com"
fi

# 临时文件
STATS_FILE="/tmp/netpredictor_stats.txt"
LOG_FILE="/tmp/netpredictor_production.log"

# =============================================================================
# 网络条件配置（模拟一天中的网络变化）
# =============================================================================
declare -a NETWORK_PROFILES=(
    # "延迟 抖动 丢包率 描述"
    "10 5 0 凌晨-网络空闲"
    "30 10 1 早高峰-轻度拥塞"
    "80 30 3 午高峰-中度拥塞"
    "150 50 5 晚高峰-重度拥塞"
    "50 40 2 突发事件-网络抖动"
    "20 5 0 恢复-网络正常"
)

# =============================================================================
# 辅助函数
# =============================================================================

log() {
    echo "[$(date '+%H:%M:%S')] $1" >> "$LOG_FILE"
}

print_banner() {
    clear
    echo -e "${CYAN}"
    echo "╔══════════════════════════════════════════════════════════════════╗"
    echo "║          NetPredictor 生产环境模拟器                             ║"
    echo "║          Production Environment Simulator                        ║"
    echo "╠══════════════════════════════════════════════════════════════════╣"
    echo "║  接口: $INTERFACE                                                "
    echo "║  持续: ${DURATION}秒                                              "
    echo "║  目标: $TARGET_IP                                                "
    echo "╚══════════════════════════════════════════════════════════════════╝"
    echo -e "${NC}"
}

# 获取统计数据
get_stats() {
    local stats_id
    stats_id=$(bpftool map list 2>/dev/null | grep "name stats_map" | awk '{print $1}' | tr -d ':')

    if [ -n "$stats_id" ]; then
        local dump
        dump=$(bpftool map dump id "$stats_id" 2>/dev/null)

        STAT_PACKETS=$(echo "$dump" | grep -A1 '"key": 0' | grep "value" | awk -F': ' '{print $2}' | tr -d ',')
        STAT_PREDICTED=$(echo "$dump" | grep -A1 '"key": 1' | grep "value" | awk -F': ' '{print $2}' | tr -d ',')
        STAT_QOS=$(echo "$dump" | grep -A1 '"key": 2' | grep "value" | awk -F': ' '{print $2}' | tr -d ',')
        STAT_HIGHRISK=$(echo "$dump" | grep -A1 '"key": 3' | grep "value" | awk -F': ' '{print $2}' | tr -d ',')
    fi
}

# 显示实时仪表盘
show_dashboard() {
    local elapsed=$1
    local network_desc=$2
    local remaining=$((DURATION - elapsed))

    get_stats

    # 计算覆盖率
    local coverage=0
    if [ "${STAT_PACKETS:-0}" -gt 0 ]; then
        coverage=$(echo "scale=1; ${STAT_PREDICTED:-0} * 100 / ${STAT_PACKETS}" | bc)
    fi

    # 计算高风险率
    local risk_rate=0
    if [ "${STAT_PREDICTED:-0}" -gt 0 ]; then
        risk_rate=$(echo "scale=1; ${STAT_HIGHRISK:-0} * 100 / ${STAT_PREDICTED}" | bc)
    fi

    # 移动光标到固定位置
    tput cup 10 0

    echo -e "${BOLD}━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━${NC}"
    echo -e "${BOLD}  实时监控面板${NC}                              剩余: ${remaining}s"
    echo -e "${BOLD}━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━${NC}"
    echo ""
    echo -e "  ${BLUE}网络状态:${NC}  $network_desc"
    echo ""
    echo -e "  ┌─────────────────────┬─────────────────────┐"
    echo -e "  │ ${GREEN}处理包数${NC}           │ ${STAT_PACKETS:-0}                    "
    echo -e "  │ ${GREEN}AI预测次数${NC}         │ ${STAT_PREDICTED:-0}                  "
    echo -e "  │ ${YELLOW}高风险检测${NC}         │ ${STAT_HIGHRISK:-0}                   "
    echo -e "  │ ${MAGENTA}QoS提权次数${NC}        │ ${STAT_QOS:-0}                        "
    echo -e "  ├─────────────────────┼─────────────────────┤"
    echo -e "  │ ${CYAN}预测覆盖率${NC}         │ ${coverage}%                    "
    echo -e "  │ ${RED}高风险率${NC}           │ ${risk_rate}%                    "
    echo -e "  └─────────────────────┴─────────────────────┘"
    echo ""
}

# 设置网络条件
set_network_condition() {
    local delay=$1
    local jitter=$2
    local loss=$3

    # 先删除旧的 netem
    tc qdisc del dev "$INTERFACE" root 2>/dev/null || true

    # 添加新的网络条件
    if [ "$delay" -gt 0 ] || [ "$loss" != "0" ]; then
        tc qdisc add dev "$INTERFACE" root netem delay ${delay}ms ${jitter}ms loss ${loss}%
    fi

    log "Network: delay=${delay}ms jitter=${jitter}ms loss=${loss}%"
}

# 生成 HTTP 流量
generate_http_traffic() {
    while [ -f /tmp/traffic_running ]; do
        curl -s --max-time 2 "http://${TARGET_HOST}/" > /dev/null 2>&1 || true
        sleep 0.5
    done
}

# 生成 ping 流量
generate_ping_traffic() {
    while [ -f /tmp/traffic_running ]; do
        ping -c 1 -W 1 "$TARGET_IP" > /dev/null 2>&1 || true
        sleep 0.2
    done
}

# 生成 TCP 流量（大包）
generate_tcp_large() {
    if [ "$INTERFACE" = "lo" ]; then
        # 本地：使用 nc 发送大数据
        while [ -f /tmp/traffic_running ]; do
            (timeout 1 nc -l 23456 > /dev/null 2>&1 &)
            sleep 0.1
            dd if=/dev/zero bs=8192 count=1 2>/dev/null | nc -w 1 127.0.0.1 23456 2>/dev/null || true
            sleep 1
        done
    else
        # 外网：下载小文件
        while [ -f /tmp/traffic_running ]; do
            curl -s --max-time 3 -o /dev/null "http://www.baidu.com/img/bd_logo1.png" 2>/dev/null || true
            sleep 2
        done
    fi
}

# 生成突发流量
generate_burst_traffic() {
    while [ -f /tmp/traffic_running ]; do
        # 等待随机时间
        sleep $((RANDOM % 10 + 5))

        if [ -f /tmp/traffic_running ]; then
            log "Burst traffic started"
            # 突发：快速发送多个请求
            for i in {1..20}; do
                ping -c 1 -W 1 "$TARGET_IP" > /dev/null 2>&1 &
            done
            wait
            log "Burst traffic ended"
        fi
    done
}

# 启动所有流量生成器
start_traffic_generators() {
    touch /tmp/traffic_running

    generate_http_traffic &
    PIDS[0]=$!

    generate_ping_traffic &
    PIDS[1]=$!

    generate_tcp_large &
    PIDS[2]=$!

    generate_burst_traffic &
    PIDS[3]=$!

    log "Traffic generators started: ${PIDS[*]}"
}

# 停止所有流量生成器
stop_traffic_generators() {
    rm -f /tmp/traffic_running
    sleep 1

    for pid in "${PIDS[@]}"; do
        kill "$pid" 2>/dev/null || true
    done

    # 清理残留进程
    pkill -f "ping.*$TARGET_IP" 2>/dev/null || true
    pkill -f "curl.*$TARGET_HOST" 2>/dev/null || true
    pkill -f "nc.*127.0.0.1" 2>/dev/null || true

    log "Traffic generators stopped"
}

# 清理函数
cleanup() {
    echo ""
    echo -e "${YELLOW}正在清理...${NC}"

    stop_traffic_generators

    # 停止 NetPredictor
    if [ -n "$NETPRED_PID" ]; then
        kill "$NETPRED_PID" 2>/dev/null || true
        wait "$NETPRED_PID" 2>/dev/null || true
    fi

    # 清理网络配置
    tc qdisc del dev "$INTERFACE" root 2>/dev/null || true
    tc qdisc del dev "$INTERFACE" clsact 2>/dev/null || true

    # 显示最终统计
    echo ""
    echo -e "${BOLD}━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━${NC}"
    echo -e "${BOLD}  最终统计报告${NC}"
    echo -e "${BOLD}━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━${NC}"
    echo ""
    echo "  处理包数:      ${STAT_PACKETS:-0}"
    echo "  AI预测次数:    ${STAT_PREDICTED:-0}"
    echo "  高风险检测:    ${STAT_HIGHRISK:-0}"
    echo "  QoS提权次数:   ${STAT_QOS:-0}"
    echo ""

    if [ "${STAT_PACKETS:-0}" -gt 0 ]; then
        local coverage=$(echo "scale=2; ${STAT_PREDICTED:-0} * 100 / ${STAT_PACKETS}" | bc)
        echo "  预测覆盖率:    ${coverage}%"
    fi

    if [ "${STAT_PREDICTED:-0}" -gt 0 ]; then
        local risk_rate=$(echo "scale=2; ${STAT_HIGHRISK:-0} * 100 / ${STAT_PREDICTED}" | bc)
        echo "  高风险率:      ${risk_rate}%"
    fi

    echo ""
    echo -e "${GREEN}日志文件: $LOG_FILE${NC}"
    echo ""
}

# 主函数
main() {
    # 检查 root
    if [ "$EUID" -ne 0 ]; then
        echo -e "${RED}请使用 sudo 运行${NC}"
        exit 1
    fi

    # 检查依赖
    if ! command -v bc &> /dev/null; then
        echo -e "${RED}需要安装 bc: apt install bc${NC}"
        exit 1
    fi

    # 初始化日志
    echo "=== NetPredictor Production Simulation ===" > "$LOG_FILE"
    echo "Started at $(date)" >> "$LOG_FILE"

    # 注册清理函数
    trap cleanup EXIT INT TERM

    # 显示横幅
    print_banner

    echo -e "${YELLOW}正在初始化...${NC}"

    # 清理旧配置
    tc qdisc del dev "$INTERFACE" root 2>/dev/null || true
    tc qdisc del dev "$INTERFACE" clsact 2>/dev/null || true

    # 启动 NetPredictor 用户态程序（在线学习）
    echo -e "${BLUE}启动 NetPredictor 用户态程序...${NC}"
    "$PROJECT_DIR/src/cpp/netpredictor" "$INTERFACE" >> "$LOG_FILE" 2>&1 &
    NETPRED_PID=$!
    sleep 2

    # 检查是否启动成功
    if ! kill -0 "$NETPRED_PID" 2>/dev/null; then
        echo -e "${RED}NetPredictor 启动失败！${NC}"
        echo -e "${YELLOW}尝试仅使用 eBPF 模式...${NC}"

        # 手动挂载 eBPF
        tc qdisc add dev "$INTERFACE" clsact
        tc filter add dev "$INTERFACE" egress bpf da obj "$PROJECT_DIR/src/bpf/core.bpf.o" sec tc
        NETPRED_PID=""
    fi

    # 启动流量生成器
    echo -e "${BLUE}启动流量生成器...${NC}"
    start_traffic_generators

    sleep 1

    # 主循环
    local start_time=$(date +%s)
    local profile_index=0
    local profile_duration=$((DURATION / ${#NETWORK_PROFILES[@]}))
    [ "$profile_duration" -lt 5 ] && profile_duration=5

    local next_profile_change=$profile_duration

    echo -e "${GREEN}开始模拟！按 Ctrl+C 停止${NC}"
    sleep 1

    while true; do
        local current_time=$(date +%s)
        local elapsed=$((current_time - start_time))

        # 检查是否完成
        if [ "$elapsed" -ge "$DURATION" ]; then
            break
        fi

        # 检查是否需要切换网络配置
        if [ "$elapsed" -ge "$next_profile_change" ]; then
            profile_index=$(( (profile_index + 1) % ${#NETWORK_PROFILES[@]} ))
            next_profile_change=$((elapsed + profile_duration))

            # 解析配置
            IFS=' ' read -r delay jitter loss desc <<< "${NETWORK_PROFILES[$profile_index]}"

            log "Switching to profile: $desc"
            set_network_condition "$delay" "$jitter" "$loss"
        fi

        # 获取当前配置描述
        IFS=' ' read -r _ _ _ current_desc <<< "${NETWORK_PROFILES[$profile_index]}"

        # 显示仪表盘
        show_dashboard "$elapsed" "$current_desc"

        sleep 1
    done
}

# 运行
main "$@"

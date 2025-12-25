#!/bin/bash
# =============================================================================
# NetPredictor 真实拥塞动力学演示脚本 v3.0
#
# 核心原理：真实网络拥塞不是随机的，而是有"前兆"的！
#   1. 队列积压期：RTT 从基准值逐渐升高（可预测窗口）
#   2. 丢包高峰期：队列溢出，集中丢包
#   3. 恢复期：RTT 逐渐恢复正常
#
# v3.0 更新：
#   - 修正 eBPF 统计 key 值（与 core.bpf.c 完全对齐）
#   - 增强流量生成（iperf3 持续 TCP 流 + 高并发 ping）
#   - 移除不安全的 eval，改用数组索引
#   - 提高流量强度到 100+ pps
#   - 添加 jq 解析支持（带 fallback）
#
# 使用：sudo ./scripts/realistic_congestion_demo.sh [接口] [持续时间] [模式]
# 示例：
#   sudo ./scripts/realistic_congestion_demo.sh eth0 120        # 全部模式
#   sudo ./scripts/realistic_congestion_demo.sh eth0 60 gradual # 仅渐进式
#
# 模式选项: gradual, oscillation, route_change, burst, all (默认)
# =============================================================================

set -e

# =============================================================================
# 配置
# =============================================================================
INTERFACE="${1:-lo}"
DURATION="${2:-120}"
MODE="${3:-all}"
PROJECT_DIR="$(cd "$(dirname "$0")/.." && pwd)"

# 基础网络参数（模拟 150ms 跨国链路）
BASE_DELAY_MS=150
BASE_JITTER_MS=5

# 颜色定义
RED='\033[0;31m'
GREEN='\033[0;32m'
YELLOW='\033[1;33m'
BLUE='\033[0;34m'
CYAN='\033[0;36m'
MAGENTA='\033[0;35m'
WHITE='\033[1;37m'
NC='\033[0m'
BOLD='\033[1m'
DIM='\033[2m'

# 流量目标
if [ "$INTERFACE" = "lo" ]; then
    TARGET_IP="127.0.0.1"
    TARGET_HOST="localhost"
    IPERF_PORT=15201
else
    TARGET_IP="8.8.8.8"
    TARGET_HOST="www.baidu.com"
    IPERF_PORT=15201
fi

# 状态文件
LOG_FILE="/tmp/netpredictor_realistic.log"
PHASE_FILE="/tmp/current_phase.txt"
MODE_FILE="/tmp/current_mode.txt"

# 统计变量
declare -A MODE_STATS
TOTAL_PACKETS_START=0
TOTAL_PREDICTED_START=0
TOTAL_QOS_START=0
TOTAL_HIGHRISK_START=0
TOTAL_FASTPATH_START=0
TOTAL_GATING_FAST_START=0
TOTAL_GATING_SLOW_START=0

# =============================================================================
# eBPF 统计 Key 定义 (与 core.bpf.c 完全对齐)
# =============================================================================
readonly STAT_PACKETS=0
readonly STAT_TCP_FLOWS=1
readonly STAT_UDP_FLOWS=2
readonly STAT_PREDICTED=3
readonly STAT_HIGH_RISK=4
readonly STAT_QOS_APPLIED=5
readonly STAT_REAL_LOSS=6
readonly STAT_CLONE_SENT=7
readonly STAT_CLONE_BLOCKED=8
readonly STAT_FAST_PATH_SKIP=9
readonly STAT_SMALL_PKT_SKIP=10
readonly STAT_FULL_PATH_COUNT=11
readonly STAT_GATING_FAST_PATH=20
readonly STAT_GATING_SLOW_PATH=21

# =============================================================================
# 模式 A: 渐进式拥塞（经典场景 - AI 应提前预测）
# 特点：RTT 缓慢上升 → 丢包 → 恢复
# 相空间轨迹：向外发散的螺旋线
# 格式：delay_add:jitter:loss:desc
# =============================================================================
GRADUAL_PHASES=(
    "0:5:0:正常基线"
    "15:8:0:轻微积压"
    "35:12:1:开始积压"
    "60:20:3:中度积压"
    "100:35:6:严重积压"
    "150:50:12:临界状态"
    "200:70:20:即将溢出"
    "250:90:30:丢包高峰!"
    "180:60:18:开始恢复"
    "100:40:10:继续恢复"
    "50:20:4:接近正常"
    "0:5:0:完全恢复"
)
GRADUAL_TOTAL=${#GRADUAL_PHASES[@]}
GRADUAL_CYCLE_SEC=24  # 每 phase 2 秒

# =============================================================================
# 模式 B: 周期性震荡（AI 应识别为安全，不干预）
# 特点：RTT 在固定范围内周期波动，但不恶化
# 相空间轨迹：闭合圆环
# =============================================================================
OSCILLATION_PHASES=(
    "0:10:0:震荡谷底"
    "30:15:1:震荡上升"
    "50:20:2:震荡峰值"
    "30:15:1:震荡下降"
    "0:10:0:震荡谷底"
    "30:15:1:震荡上升"
    "50:20:2:震荡峰值"
    "30:15:1:震荡下降"
)
OSCILLATION_TOTAL=${#OSCILLATION_PHASES[@]}
OSCILLATION_CYCLE_SEC=16

# =============================================================================
# 模式 C: 路由切换（高偏差 + 零加速度）
# 特点：RTT 突然跳变到新基准，但保持稳定
# AI 应识别为路径改变，保持带宽
# =============================================================================
ROUTE_CHANGE_PHASES=(
    "0:5:0:原路由稳定"
    "0:5:0:原路由稳定"
    "80:8:1:路由切换!"
    "80:8:0:新路由稳定"
    "80:8:0:新路由稳定"
    "80:8:0:新路由稳定"
    "0:10:1:路由恢复!"
    "0:5:0:原路由稳定"
)
ROUTE_CHANGE_TOTAL=${#ROUTE_CHANGE_PHASES[@]}
ROUTE_CHANGE_CYCLE_SEC=16

# =============================================================================
# 模式 D: 突发拥塞（快速恶化 - 测试响应速度）
# 特点：几乎无预警的快速拥塞
# =============================================================================
BURST_PHASES=(
    "0:5:0:正常"
    "0:5:0:正常"
    "50:30:5:突发开始!"
    "150:80:25:突发高峰!"
    "80:40:10:快速恢复"
    "0:5:0:恢复正常"
)
BURST_TOTAL=${#BURST_PHASES[@]}
BURST_CYCLE_SEC=12

# =============================================================================
# 辅助函数
# =============================================================================

log() {
    echo "[$(date '+%H:%M:%S.%3N')] $1" >> "$LOG_FILE"
}

# 解析 phase 配置 (安全方式，无 eval)
# 输入: "delay_add:jitter:loss:desc"
# 输出: 设置全局变量 PHASE_DELAY, PHASE_JITTER, PHASE_LOSS, PHASE_DESC
parse_phase() {
    local phase_str="$1"
    IFS=':' read -r PHASE_DELAY PHASE_JITTER PHASE_LOSS PHASE_DESC <<< "$phase_str"
}

# 获取 eBPF 统计数据 (使用 jq 或 fallback)
get_ebpf_stats() {
    local stats_id
    stats_id=$(bpftool map list 2>/dev/null | grep -E "name stats_map|name stat_map" | head -1 | awk '{print $1}' | tr -d ':')

    if [ -z "$stats_id" ]; then
        # 无 eBPF map
        STAT_VAL_PACKETS=0
        STAT_VAL_PREDICTED=0
        STAT_VAL_QOS=0
        STAT_VAL_HIGHRISK=0
        STAT_VAL_FASTPATH=0
        STAT_VAL_GATING_FAST=0
        STAT_VAL_GATING_SLOW=0
        STAT_VAL_TCP_FLOWS=0
        STAT_VAL_UDP_FLOWS=0
        return 1
    fi

    local dump
    dump=$(bpftool map dump id "$stats_id" 2>/dev/null)

    # 尝试使用 jq（更健壮）
    if command -v jq &>/dev/null; then
        # jq 解析 JSON 数组
        STAT_VAL_PACKETS=$(echo "$dump" | jq -r ".[] | select(.key == $STAT_PACKETS) | .value" 2>/dev/null | head -1)
        STAT_VAL_PREDICTED=$(echo "$dump" | jq -r ".[] | select(.key == $STAT_PREDICTED) | .value" 2>/dev/null | head -1)
        STAT_VAL_QOS=$(echo "$dump" | jq -r ".[] | select(.key == $STAT_QOS_APPLIED) | .value" 2>/dev/null | head -1)
        STAT_VAL_HIGHRISK=$(echo "$dump" | jq -r ".[] | select(.key == $STAT_HIGH_RISK) | .value" 2>/dev/null | head -1)
        STAT_VAL_FASTPATH=$(echo "$dump" | jq -r ".[] | select(.key == $STAT_FAST_PATH_SKIP) | .value" 2>/dev/null | head -1)
        STAT_VAL_GATING_FAST=$(echo "$dump" | jq -r ".[] | select(.key == $STAT_GATING_FAST_PATH) | .value" 2>/dev/null | head -1)
        STAT_VAL_GATING_SLOW=$(echo "$dump" | jq -r ".[] | select(.key == $STAT_GATING_SLOW_PATH) | .value" 2>/dev/null | head -1)
        STAT_VAL_TCP_FLOWS=$(echo "$dump" | jq -r ".[] | select(.key == $STAT_TCP_FLOWS) | .value" 2>/dev/null | head -1)
        STAT_VAL_UDP_FLOWS=$(echo "$dump" | jq -r ".[] | select(.key == $STAT_UDP_FLOWS) | .value" 2>/dev/null | head -1)
    else
        # Fallback: grep/awk 解析
        get_stat_value() {
            local key=$1
            echo "$dump" | grep -A1 "\"key\": $key" | grep "value" | awk -F': ' '{print $2}' | tr -d ',' | head -1
        }
        STAT_VAL_PACKETS=$(get_stat_value $STAT_PACKETS)
        STAT_VAL_PREDICTED=$(get_stat_value $STAT_PREDICTED)
        STAT_VAL_QOS=$(get_stat_value $STAT_QOS_APPLIED)
        STAT_VAL_HIGHRISK=$(get_stat_value $STAT_HIGH_RISK)
        STAT_VAL_FASTPATH=$(get_stat_value $STAT_FAST_PATH_SKIP)
        STAT_VAL_GATING_FAST=$(get_stat_value $STAT_GATING_FAST_PATH)
        STAT_VAL_GATING_SLOW=$(get_stat_value $STAT_GATING_SLOW_PATH)
        STAT_VAL_TCP_FLOWS=$(get_stat_value $STAT_TCP_FLOWS)
        STAT_VAL_UDP_FLOWS=$(get_stat_value $STAT_UDP_FLOWS)
    fi

    # 设置默认值
    STAT_VAL_PACKETS=${STAT_VAL_PACKETS:-0}
    STAT_VAL_PREDICTED=${STAT_VAL_PREDICTED:-0}
    STAT_VAL_QOS=${STAT_VAL_QOS:-0}
    STAT_VAL_HIGHRISK=${STAT_VAL_HIGHRISK:-0}
    STAT_VAL_FASTPATH=${STAT_VAL_FASTPATH:-0}
    STAT_VAL_GATING_FAST=${STAT_VAL_GATING_FAST:-0}
    STAT_VAL_GATING_SLOW=${STAT_VAL_GATING_SLOW:-0}
    STAT_VAL_TCP_FLOWS=${STAT_VAL_TCP_FLOWS:-0}
    STAT_VAL_UDP_FLOWS=${STAT_VAL_UDP_FLOWS:-0}
    return 0
}

# 保存统计快照（用于计算增量）
save_stats_snapshot() {
    get_ebpf_stats
    TOTAL_PACKETS_START=$STAT_VAL_PACKETS
    TOTAL_PREDICTED_START=$STAT_VAL_PREDICTED
    TOTAL_QOS_START=$STAT_VAL_QOS
    TOTAL_HIGHRISK_START=$STAT_VAL_HIGHRISK
    TOTAL_FASTPATH_START=$STAT_VAL_FASTPATH
    TOTAL_GATING_FAST_START=$STAT_VAL_GATING_FAST
    TOTAL_GATING_SLOW_START=$STAT_VAL_GATING_SLOW
}

# 设置网络条件
set_network() {
    local delay_add=$1
    local jitter=$2
    local loss=$3
    local correlation=25  # 丢包相关性（连续丢包概率）

    local total_delay=$((BASE_DELAY_MS + delay_add))

    # 先删除旧配置
    tc qdisc del dev "$INTERFACE" root 2>/dev/null || true

    # 添加新配置
    if [ "$loss" -gt 0 ]; then
        tc qdisc add dev "$INTERFACE" root netem \
            delay ${total_delay}ms ${jitter}ms distribution normal \
            loss ${loss}% ${correlation}% \
            reorder 1% 25% 2>/dev/null || \
        tc qdisc add dev "$INTERFACE" root netem \
            delay ${total_delay}ms ${jitter}ms \
            loss ${loss}%
    else
        tc qdisc add dev "$INTERFACE" root netem \
            delay ${total_delay}ms ${jitter}ms distribution normal 2>/dev/null || \
        tc qdisc add dev "$INTERFACE" root netem \
            delay ${total_delay}ms ${jitter}ms
    fi

    log "Network: delay=${total_delay}ms jitter=${jitter}ms loss=${loss}%"
}

# 绘制水平条形图
draw_bar() {
    local value=$1
    local max=$2
    local width=${3:-20}
    local color=${4:-$GREEN}

    local filled=0
    if [ "$max" -gt 0 ]; then
        filled=$((value * width / max))
    fi
    [ $filled -gt $width ] && filled=$width
    [ $filled -lt 0 ] && filled=0

    local bar=""
    for ((i=0; i<filled; i++)); do
        bar+="█"
    done
    for ((i=filled; i<width; i++)); do
        bar+="░"
    done

    echo -e "${color}${bar}${NC}"
}

# 获取模式描述
get_mode_description() {
    case "$1" in
        gradual)     echo "渐进式拥塞 - AI 应提前预测" ;;
        oscillation) echo "周期性震荡 - AI 应识别为安全" ;;
        route_change) echo "路由切换 - 高偏差+零加速度" ;;
        burst)       echo "突发拥塞 - 测试响应速度" ;;
        *)           echo "未知模式" ;;
    esac
}

# 获取模式预期行为
get_mode_expectation() {
    case "$1" in
        gradual)     echo -e "${YELLOW}▶ 预期: Phase 3-7 期间 AI 应检测到 velocity>0，提前启动 QoS${NC}" ;;
        oscillation) echo -e "${GREEN}▶ 预期: 相空间轨迹闭合，AI 应保持低干预率${NC}" ;;
        route_change) echo -e "${CYAN}▶ 预期: 切换时刻高偏差但零加速度，AI 不应恐慌${NC}" ;;
        burst)       echo -e "${RED}▶ 预期: 快速响应，但预测窗口很短${NC}" ;;
        *)           echo "" ;;
    esac
}

# 获取当前 phase 配置
get_current_phase_config() {
    local mode=$1
    local phase=$2  # 1-based

    local idx=$((phase - 1))  # 转为 0-based

    case "$mode" in
        gradual)      echo "${GRADUAL_PHASES[$idx]}" ;;
        oscillation)  echo "${OSCILLATION_PHASES[$idx]}" ;;
        route_change) echo "${ROUTE_CHANGE_PHASES[$idx]}" ;;
        burst)        echo "${BURST_PHASES[$idx]}" ;;
    esac
}

# 获取模式总 phase 数
get_mode_total_phases() {
    case "$1" in
        gradual)      echo $GRADUAL_TOTAL ;;
        oscillation)  echo $OSCILLATION_TOTAL ;;
        route_change) echo $ROUTE_CHANGE_TOTAL ;;
        burst)        echo $BURST_TOTAL ;;
    esac
}

# 获取模式周期时长
get_mode_cycle_sec() {
    case "$1" in
        gradual)      echo $GRADUAL_CYCLE_SEC ;;
        oscillation)  echo $OSCILLATION_CYCLE_SEC ;;
        route_change) echo $ROUTE_CHANGE_CYCLE_SEC ;;
        burst)        echo $BURST_CYCLE_SEC ;;
    esac
}

# 显示主界面
show_dashboard() {
    local current_mode=$1
    local current_phase=$2
    local total_phases=$3
    local elapsed=$4
    local remaining=$((DURATION - elapsed))

    # 获取统计
    get_ebpf_stats

    # 计算增量
    local delta_packets=$((STAT_VAL_PACKETS - TOTAL_PACKETS_START))
    local delta_predicted=$((STAT_VAL_PREDICTED - TOTAL_PREDICTED_START))
    local delta_qos=$((STAT_VAL_QOS - TOTAL_QOS_START))
    local delta_highrisk=$((STAT_VAL_HIGHRISK - TOTAL_HIGHRISK_START))
    local delta_gating_fast=$((STAT_VAL_GATING_FAST - TOTAL_GATING_FAST_START))
    local delta_gating_slow=$((STAT_VAL_GATING_SLOW - TOTAL_GATING_SLOW_START))

    # 计算比率
    local predict_rate=0
    local qos_rate=0
    local gating_rate=0
    if [ "$delta_packets" -gt 0 ]; then
        predict_rate=$((delta_predicted * 100 / delta_packets))
    fi
    if [ "$delta_predicted" -gt 0 ]; then
        qos_rate=$((delta_qos * 100 / delta_predicted))
    fi
    local gating_total=$((delta_gating_fast + delta_gating_slow))
    if [ "$gating_total" -gt 0 ]; then
        gating_rate=$((delta_gating_fast * 100 / gating_total))
    fi

    # 清屏并定位
    tput cup 0 0

    # 标题
    echo -e "${CYAN}╔════════════════════════════════════════════════════════════════════════════╗${NC}"
    echo -e "${CYAN}║${NC}  ${BOLD}NetPredictor 真实拥塞动力学演示 v3.0${NC}                                     ${CYAN}║${NC}"
    echo -e "${CYAN}╠════════════════════════════════════════════════════════════════════════════╣${NC}"
    printf "${CYAN}║${NC}  接口: ${GREEN}%-8s${NC}  基准延迟: ${GREEN}%dms${NC}  剩余: ${YELLOW}%3ds${NC}                          ${CYAN}║${NC}\n" "$INTERFACE" "$BASE_DELAY_MS" "$remaining"
    echo -e "${CYAN}╚════════════════════════════════════════════════════════════════════════════╝${NC}"
    echo ""

    # 当前模式
    local mode_desc=$(get_mode_description "$current_mode")
    echo -e "${BOLD}当前模式:${NC} ${MAGENTA}$mode_desc${NC}"
    echo ""

    # 获取当前 phase 配置
    local config=$(get_current_phase_config "$current_mode" "$current_phase")
    parse_phase "$config"
    local total_delay=$((BASE_DELAY_MS + PHASE_DELAY))

    # Phase 进度条
    echo -e "${BOLD}拥塞周期进度:${NC}"
    local bar=""
    for ((i=1; i<=total_phases; i++)); do
        if [ $i -lt $current_phase ]; then
            bar+="${DIM}──${NC}"
        elif [ $i -eq $current_phase ]; then
            # 根据当前 phase 的丢包率决定颜色
            if [ "${PHASE_LOSS:-0}" -eq 0 ]; then
                bar+="${GREEN}▓▓${NC}"
            elif [ "${PHASE_LOSS:-0}" -lt 5 ]; then
                bar+="${YELLOW}▓▓${NC}"
            elif [ "${PHASE_LOSS:-0}" -lt 15 ]; then
                bar+="${RED}▓▓${NC}"
            else
                bar+="${RED}${BOLD}▓▓${NC}"
            fi
        else
            bar+="░░"
        fi
    done
    echo -e "  $bar  [${current_phase}/${total_phases}]"
    echo ""

    # 网络状态表格
    echo -e "${BOLD}网络状态:${NC} ${WHITE}$PHASE_DESC${NC}"
    echo -e "  ┌──────────────┬────────────┬──────────────────────┐"
    printf "  │ %-12s │ %7dms  │ " "总延迟" "$total_delay"
    draw_bar $total_delay 400 20
    echo "│"
    printf "  │ %-12s │ %7dms  │ " "延迟增量" "$PHASE_DELAY"
    draw_bar $PHASE_DELAY 250 20 "$YELLOW"
    echo "│"
    printf "  │ %-12s │ %7dms  │ " "抖动" "$PHASE_JITTER"
    draw_bar $PHASE_JITTER 100 20 "$CYAN"
    echo "│"
    printf "  │ %-12s │ %6d%%   │ " "丢包率" "$PHASE_LOSS"
    draw_bar $PHASE_LOSS 30 20 "$RED"
    echo "│"
    echo -e "  └──────────────┴────────────┴──────────────────────┘"
    echo ""

    # eBPF 统计面板
    echo -e "${BOLD}eBPF 实时统计 (本轮增量):${NC}"
    echo -e "  ┌──────────────────────┬────────────┬────────────┐"
    printf "  │ %-20s │ %10s │ %10s │\n" "指标" "数值" "比率"
    echo -e "  ├──────────────────────┼────────────┼────────────┤"
    printf "  │ ${GREEN}%-20s${NC} │ %10d │ %9s%% │\n" "处理包数" "$delta_packets" "-"
    printf "  │ ${BLUE}%-20s${NC} │ %10d │ %9d%% │\n" "AI 推理次数" "$delta_predicted" "$predict_rate"
    printf "  │ ${YELLOW}%-20s${NC} │ %10d │ %9d%% │\n" "QoS 提权" "$delta_qos" "$qos_rate"
    printf "  │ ${RED}%-20s${NC} │ %10d │ %9s  │\n" "高风险检测" "$delta_highrisk" "-"
    echo -e "  ├──────────────────────┼────────────┼────────────┤"
    printf "  │ ${CYAN}%-20s${NC} │ %10d │ %9d%% │\n" "门控快速路径" "$delta_gating_fast" "$gating_rate"
    printf "  │ ${MAGENTA}%-20s${NC} │ %10d │ %9s  │\n" "门控慢速路径" "$delta_gating_slow" "-"
    echo -e "  └──────────────────────┴────────────┴────────────┘"
    echo ""

    # 流信息
    printf "  ${DIM}活跃流: TCP=%d UDP=%d${NC}\n" "$STAT_VAL_TCP_FLOWS" "$STAT_VAL_UDP_FLOWS"
    echo ""

    # 预期行为提示
    get_mode_expectation "$current_mode"
    echo ""
}

# =============================================================================
# 流量生成器 (增强版)
# =============================================================================

# 生成高并发 ICMP 流量 (100+ pps)
generate_ping_flood() {
    log "Starting high-rate ping traffic"

    while [ -f /tmp/demo_running ]; do
        # 并发 5 个 ping，每个间隔 0.05s = 总计 100 pps
        for i in {1..5}; do
            ping -c 1 -W 1 "$TARGET_IP" > /dev/null 2>&1 &
        done
        sleep 0.05
    done

    log "Ping traffic stopped"
}

# 生成持续 TCP 流量 (iperf3 或 fallback)
generate_tcp_stream() {
    log "Starting TCP stream traffic"

    if [ "$INTERFACE" = "lo" ]; then
        # 本地：使用 iperf3 或 nc
        if command -v iperf3 &>/dev/null; then
            # 启动 iperf3 服务器
            iperf3 -s -p $IPERF_PORT -D >> "$LOG_FILE" 2>&1
            sleep 1

            while [ -f /tmp/demo_running ]; do
                # 持续 TCP 流量 (5秒一轮)
                iperf3 -c 127.0.0.1 -p $IPERF_PORT -t 5 -b 1M >> "$LOG_FILE" 2>&1 || true
            done

            # 停止服务器
            pkill -f "iperf3 -s -p $IPERF_PORT" 2>/dev/null || true
        else
            # Fallback: 使用 nc 长连接
            while [ -f /tmp/demo_running ]; do
                # 启动临时服务器
                (nc -l -p 23456 > /dev/null 2>&1) &
                local server_pid=$!
                sleep 0.1

                # 发送持续数据 (10KB/次)
                dd if=/dev/zero bs=10240 count=1 2>/dev/null | nc -w 2 127.0.0.1 23456 2>/dev/null || true

                kill $server_pid 2>/dev/null || true
                sleep 0.2
            done
        fi
    else
        # 外网：HTTP 请求
        while [ -f /tmp/demo_running ]; do
            curl -s --max-time 3 -o /dev/null "http://${TARGET_HOST}/" 2>/dev/null || true
            sleep 0.5
        done
    fi

    log "TCP stream traffic stopped"
}

# 生成突发流量 (高风险阶段)
generate_burst_traffic() {
    log "Starting burst traffic generator"

    while [ -f /tmp/demo_running ]; do
        local phase
        phase=$(cat "$PHASE_FILE" 2>/dev/null || echo "1")
        local mode
        mode=$(cat "$MODE_FILE" 2>/dev/null || echo "gradual")

        # 在高风险阶段增加流量
        local should_burst=0
        case "$mode" in
            gradual)
                [ "$phase" -ge 6 ] && [ "$phase" -le 8 ] && should_burst=1
                ;;
            burst)
                [ "$phase" -ge 3 ] && [ "$phase" -le 4 ] && should_burst=1
                ;;
        esac

        if [ "$should_burst" -eq 1 ]; then
            log "Generating burst traffic at mode=$mode phase=$phase"
            # 高并发突发 (30 个包)
            for i in {1..30}; do
                ping -c 1 -W 1 "$TARGET_IP" > /dev/null 2>&1 &
            done
        fi

        sleep 0.3
    done

    log "Burst traffic generator stopped"
}

# 生成 UDP 流量 (补充)
generate_udp_traffic() {
    log "Starting UDP traffic"

    if [ "$INTERFACE" = "lo" ]; then
        while [ -f /tmp/demo_running ]; do
            # UDP 发送 (使用 nc -u)
            echo "UDP test $(date +%s.%N)" | nc -u -w 1 127.0.0.1 34567 2>/dev/null &
            sleep 0.1
        done
    fi

    log "UDP traffic stopped"
}

# =============================================================================
# 运行单个模式
# =============================================================================
run_mode() {
    local mode=$1
    local mode_duration=$2

    log "Starting mode: $mode for ${mode_duration}s"
    echo "$mode" > "$MODE_FILE"

    # 保存统计快照
    save_stats_snapshot

    local total_phases=$(get_mode_total_phases "$mode")
    local cycle_sec=$(get_mode_cycle_sec "$mode")
    local phase_duration=$((cycle_sec / total_phases))
    [ $phase_duration -lt 1 ] && phase_duration=1

    local mode_start=$(date +%s)
    local current_phase=1
    local phase_start=$mode_start

    echo "1" > "$PHASE_FILE"

    # 设置初始网络条件
    local config=$(get_current_phase_config "$mode" "1")
    parse_phase "$config"
    set_network $PHASE_DELAY $PHASE_JITTER $PHASE_LOSS

    while true; do
        local now=$(date +%s)
        local mode_elapsed=$((now - mode_start))

        # 检查模式是否结束
        if [ $mode_elapsed -ge $mode_duration ]; then
            break
        fi

        # 检查 phase 切换
        local phase_elapsed=$((now - phase_start))
        if [ $phase_elapsed -ge $phase_duration ]; then
            current_phase=$((current_phase % total_phases + 1))
            phase_start=$now
            echo "$current_phase" > "$PHASE_FILE"

            # 应用网络条件
            local config=$(get_current_phase_config "$mode" "$current_phase")
            parse_phase "$config"
            set_network $PHASE_DELAY $PHASE_JITTER $PHASE_LOSS
            log "Mode $mode: switched to phase $current_phase - $PHASE_DESC"
        fi

        # 计算总已用时间
        local total_elapsed=$((now - GLOBAL_START_TIME))

        # 显示界面
        show_dashboard "$mode" "$current_phase" "$total_phases" "$total_elapsed"

        sleep 0.3
    done

    # 保存模式统计
    get_ebpf_stats
    MODE_STATS["${mode}_packets"]=$((STAT_VAL_PACKETS - TOTAL_PACKETS_START))
    MODE_STATS["${mode}_predicted"]=$((STAT_VAL_PREDICTED - TOTAL_PREDICTED_START))
    MODE_STATS["${mode}_qos"]=$((STAT_VAL_QOS - TOTAL_QOS_START))
    MODE_STATS["${mode}_highrisk"]=$((STAT_VAL_HIGHRISK - TOTAL_HIGHRISK_START))

    log "Mode $mode completed"
}

# =============================================================================
# 显示最终统计报告
# =============================================================================
show_final_report() {
    clear
    echo ""
    echo -e "${CYAN}╔════════════════════════════════════════════════════════════════════════════╗${NC}"
    echo -e "${CYAN}║${NC}  ${BOLD}NetPredictor 演示完成 - 统计报告${NC}                                         ${CYAN}║${NC}"
    echo -e "${CYAN}╚════════════════════════════════════════════════════════════════════════════╝${NC}"
    echo ""

    # 获取最终统计
    get_ebpf_stats

    echo -e "${BOLD}总体统计:${NC}"
    echo -e "  ┌──────────────────────┬────────────────┐"
    printf "  │ %-20s │ %14d │\n" "总处理包数" "$STAT_VAL_PACKETS"
    printf "  │ %-20s │ %14d │\n" "总 AI 推理" "$STAT_VAL_PREDICTED"
    printf "  │ %-20s │ %14d │\n" "总 QoS 提权" "$STAT_VAL_QOS"
    printf "  │ %-20s │ %14d │\n" "总高风险检测" "$STAT_VAL_HIGHRISK"
    echo -e "  ├──────────────────────┼────────────────┤"
    printf "  │ %-20s │ %14d │\n" "TCP 流数" "$STAT_VAL_TCP_FLOWS"
    printf "  │ %-20s │ %14d │\n" "UDP 流数" "$STAT_VAL_UDP_FLOWS"
    echo -e "  └──────────────────────┴────────────────┘"
    echo ""

    # 各模式对比
    echo -e "${BOLD}各模式对比分析:${NC}"
    echo -e "  ┌────────────────┬──────────┬──────────┬──────────┬──────────┬──────────┐"
    printf "  │ %-14s │ %8s │ %8s │ %8s │ %8s │ %8s │\n" "模式" "包数" "推理" "QoS" "高风险" "干预率"
    echo -e "  ├────────────────┼──────────┼──────────┼──────────┼──────────┼──────────┤"

    for mode in gradual oscillation route_change burst; do
        local packets=${MODE_STATS["${mode}_packets"]:-0}
        local predicted=${MODE_STATS["${mode}_predicted"]:-0}
        local qos=${MODE_STATS["${mode}_qos"]:-0}
        local highrisk=${MODE_STATS["${mode}_highrisk"]:-0}

        local rate=0
        if [ "$predicted" -gt 0 ]; then
            rate=$((qos * 100 / predicted))
        fi

        # 只显示有数据的模式
        if [ "$packets" -gt 0 ]; then
            local mode_name=""
            case "$mode" in
                gradual)      mode_name="渐进拥塞" ;;
                oscillation)  mode_name="周期震荡" ;;
                route_change) mode_name="路由切换" ;;
                burst)        mode_name="突发拥塞" ;;
            esac
            printf "  │ %-14s │ %8d │ %8d │ %8d │ %8d │ %7d%% │\n" \
                "$mode_name" "$packets" "$predicted" "$qos" "$highrisk" "$rate"
        fi
    done
    echo -e "  └────────────────┴──────────┴──────────┴──────────┴──────────┴──────────┘"
    echo ""

    # 分析结论
    echo -e "${BOLD}预期行为验证:${NC}"
    echo ""

    # 渐进拥塞分析
    local gradual_qos=${MODE_STATS["gradual_qos"]:-0}
    local gradual_predicted=${MODE_STATS["gradual_predicted"]:-0}
    if [ "$gradual_predicted" -gt 0 ]; then
        local gradual_rate=$((gradual_qos * 100 / gradual_predicted))
        if [ "$gradual_rate" -gt 20 ]; then
            echo -e "  ${GREEN}✓${NC} 渐进拥塞: 干预率 ${gradual_rate}% - AI 成功预测并提前干预"
        else
            echo -e "  ${YELLOW}△${NC} 渐进拥塞: 干预率 ${gradual_rate}% - 干预较保守"
        fi
    fi

    # 周期震荡分析
    local osc_qos=${MODE_STATS["oscillation_qos"]:-0}
    local osc_predicted=${MODE_STATS["oscillation_predicted"]:-0}
    if [ "$osc_predicted" -gt 0 ]; then
        local osc_rate=$((osc_qos * 100 / osc_predicted))
        if [ "$osc_rate" -lt 15 ]; then
            echo -e "  ${GREEN}✓${NC} 周期震荡: 干预率 ${osc_rate}% - AI 正确识别为安全模式"
        else
            echo -e "  ${RED}✗${NC} 周期震荡: 干预率 ${osc_rate}% - AI 可能存在误报"
        fi
    fi

    # 路由切换分析
    local route_highrisk=${MODE_STATS["route_change_highrisk"]:-0}
    local route_predicted=${MODE_STATS["route_change_predicted"]:-0}
    if [ "$route_predicted" -gt 0 ]; then
        local route_risk_rate=$((route_highrisk * 100 / route_predicted))
        if [ "$route_risk_rate" -lt 30 ]; then
            echo -e "  ${GREEN}✓${NC} 路由切换: 高风险率 ${route_risk_rate}% - AI 未因延迟跳变而恐慌"
        else
            echo -e "  ${YELLOW}△${NC} 路由切换: 高风险率 ${route_risk_rate}% - 需要更好的加速度分析"
        fi
    fi

    echo ""
    echo -e "${DIM}详细日志: $LOG_FILE${NC}"
    echo ""
}

# =============================================================================
# 清理函数
# =============================================================================
cleanup() {
    # 恢复光标
    tput cnorm 2>/dev/null || true

    echo ""
    echo -e "${YELLOW}正在清理...${NC}"

    rm -f /tmp/demo_running
    rm -f "$PHASE_FILE"
    rm -f "$MODE_FILE"
    sleep 1

    # 终止流量生成器
    pkill -f "ping.*$TARGET_IP" 2>/dev/null || true
    pkill -f "curl.*$TARGET_HOST" 2>/dev/null || true
    pkill -f "nc.*127.0.0.1" 2>/dev/null || true
    pkill -f "nc -l" 2>/dev/null || true
    pkill -f "nc -u" 2>/dev/null || true
    pkill -f "iperf3.*$IPERF_PORT" 2>/dev/null || true

    # 停止 NetPredictor
    if [ -n "$NETPRED_PID" ]; then
        kill "$NETPRED_PID" 2>/dev/null || true
        wait "$NETPRED_PID" 2>/dev/null || true
    fi

    # 清理网络配置
    tc qdisc del dev "$INTERFACE" root 2>/dev/null || true
    tc qdisc del dev "$INTERFACE" clsact 2>/dev/null || true

    # 显示最终报告
    show_final_report
}

# =============================================================================
# 主程序
# =============================================================================

main() {
    # 检查 root
    if [ "$EUID" -ne 0 ]; then
        echo -e "${RED}请使用 sudo 运行此脚本${NC}"
        exit 1
    fi

    # 验证模式参数
    case "$MODE" in
        gradual|oscillation|route_change|burst|all) ;;
        *)
            echo -e "${RED}未知模式: $MODE${NC}"
            echo "可用模式: gradual, oscillation, route_change, burst, all"
            exit 1
            ;;
    esac

    # 初始化日志
    echo "=== NetPredictor Realistic Congestion Demo v3.0 ===" > "$LOG_FILE"
    echo "Started at $(date)" >> "$LOG_FILE"
    echo "Interface: $INTERFACE, Duration: ${DURATION}s, Mode: $MODE" >> "$LOG_FILE"

    trap cleanup EXIT INT TERM

    # 清屏
    clear
    echo -e "${CYAN}初始化中...${NC}"

    # 检查依赖
    echo -e "${BLUE}检查依赖...${NC}"
    if ! command -v jq &>/dev/null; then
        echo -e "${YELLOW}提示: 安装 jq 可获得更稳定的统计解析 (apt install jq)${NC}"
    fi
    if ! command -v iperf3 &>/dev/null; then
        echo -e "${YELLOW}提示: 安装 iperf3 可获得更强的 TCP 流量测试 (apt install iperf3)${NC}"
    fi

    # 清理旧配置
    tc qdisc del dev "$INTERFACE" root 2>/dev/null || true
    tc qdisc del dev "$INTERFACE" clsact 2>/dev/null || true

    # 启动 NetPredictor
    if [ -x "$PROJECT_DIR/src/cpp/netpredictor" ]; then
        echo -e "${BLUE}启动 NetPredictor...${NC}"
        "$PROJECT_DIR/src/cpp/netpredictor" "$INTERFACE" >> "$LOG_FILE" 2>&1 &
        NETPRED_PID=$!
        sleep 2

        if ! kill -0 "$NETPRED_PID" 2>/dev/null; then
            echo -e "${YELLOW}NetPredictor 启动失败，仅演示网络条件${NC}"
            NETPRED_PID=""
        else
            echo -e "${GREEN}NetPredictor 启动成功 (PID: $NETPRED_PID)${NC}"
        fi
    else
        echo -e "${YELLOW}未找到 NetPredictor，请先运行 make${NC}"
    fi

    # 启动流量生成器
    touch /tmp/demo_running

    # 高并发 ping (100+ pps)
    generate_ping_flood &
    PING_PID=$!

    # 持续 TCP 流量
    generate_tcp_stream &
    TCP_PID=$!

    # 突发流量
    generate_burst_traffic &
    BURST_PID=$!

    # UDP 流量 (仅本地)
    if [ "$INTERFACE" = "lo" ]; then
        generate_udp_traffic &
        UDP_PID=$!
    fi

    log "Traffic generators started: ping=$PING_PID tcp=$TCP_PID burst=$BURST_PID"

    # 隐藏光标
    tput civis

    # 记录全局开始时间
    GLOBAL_START_TIME=$(date +%s)

    sleep 1
    clear

    # 根据模式运行
    if [ "$MODE" = "all" ]; then
        # 平均分配时间给四个模式
        local mode_duration=$((DURATION / 4))
        [ $mode_duration -lt 15 ] && mode_duration=15

        for m in gradual oscillation route_change burst; do
            run_mode "$m" "$mode_duration"
            # 短暂恢复正常网络
            set_network 0 5 0
            sleep 2
        done
    else
        run_mode "$MODE" "$DURATION"
    fi

    # 恢复光标
    tput cnorm
}

main "$@"

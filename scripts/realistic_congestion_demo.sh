#!/bin/bash
# =============================================================================
# NetPredictor 真实拥塞动力学演示脚本
#
# 核心原理：真实网络拥塞不是随机的，而是有"前兆"的！
#   1. 队列积压期：RTT 从基准值逐渐升高（可预测窗口）
#   2. 丢包高峰期：队列溢出，集中丢包
#   3. 恢复期：RTT 逐渐恢复正常
#
# 这个脚本模拟的是 NetPredictor 设计用来预测的场景：
#   - 利用 RTT 渐进增长作为丢包的"前兆"
#   - AI 模型通过三线 EMA 动力学特征检测到这个趋势
#   - 在丢包发生前提前干预（QoS 提权或双发）
#
# 使用：sudo ./scripts/realistic_congestion_demo.sh [接口] [持续时间]
# 示例：sudo ./scripts/realistic_congestion_demo.sh eth0 120
# =============================================================================

set -e

# =============================================================================
# 配置
# =============================================================================
INTERFACE="${1:-lo}"
DURATION="${2:-120}"
PROJECT_DIR="$(cd "$(dirname "$0")/.." && pwd)"

# 基础网络参数（模拟 150ms 跨国链路）
BASE_DELAY_MS=150
BASE_JITTER_MS=10

# 拥塞周期配置
CONGESTION_CYCLE_SEC=20      # 每 20 秒一个完整拥塞周期
BUILDUP_PHASES=5             # 积压期分 5 个阶段
PEAK_DURATION_SEC=3          # 丢包高峰持续 3 秒
RECOVERY_PHASES=3            # 恢复期分 3 个阶段

# 颜色
RED='\033[0;31m'
GREEN='\033[0;32m'
YELLOW='\033[1;33m'
BLUE='\033[0;34m'
CYAN='\033[0;36m'
MAGENTA='\033[0;35m'
NC='\033[0m'
BOLD='\033[1m'
DIM='\033[2m'

# 流量目标
if [ "$INTERFACE" = "lo" ]; then
    TARGET_IP="127.0.0.1"
else
    TARGET_IP="8.8.8.8"
fi

# 状态文件
LOG_FILE="/tmp/netpredictor_realistic.log"
PHASE_FILE="/tmp/current_phase.txt"

# =============================================================================
# 拥塞周期定义 - 这是核心！
#
# 每个周期模拟真实的网络拥塞过程：
#   Phase 1-5: 队列积压（RTT 渐进增长，丢包率逐渐升高）
#   Phase 6:   丢包高峰（队列溢出，高丢包）
#   Phase 7-9: 恢复期（RTT 下降，丢包减少）
#   Phase 10:  稳定期（正常网络）
#
# 关键：Phase 1-5 是 AI 的"预测窗口"！
# =============================================================================
declare -A CONGESTION_PHASES

# Phase 1: 正常 → 轻微积压（RTT +20ms，丢包 0%）
CONGESTION_PHASES[1]="delay_add=20 jitter=15 loss=0 desc=轻微积压"

# Phase 2: 轻微 → 中度积压（RTT +50ms，丢包 2%）
CONGESTION_PHASES[2]="delay_add=50 jitter=25 loss=2 desc=中度积压"

# Phase 3: 中度 → 严重积压（RTT +100ms，丢包 5%）
CONGESTION_PHASES[3]="delay_add=100 jitter=40 loss=5 desc=严重积压"

# Phase 4: 严重 → 临界（RTT +150ms，丢包 10%）
CONGESTION_PHASES[4]="delay_add=150 jitter=60 loss=10 desc=临界状态"

# Phase 5: 临界 → 即将溢出（RTT +200ms，丢包 15%）
CONGESTION_PHASES[5]="delay_add=200 jitter=80 loss=15 desc=即将溢出"

# Phase 6: 丢包高峰！（RTT +250ms，丢包 30%）
CONGESTION_PHASES[6]="delay_add=250 jitter=100 loss=30 desc=丢包高峰!"

# Phase 7: 开始恢复（RTT +150ms，丢包 15%）
CONGESTION_PHASES[7]="delay_add=150 jitter=50 loss=15 desc=开始恢复"

# Phase 8: 继续恢复（RTT +80ms，丢包 8%）
CONGESTION_PHASES[8]="delay_add=80 jitter=30 loss=8 desc=继续恢复"

# Phase 9: 接近正常（RTT +30ms，丢包 3%）
CONGESTION_PHASES[9]="delay_add=30 jitter=15 loss=3 desc=接近正常"

# Phase 10: 完全恢复（RTT +0ms，丢包 0%）
CONGESTION_PHASES[10]="delay_add=0 jitter=10 loss=0 desc=完全恢复"

TOTAL_PHASES=10

# =============================================================================
# 辅助函数
# =============================================================================

log() {
    echo "[$(date '+%H:%M:%S.%3N')] $1" >> "$LOG_FILE"
}

# 解析 phase 配置
parse_phase() {
    local phase_str="$1"
    eval "$phase_str"
}

# 设置网络条件
set_network() {
    local delay_add=$1
    local jitter=$2
    local loss=$3
    local correlation=25  # 丢包相关性 25%（连续丢包概率）

    local total_delay=$((BASE_DELAY_MS + delay_add))

    # 先删除旧配置
    tc qdisc del dev "$INTERFACE" root 2>/dev/null || true

    # 添加新配置
    # 使用相关丢包（correlation）模拟真实的突发丢包
    if [ "$loss" -gt 0 ]; then
        tc qdisc add dev "$INTERFACE" root netem \
            delay ${total_delay}ms ${jitter}ms distribution normal \
            loss ${loss}% ${correlation}% \
            reorder 2% 50%
    else
        tc qdisc add dev "$INTERFACE" root netem \
            delay ${total_delay}ms ${jitter}ms distribution normal
    fi

    log "Network: delay=${total_delay}ms (base=${BASE_DELAY_MS}+${delay_add}) jitter=${jitter}ms loss=${loss}%"
}

# 显示拥塞周期可视化
show_phase_visualization() {
    local current_phase=$1
    local phase_desc=$2
    local elapsed=$3
    local remaining=$((DURATION - elapsed))

    # 清屏并移动光标
    tput cup 0 0

    echo -e "${CYAN}"
    echo "╔══════════════════════════════════════════════════════════════════════════╗"
    echo "║    NetPredictor 真实拥塞动力学演示                                       ║"
    echo "║    Realistic Congestion Dynamics Demonstration                           ║"
    echo "╠══════════════════════════════════════════════════════════════════════════╣"
    echo -e "║  ${NC}接口: ${GREEN}$INTERFACE${NC}    ${CYAN}基准延迟: ${GREEN}${BASE_DELAY_MS}ms${NC}    ${CYAN}剩余: ${YELLOW}${remaining}s${CYAN}                        ║"
    echo "╚══════════════════════════════════════════════════════════════════════════╝"
    echo -e "${NC}"

    # 拥塞周期可视化
    echo -e "${BOLD}拥塞周期进度:${NC}"
    echo ""

    # 绘制进度条
    local bar=""
    for i in $(seq 1 $TOTAL_PHASES); do
        if [ $i -lt $current_phase ]; then
            bar+="${DIM}━━${NC}"
        elif [ $i -eq $current_phase ]; then
            # 根据危险程度选择颜色
            if [ $i -le 2 ]; then
                bar+="${GREEN}▓▓${NC}"
            elif [ $i -le 4 ]; then
                bar+="${YELLOW}▓▓${NC}"
            elif [ $i -le 6 ]; then
                bar+="${RED}▓▓${NC}"
            else
                bar+="${CYAN}▓▓${NC}"
            fi
        else
            bar+="░░"
        fi
    done

    echo -e "  $bar"
    echo -e "  ${DIM}1─2─3─4─5─6─7─8─9─10${NC}"
    echo -e "  ${DIM}正常  │积压│高峰│ 恢复 │正常${NC}"
    echo ""

    # 当前状态详情
    parse_phase "${CONGESTION_PHASES[$current_phase]}"
    local total_delay=$((BASE_DELAY_MS + delay_add))

    echo -e "${BOLD}当前网络状态:${NC}"
    echo ""

    # 危险等级指示器
    local danger_level=""
    local danger_color=""
    if [ $current_phase -le 2 ]; then
        danger_level="🟢 安全"
        danger_color="${GREEN}"
    elif [ $current_phase -le 4 ]; then
        danger_level="🟡 警告 - AI应检测到趋势"
        danger_color="${YELLOW}"
    elif [ $current_phase -le 6 ]; then
        danger_level="🔴 危险 - 丢包高峰"
        danger_color="${RED}"
    else
        danger_level="🔵 恢复中"
        danger_color="${CYAN}"
    fi

    echo -e "  危险等级:  ${danger_color}${danger_level}${NC}"
    echo -e "  阶段描述:  ${MAGENTA}$desc${NC}"
    echo ""

    # 网络指标可视化
    echo -e "  ┌─────────────────────────────────────────────────────────────────┐"
    printf "  │ %-12s │ %6dms │ " "总延迟" "$total_delay"
    draw_bar $total_delay 400
    echo "│"

    printf "  │ %-12s │ %6dms │ " "延迟增量" "$delay_add"
    draw_bar $delay_add 250
    echo "│"

    printf "  │ %-12s │ %6dms │ " "抖动" "$jitter"
    draw_bar $jitter 100
    echo "│"

    printf "  │ %-12s │ %5d%%  │ " "丢包率" "$loss"
    draw_bar $loss 30
    echo "│"
    echo -e "  └─────────────────────────────────────────────────────────────────┘"
    echo ""

    # AI 预测窗口说明
    if [ $current_phase -ge 2 ] && [ $current_phase -le 5 ]; then
        echo -e "  ${YELLOW}▶ AI 预测窗口: RTT 正在上升，模型应检测到 velocity > 0${NC}"
        echo -e "  ${YELLOW}▶ 三线 EMA: Fast > Mid > Slow，发散趋势 → 预测拥塞${NC}"
    elif [ $current_phase -eq 6 ]; then
        echo -e "  ${RED}▶ 丢包高峰: 如果 AI 提前预测成功，此时应已启动 QoS 提权${NC}"
    elif [ $current_phase -ge 7 ]; then
        echo -e "  ${CYAN}▶ 恢复期: RTT 下降，velocity < 0，模型应识别为安全${NC}"
    fi

    echo ""
}

# 绘制条形图
draw_bar() {
    local value=$1
    local max=$2
    local width=30

    local filled=$((value * width / max))
    [ $filled -gt $width ] && filled=$width

    local bar=""
    for i in $(seq 1 $filled); do
        bar+="█"
    done
    for i in $(seq $((filled + 1)) $width); do
        bar+="░"
    done

    echo -n "$bar"
}

# 生成持续流量
generate_continuous_traffic() {
    log "Starting continuous traffic generator"

    while [ -f /tmp/demo_running ]; do
        # TCP 流量（触发 RTT 测量）
        ping -c 1 -W 2 "$TARGET_IP" > /dev/null 2>&1 &

        # 如果是 lo 接口，添加更多本地流量
        if [ "$INTERFACE" = "lo" ]; then
            (timeout 0.5 nc -l 34567 > /dev/null 2>&1 &)
            echo "test" | nc -w 1 127.0.0.1 34567 2>/dev/null &
        fi

        sleep 0.1
    done

    log "Traffic generator stopped"
}

# 生成突发流量（在丢包高峰期增强效果）
generate_burst_at_peak() {
    log "Starting burst generator"

    while [ -f /tmp/demo_running ]; do
        local phase
        phase=$(cat "$PHASE_FILE" 2>/dev/null || echo "1")

        # 在高峰期（Phase 5-6）生成突发流量
        if [ "$phase" -ge 5 ] && [ "$phase" -le 6 ]; then
            log "Generating burst traffic at phase $phase"
            for i in {1..10}; do
                ping -c 1 -W 1 "$TARGET_IP" > /dev/null 2>&1 &
            done
        fi

        sleep 1
    done

    log "Burst generator stopped"
}

# 清理
cleanup() {
    echo ""
    echo -e "${YELLOW}正在清理...${NC}"

    rm -f /tmp/demo_running
    rm -f "$PHASE_FILE"
    sleep 1

    # 终止流量生成器
    pkill -f "ping.*$TARGET_IP" 2>/dev/null || true
    pkill -f "nc.*127.0.0.1" 2>/dev/null || true

    # 停止 NetPredictor
    if [ -n "$NETPRED_PID" ]; then
        kill "$NETPRED_PID" 2>/dev/null || true
        wait "$NETPRED_PID" 2>/dev/null || true
    fi

    # 清理网络配置
    tc qdisc del dev "$INTERFACE" root 2>/dev/null || true
    tc qdisc del dev "$INTERFACE" clsact 2>/dev/null || true

    # 显示日志位置
    echo -e "${GREEN}详细日志: $LOG_FILE${NC}"
    echo ""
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

    # 初始化
    echo "=== NetPredictor Realistic Congestion Demo ===" > "$LOG_FILE"
    echo "Started at $(date)" >> "$LOG_FILE"
    echo "Interface: $INTERFACE, Duration: ${DURATION}s" >> "$LOG_FILE"

    trap cleanup EXIT INT TERM

    # 清屏
    clear

    echo -e "${CYAN}初始化中...${NC}"

    # 清理旧配置
    tc qdisc del dev "$INTERFACE" root 2>/dev/null || true
    tc qdisc del dev "$INTERFACE" clsact 2>/dev/null || true

    # 启动 NetPredictor（如果可用）
    if [ -x "$PROJECT_DIR/src/cpp/netpredictor" ]; then
        echo -e "${BLUE}启动 NetPredictor...${NC}"
        "$PROJECT_DIR/src/cpp/netpredictor" "$INTERFACE" >> "$LOG_FILE" 2>&1 &
        NETPRED_PID=$!
        sleep 2

        if ! kill -0 "$NETPRED_PID" 2>/dev/null; then
            echo -e "${YELLOW}NetPredictor 启动失败，仅演示网络条件${NC}"
            NETPRED_PID=""
        fi
    else
        echo -e "${YELLOW}未找到 NetPredictor 可执行文件，仅演示网络条件${NC}"
        echo -e "${YELLOW}请先运行: make${NC}"
    fi

    # 启动流量生成器
    touch /tmp/demo_running
    echo "1" > "$PHASE_FILE"

    generate_continuous_traffic &
    TRAFFIC_PID=$!

    generate_burst_at_peak &
    BURST_PID=$!

    log "Traffic generators started: $TRAFFIC_PID, $BURST_PID"

    # 隐藏光标
    tput civis

    # 主循环
    local start_time=$(date +%s)
    local current_phase=1
    local phase_start_time=$start_time

    # 每个 phase 的持续时间
    local phase_duration=$((CONGESTION_CYCLE_SEC / TOTAL_PHASES))
    [ $phase_duration -lt 2 ] && phase_duration=2

    while true; do
        local current_time=$(date +%s)
        local elapsed=$((current_time - start_time))

        # 检查是否完成
        if [ $elapsed -ge $DURATION ]; then
            break
        fi

        # 检查是否需要切换 phase
        local phase_elapsed=$((current_time - phase_start_time))
        if [ $phase_elapsed -ge $phase_duration ]; then
            current_phase=$((current_phase % TOTAL_PHASES + 1))
            phase_start_time=$current_time

            # 解析并应用新的网络条件
            parse_phase "${CONGESTION_PHASES[$current_phase]}"
            set_network $delay_add $jitter $loss

            echo "$current_phase" > "$PHASE_FILE"
            log "Switched to phase $current_phase: $desc"
        fi

        # 显示可视化
        parse_phase "${CONGESTION_PHASES[$current_phase]}"
        show_phase_visualization $current_phase "$desc" $elapsed

        sleep 0.5
    done

    # 恢复光标
    tput cnorm

    echo ""
    echo -e "${GREEN}演示完成！${NC}"
}

main "$@"

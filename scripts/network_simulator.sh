#!/bin/bash
# =============================================================================
# 网络状况模拟器 v1.0
#
# 功能：使用 tc netem 模拟各种网络状况（延迟、抖动、丢包）
# 特点：
#   - 不启动 NetPredictor，纯网络模拟
#   - 实时面板显示配置值 + 实测数据
#   - 支持多种拥塞模式
#
# 使用：sudo ./scripts/network_simulator.sh [接口] [持续时间] [模式]
# 示例：
#   sudo ./scripts/network_simulator.sh eth0 120        # 全部模式
#   sudo ./scripts/network_simulator.sh eth0 60 gradual # 仅渐进式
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

# 探测目标
if [ "$INTERFACE" = "lo" ]; then
    PROBE_TARGET="127.0.0.1"
else
    PROBE_TARGET="8.8.8.8"
fi

# 状态文件
PHASE_FILE="/tmp/netsim_phase.txt"
MODE_FILE="/tmp/netsim_mode.txt"
PROBE_FILE="/tmp/netsim_probe.txt"

# 统计变量
TOTAL_PROBES=0
TOTAL_LOST=0
RTT_SUM=0
RTT_COUNT=0
RTT_MIN=999999
RTT_MAX=0

# =============================================================================
# 模式 A: 渐进式拥塞（经典场景）
# 特点：RTT 缓慢上升 → 丢包 → 恢复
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
GRADUAL_CYCLE_SEC=24

# =============================================================================
# 模式 B: 周期性震荡
# 特点：RTT 在固定范围内周期波动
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
# 模式 C: 路由切换
# 特点：RTT 突然跳变到新基准，但保持稳定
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
# 模式 D: 突发拥塞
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

# 解析 phase 配置
parse_phase() {
    local phase_str="$1"
    IFS=':' read -r PHASE_DELAY PHASE_JITTER PHASE_LOSS PHASE_DESC <<< "$phase_str"
}

# 设置网络条件
set_network() {
    local delay_add=$1
    local jitter=$2
    local loss=$3
    local correlation=25

    local total_delay=$((BASE_DELAY_MS + delay_add))

    tc qdisc del dev "$INTERFACE" root 2>/dev/null || true

    if [ "$loss" -gt 0 ]; then
        tc qdisc add dev "$INTERFACE" root netem \
            delay ${total_delay}ms ${jitter}ms distribution normal \
            loss ${loss}% ${correlation}% 2>/dev/null || \
        tc qdisc add dev "$INTERFACE" root netem \
            delay ${total_delay}ms ${jitter}ms \
            loss ${loss}%
    else
        tc qdisc add dev "$INTERFACE" root netem \
            delay ${total_delay}ms ${jitter}ms distribution normal 2>/dev/null || \
        tc qdisc add dev "$INTERFACE" root netem \
            delay ${total_delay}ms ${jitter}ms
    fi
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
        gradual)     echo "渐进式拥塞" ;;
        oscillation) echo "周期性震荡" ;;
        route_change) echo "路由切换" ;;
        burst)       echo "突发拥塞" ;;
        *)           echo "未知模式" ;;
    esac
}

# 获取当前 phase 配置
get_current_phase_config() {
    local mode=$1
    local phase=$2
    local idx=$((phase - 1))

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

# 后台探测线程
probe_loop() {
    while [ -f /tmp/netsim_running ]; do
        local result
        result=$(ping -c 1 -W 2 "$PROBE_TARGET" 2>/dev/null)

        if [ $? -eq 0 ]; then
            local rtt
            # Use sed for better compatibility (grep -oP not available on all systems)
            rtt=$(echo "$result" | sed -n 's/.*time=\([0-9.]*\).*/\1/p' | head -1)
            if [ -n "$rtt" ]; then
                echo "ok:$rtt" > "$PROBE_FILE"
            fi
        else
            echo "lost:0" > "$PROBE_FILE"
        fi

        sleep 0.5
    done
}

# 读取探测结果并更新统计
update_probe_stats() {
    if [ -f "$PROBE_FILE" ]; then
        local data
        data=$(cat "$PROBE_FILE" 2>/dev/null)
        local status="${data%%:*}"
        local rtt="${data##*:}"

        TOTAL_PROBES=$((TOTAL_PROBES + 1))

        if [ "$status" = "ok" ] && [ -n "$rtt" ]; then
            local rtt_int=${rtt%.*}
            [ -z "$rtt_int" ] && rtt_int=0

            RTT_SUM=$((RTT_SUM + rtt_int))
            RTT_COUNT=$((RTT_COUNT + 1))

            [ $rtt_int -lt $RTT_MIN ] && RTT_MIN=$rtt_int
            [ $rtt_int -gt $RTT_MAX ] && RTT_MAX=$rtt_int

            LAST_RTT="$rtt"
            LAST_STATUS="ok"
        else
            TOTAL_LOST=$((TOTAL_LOST + 1))
            LAST_RTT="-"
            LAST_STATUS="lost"
        fi
    fi
}

# 显示主界面
show_dashboard() {
    local current_mode=$1
    local current_phase=$2
    local total_phases=$3
    local elapsed=$4
    local remaining=$((DURATION - elapsed))

    # 更新探测统计
    update_probe_stats

    # 计算统计值
    local loss_rate=0
    if [ $TOTAL_PROBES -gt 0 ]; then
        loss_rate=$((TOTAL_LOST * 100 / TOTAL_PROBES))
    fi

    local avg_rtt=0
    if [ $RTT_COUNT -gt 0 ]; then
        avg_rtt=$((RTT_SUM / RTT_COUNT))
    fi

    # 清屏并定位
    tput cup 0 0

    # 标题
    echo -e "${CYAN}╔════════════════════════════════════════════════════════════════╗${NC}"
    echo -e "${CYAN}║${NC}  ${BOLD}网络状况模拟器 v1.0${NC}                                         ${CYAN}║${NC}"
    echo -e "${CYAN}╠════════════════════════════════════════════════════════════════╣${NC}"
    printf "${CYAN}║${NC}  接口: ${GREEN}%-8s${NC}  基准延迟: ${GREEN}%dms${NC}  剩余: ${YELLOW}%3ds${NC}              ${CYAN}║${NC}\n" "$INTERFACE" "$BASE_DELAY_MS" "$remaining"
    echo -e "${CYAN}╚════════════════════════════════════════════════════════════════╝${NC}"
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

    # 网络配置表格
    echo -e "${BOLD}网络配置 (tc netem):${NC} ${WHITE}$PHASE_DESC${NC}"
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

    # 实测统计面板
    echo -e "${BOLD}实测统计 (ping $PROBE_TARGET):${NC}"
    echo -e "  ┌──────────────────────┬────────────────────────────┐"

    # 当前 RTT
    if [ "$LAST_STATUS" = "ok" ]; then
        printf "  │ %-20s │ ${GREEN}%10s ms${NC}               │\n" "当前 RTT" "$LAST_RTT"
    else
        printf "  │ %-20s │ ${RED}%10s${NC}                  │\n" "当前 RTT" "丢包"
    fi

    printf "  │ %-20s │ %10d ms               │\n" "平均 RTT" "$avg_rtt"

    if [ $RTT_MIN -lt 999999 ]; then
        printf "  │ %-20s │ %10d ms               │\n" "最小 RTT" "$RTT_MIN"
        printf "  │ %-20s │ %10d ms               │\n" "最大 RTT" "$RTT_MAX"
    else
        printf "  │ %-20s │ %10s                  │\n" "最小 RTT" "-"
        printf "  │ %-20s │ %10s                  │\n" "最大 RTT" "-"
    fi

    echo -e "  ├──────────────────────┼────────────────────────────┤"
    printf "  │ %-20s │ %10d                  │\n" "探测总数" "$TOTAL_PROBES"
    printf "  │ %-20s │ %10d                  │\n" "丢包数" "$TOTAL_LOST"

    if [ $loss_rate -gt 10 ]; then
        printf "  │ %-20s │ ${RED}%9d%%${NC}                  │\n" "实测丢包率" "$loss_rate"
    elif [ $loss_rate -gt 0 ]; then
        printf "  │ %-20s │ ${YELLOW}%9d%%${NC}                  │\n" "实测丢包率" "$loss_rate"
    else
        printf "  │ %-20s │ ${GREEN}%9d%%${NC}                  │\n" "实测丢包率" "$loss_rate"
    fi

    echo -e "  └──────────────────────┴────────────────────────────┘"
    echo ""

    echo -e "  ${DIM}提示: 在另一个终端运行你的测试程序，观察网络变化${NC}"
    echo ""
}

# =============================================================================
# 运行单个模式
# =============================================================================
run_mode() {
    local mode=$1
    local mode_duration=$2

    echo "$mode" > "$MODE_FILE"

    # 重置统计
    TOTAL_PROBES=0
    TOTAL_LOST=0
    RTT_SUM=0
    RTT_COUNT=0
    RTT_MIN=999999
    RTT_MAX=0
    LAST_RTT="-"
    LAST_STATUS="unknown"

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

        if [ $mode_elapsed -ge $mode_duration ]; then
            break
        fi

        # 检查 phase 切换
        local phase_elapsed=$((now - phase_start))
        if [ $phase_elapsed -ge $phase_duration ]; then
            current_phase=$((current_phase % total_phases + 1))
            phase_start=$now
            echo "$current_phase" > "$PHASE_FILE"

            local config=$(get_current_phase_config "$mode" "$current_phase")
            parse_phase "$config"
            set_network $PHASE_DELAY $PHASE_JITTER $PHASE_LOSS
        fi

        local total_elapsed=$((now - GLOBAL_START_TIME))
        show_dashboard "$mode" "$current_phase" "$total_phases" "$total_elapsed"

        sleep 0.3
    done
}

# =============================================================================
# 显示最终统计报告
# =============================================================================
show_final_report() {
    clear
    echo ""
    echo -e "${CYAN}╔════════════════════════════════════════════════════════════════╗${NC}"
    echo -e "${CYAN}║${NC}  ${BOLD}网络模拟完成 - 统计报告${NC}                                     ${CYAN}║${NC}"
    echo -e "${CYAN}╚════════════════════════════════════════════════════════════════╝${NC}"
    echo ""

    local loss_rate=0
    if [ $TOTAL_PROBES -gt 0 ]; then
        loss_rate=$((TOTAL_LOST * 100 / TOTAL_PROBES))
    fi

    local avg_rtt=0
    if [ $RTT_COUNT -gt 0 ]; then
        avg_rtt=$((RTT_SUM / RTT_COUNT))
    fi

    echo -e "${BOLD}总体统计:${NC}"
    echo -e "  ┌──────────────────────┬────────────────┐"
    printf "  │ %-20s │ %14d │\n" "探测总数" "$TOTAL_PROBES"
    printf "  │ %-20s │ %14d │\n" "成功数" "$RTT_COUNT"
    printf "  │ %-20s │ %14d │\n" "丢包数" "$TOTAL_LOST"
    printf "  │ %-20s │ %13d%% │\n" "丢包率" "$loss_rate"
    echo -e "  ├──────────────────────┼────────────────┤"
    printf "  │ %-20s │ %12dms │\n" "平均 RTT" "$avg_rtt"
    if [ $RTT_MIN -lt 999999 ]; then
        printf "  │ %-20s │ %12dms │\n" "最小 RTT" "$RTT_MIN"
        printf "  │ %-20s │ %12dms │\n" "最大 RTT" "$RTT_MAX"
    fi
    echo -e "  └──────────────────────┴────────────────┘"
    echo ""
}

# =============================================================================
# 清理函数
# =============================================================================
cleanup() {
    tput cnorm 2>/dev/null || true

    echo ""
    echo -e "${YELLOW}正在清理...${NC}"

    rm -f /tmp/netsim_running

    # Kill probe process explicitly
    if [ -n "$PROBE_PID" ] && kill -0 "$PROBE_PID" 2>/dev/null; then
        kill "$PROBE_PID" 2>/dev/null
        wait "$PROBE_PID" 2>/dev/null
    fi

    rm -f "$PHASE_FILE"
    rm -f "$MODE_FILE"
    rm -f "$PROBE_FILE"

    # 清理网络配置
    tc qdisc del dev "$INTERFACE" root 2>/dev/null || true

    show_final_report
}

# =============================================================================
# 主程序
# =============================================================================

main() {
    if [ "$EUID" -ne 0 ]; then
        echo -e "${RED}请使用 sudo 运行此脚本${NC}"
        exit 1
    fi

    case "$MODE" in
        gradual|oscillation|route_change|burst|all) ;;
        *)
            echo -e "${RED}未知模式: $MODE${NC}"
            echo "可用模式: gradual, oscillation, route_change, burst, all"
            exit 1
            ;;
    esac

    trap cleanup EXIT INT TERM

    clear
    echo -e "${CYAN}初始化中...${NC}"

    # 清理旧配置
    tc qdisc del dev "$INTERFACE" root 2>/dev/null || true

    # 启动探测线程
    touch /tmp/netsim_running
    probe_loop &
    PROBE_PID=$!

    tput civis
    GLOBAL_START_TIME=$(date +%s)

    sleep 1
    clear

    if [ "$MODE" = "all" ]; then
        local mode_duration=$((DURATION / 4))
        [ $mode_duration -lt 15 ] && mode_duration=15

        for m in gradual oscillation route_change burst; do
            run_mode "$m" "$mode_duration"
            set_network 0 5 0
            sleep 2
        done
    else
        run_mode "$MODE" "$DURATION"
    fi

    tput cnorm
}

main "$@"

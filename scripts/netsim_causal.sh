#!/bin/bash
# =============================================================================
# 网络模拟器 - 因果模式 (Causal Mode)
#
# 与传统 netsim.sh 的区别：
#
#   传统模式（效果模拟）：
#     tc netem delay 100ms loss 5%
#     → 直接注入延迟和丢包
#     → 延迟和丢包是"脚本指定"的
#
#   因果模式（本脚本）：
#     tc htb rate 2mbit + iperf3 -b 3M
#     → 创建带宽瓶颈 + 产生超额流量
#     → 队列堆积 → RTT上升 → 队列满 → 丢包
#     → 延迟和丢包是"自然产生"的
#
# 使用方式：
#   sudo ./scripts/netsim_causal.sh [场景] [时长]
#
# 前置要求：
#   - iperf3 已安装（流量生成）
#   - 如果测试 lo 接口，需要先启动 iperf3 服务端
#
# 示例：
#   # 本地测试（需要先启动 iperf3 -s）
#   sudo ./scripts/netsim_causal.sh progressive 60
#
#   # 远程测试（需要远端运行 iperf3 -s）
#   TRAFFIC_TARGET=192.168.1.100 sudo ./scripts/netsim_causal.sh burst 60
# =============================================================================

set -e

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"

# 加载模块
source "$SCRIPT_DIR/netsim/config.sh"
source "$SCRIPT_DIR/netsim/queue.sh"
source "$SCRIPT_DIR/netsim/traffic.sh"
source "$SCRIPT_DIR/netsim/causal_scenarios.sh"
source "$SCRIPT_DIR/netsim/probe.sh"

# =============================================================================
# 参数解析
# =============================================================================
SCENARIO="${1:-progressive}"
DURATION="${2:-60}"
INTERFACE="${3:-lo}"

# 流量目标（默认本地）
TRAFFIC_TARGET="${TRAFFIC_TARGET:-127.0.0.1}"
TRAFFIC_PORT="${TRAFFIC_PORT:-5201}"

# =============================================================================
# 显示实时状态
# =============================================================================
show_causal_status() {
    local scenario="$1"
    local phase="$2"
    local phase_desc="$3"
    local load_percent="$4"
    local bottleneck_kbit="$5"
    local elapsed="$6"
    local remaining="$7"

    # 获取队列统计
    local q_stats
    q_stats=$(get_queue_stats "$INTERFACE")
    IFS=':' read -r backlog_bytes backlog_pkts drops overlimits <<< "$q_stats"

    # 计算队列延迟
    local queue_delay_us
    queue_delay_us=$(calc_queue_delay_us "$backlog_bytes" "$bottleneck_kbit")
    local queue_delay_ms=$((queue_delay_us / 1000))

    # 计算实际发送率
    local send_rate=$((bottleneck_kbit * load_percent / 100))

    # 清屏并显示
    clear

    echo "╔══════════════════════════════════════════════════════════════════════╗"
    echo "║           NetPredictor - 因果模式网络模拟器 (Causal Mode)            ║"
    echo "╠══════════════════════════════════════════════════════════════════════╣"
    printf "║ 场景: %-20s  接口: %-10s  目标: %-15s ║\n" "$scenario" "$INTERFACE" "$TRAFFIC_TARGET"
    printf "║ 时间: %3d秒 / %3d秒          剩余: %3d秒                            ║\n" "$elapsed" "$DURATION" "$remaining"
    echo "╠══════════════════════════════════════════════════════════════════════╣"
    printf "║ 当前阶段: %-58s ║\n" "$phase_desc"
    echo "╠══════════════════════════════════════════════════════════════════════╣"
    echo "║                         因果链状态                                    ║"
    echo "╠══════════════════════════════════════════════════════════════════════╣"

    # 因果链可视化
    local load_bar=""
    local queue_bar=""
    local status_color=""

    if [ "$load_percent" -lt 80 ]; then
        status_color="${GREEN}"
        load_bar="▓▓▓▓░░░░░░"
    elif [ "$load_percent" -lt 100 ]; then
        status_color="${YELLOW}"
        load_bar="▓▓▓▓▓▓▓░░░"
    elif [ "$load_percent" -lt 130 ]; then
        status_color="${YELLOW}"
        load_bar="▓▓▓▓▓▓▓▓▓░"
    else
        status_color="${RED}"
        load_bar="▓▓▓▓▓▓▓▓▓▓"
    fi

    local queue_fill=$((backlog_pkts * 10 / 50))  # 假设队列深度50
    [ "$queue_fill" -gt 10 ] && queue_fill=10
    queue_bar=$(printf '▓%.0s' $(seq 1 $queue_fill 2>/dev/null || echo ""))
    queue_bar="${queue_bar}$(printf '░%.0s' $(seq 1 $((10 - queue_fill)) 2>/dev/null || echo ""))"

    printf "║  到达率: %6d kbps  [%s]  负载: %3d%%                        ║\n" "$send_rate" "$load_bar" "$load_percent"
    printf "║  服务率: %6d kbps  (瓶颈带宽)                                     ║\n" "$bottleneck_kbit"
    printf "║  队列:   %6d 包    [%s]  积压: %d 字节                   ║\n" "$backlog_pkts" "$queue_bar" "$backlog_bytes"
    printf "║  排队延迟: %4d ms     丢包: %d 包     超限: %d 次                  ║\n" "$queue_delay_ms" "$drops" "$overlimits"

    echo "╠══════════════════════════════════════════════════════════════════════╣"

    # 状态指示器
    local status_msg=""
    if [ "$load_percent" -lt 80 ]; then
        status_msg="${GREEN}[正常] 队列空闲，无拥塞风险${NC}"
    elif [ "$load_percent" -lt 100 ]; then
        status_msg="${YELLOW}[预警] 队列开始堆积，RTT 上升中${NC}"
    elif [ "$load_percent" -lt 130 ]; then
        status_msg="${YELLOW}[拥塞] 队列持续增长，即将丢包${NC}"
    else
        status_msg="${RED}[严重] 队列溢出，正在丢包!${NC}"
    fi

    echo -e "║  状态: $status_msg"
    echo "╚══════════════════════════════════════════════════════════════════════╝"

    # 科学解释
    echo ""
    echo "因果链: 到达率(${send_rate}kbps) $([ $load_percent -ge 100 ] && echo '>' || echo '≤') 服务率(${bottleneck_kbit}kbps)"
    echo "        → 队列$([ $backlog_pkts -gt 10 ] && echo '堆积' || echo '空闲') → RTT$([ $queue_delay_ms -gt 10 ] && echo '上升' || echo '正常') → $([ $drops -gt 0 ] && echo '丢包!' || echo '无丢包')"
}

# =============================================================================
# 清理函数
# =============================================================================
cleanup_causal() {
    echo ""
    echo -e "${YELLOW}正在清理...${NC}"

    # 停止流量生成
    stop_all_traffic

    # 停止探测
    rm -f "$RUNNING_FLAG"
    if [ -n "$PROBE_PID" ] && kill -0 "$PROBE_PID" 2>/dev/null; then
        kill "$PROBE_PID" 2>/dev/null || true
        wait "$PROBE_PID" 2>/dev/null || true
    fi

    # 清理队列配置
    cleanup_queue "$INTERFACE"

    # 显示最终统计
    local q_stats
    q_stats=$(get_queue_stats "$INTERFACE" 2>/dev/null || echo "0:0:0:0")
    IFS=':' read -r _ _ final_drops _ <<< "$q_stats"

    echo ""
    echo "════════════════════════════════════════════════════════════════"
    echo "                        因果模拟完成"
    echo "════════════════════════════════════════════════════════════════"
    echo "  场景: $SCENARIO"
    echo "  总丢包: $final_drops 包"
    echo ""
    echo "  与效果模拟的区别："
    echo "    ✓ 丢包是由队列溢出自然产生的"
    echo "    ✓ RTT 上升是由队列堆积自然产生的"
    echo "    ✓ 存在真实的「到达率 > 服务率」因果链"
    echo "════════════════════════════════════════════════════════════════"
}

# =============================================================================
# 主函数
# =============================================================================
main() {
    # 检查 root
    if [ "$EUID" -ne 0 ]; then
        echo -e "${RED}请使用 sudo 运行此脚本${NC}"
        exit 1
    fi

    # 检查流量工具
    local tool
    tool=$(detect_traffic_tool)
    if [ "$tool" = "none" ]; then
        echo -e "${RED}错误: 未找到流量生成工具${NC}"
        echo "请安装 iperf3: sudo apt install iperf3"
        exit 1
    fi
    echo "使用流量工具: $tool"

    # 验证场景
    case "$SCENARIO" in
        progressive|burst|oscillation|bandwidth_drop|incast)
            ;;
        *)
            echo -e "${RED}未知场景: $SCENARIO${NC}"
            list_causal_scenarios
            exit 1
            ;;
    esac

    trap cleanup_causal EXIT INT TERM

    # 初始化
    init_netsim_dir

    # 获取场景配置
    local bottleneck_config phases_name
    while IFS= read -r line; do
        case "$line" in
            bottleneck:*) bottleneck_config="${line#bottleneck:}" ;;
            phases:*)     phases_name="${line#phases:}" ;;
        esac
    done < <(get_causal_scenario "$SCENARIO")

    # 解析瓶颈配置
    parse_queue_config "$bottleneck_config"
    local bottleneck_kbit="$Q_RATE"

    echo "场景: $SCENARIO"
    echo "瓶颈带宽: ${bottleneck_kbit} kbit/s"
    echo "队列深度: $Q_LIMIT 包"
    echo ""

    # 设置队列
    echo "正在配置队列..."
    setup_queue_htb "$INTERFACE" "$bottleneck_config"

    # 如果是本地测试，启动 iperf3 服务端
    if [ "$TRAFFIC_TARGET" = "127.0.0.1" ]; then
        echo "启动本地 iperf3 服务端..."
        start_iperf3_server "$TRAFFIC_PORT"
        sleep 1
    fi

    # 启动探测
    touch "$RUNNING_FLAG"
    probe_loop "$TRAFFIC_TARGET" &
    PROBE_PID=$!

    # 获取场景阶段数组
    local -n phases_ref="$phases_name"
    local total_phases=${#phases_ref[@]}

    # 计算时间缩放
    local total_phase_time=0
    for config in "${phases_ref[@]}"; do
        IFS=':' read -r _ dur _ <<< "$config"
        total_phase_time=$((total_phase_time + dur))
    done

    local scale=1
    if [ $total_phase_time -gt 0 ] && [ $total_phase_time -ne $DURATION ]; then
        scale=$((DURATION * 100 / total_phase_time))
    fi

    # 隐藏光标
    tput civis 2>/dev/null || true

    local start_time=$(date +%s)
    local current_phase=0

    # 主循环
    while true; do
        local now=$(date +%s)
        local elapsed=$((now - start_time))
        local remaining=$((DURATION - elapsed))

        if [ $elapsed -ge $DURATION ]; then
            break
        fi

        # 计算当前阶段
        local acc=0
        local target_phase=0
        for ((i=0; i<total_phases; i++)); do
            IFS=':' read -r _ dur _ <<< "${phases_ref[$i]}"
            local scaled_dur=$((dur * scale / 100))
            [ $scaled_dur -lt 1 ] && scaled_dur=1
            acc=$((acc + scaled_dur))
            if [ $elapsed -lt $acc ]; then
                target_phase=$i
                break
            fi
            target_phase=$i
        done

        # 阶段切换
        if [ $target_phase -ne $current_phase ]; then
            current_phase=$target_phase

            # 解析新阶段
            parse_causal_phase "${phases_ref[$current_phase]}"

            # 计算发送速率
            local send_rate
            send_rate=$(calc_send_rate "$bottleneck_kbit" "$PHASE_LOAD")

            # 停止旧流量，启动新流量
            stop_all_traffic
            sleep 0.2

            if [ "$tool" = "iperf3" ]; then
                local phase_dur=$((PHASE_DURATION * scale / 100))
                [ $phase_dur -lt 1 ] && phase_dur=1

                iperf3 -c "$TRAFFIC_TARGET" -p "$TRAFFIC_PORT" -u \
                    -b "${send_rate}K" \
                    -t "$phase_dur" \
                    &>/dev/null &
                echo $! > "$TRAFFIC_PID_FILE"
            fi
        fi

        # 解析当前阶段用于显示
        parse_causal_phase "${phases_ref[$current_phase]}"

        # 显示状态
        show_causal_status \
            "$SCENARIO" \
            "$((current_phase + 1))/$total_phases" \
            "$PHASE_DESC" \
            "$PHASE_LOAD" \
            "$bottleneck_kbit" \
            "$elapsed" \
            "$remaining"

        sleep 0.5
    done

    tput cnorm 2>/dev/null || true
}

main "$@"

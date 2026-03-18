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
#   sudo ./scripts/netsim_causal.sh [接口] [激烈程度] [时长] [场景]
#
# 场景选项：
#   progressive   - 渐进式拥塞（有明显预警窗口）
#   burst         - 突发冲击（快速响应测试）
#   oscillation   - 周期性波动（锯齿形RTT）
#   bandwidth_drop- 带宽下降（路由/链路变化）
#   incast        - 微突发（数据中心场景）
#   markov        - 马尔可夫随机场景（状态机驱动的因果模拟）
#
# 前置要求：
#   - iperf3 已安装（流量生成）
#   - 如果测试 lo 接口，需要先启动 iperf3 服务端
#
# 示例：
#   # 本地测试（需要先启动 iperf3 -s）
#   sudo ./scripts/netsim_causal.sh lo progressive 60
#
#   # 远程测试（需要远端运行 iperf3 -s）
#   TRAFFIC_TARGET=192.168.1.100 sudo ./scripts/netsim_causal.sh eth0 burst 60
#
#   # 马尔可夫混沌模式（激烈程度 7）
#   sudo ./scripts/netsim_causal.sh lo markov 120 7
# =============================================================================

set -e

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"

# 加载模块
source "$SCRIPT_DIR/netsim/config.sh"
source "$SCRIPT_DIR/netsim/queue.sh"
source "$SCRIPT_DIR/netsim/causal_scenarios.sh"

# =============================================================================
# 参数解析
# =============================================================================
INTERFACE="${1:-lo}"
MARKOV_INTENSITY="${2:-5}"
DURATION="${3:-6000}"
SCENARIO="${4:-markov}"

# 帮助信息
if [[ "$1" == "--help" ]] || [[ "$1" == "-h" ]]; then
    echo "用法: $0 [接口] [激烈程度] [时长] [场景]"
    echo ""
    echo "功能: 接管网卡的上行和下行流量，动态调整带宽限制，模拟网络拥塞"
    echo "      脚本不产生流量，请自行产生网络活动（浏览网页、下载、看视频等）"
    echo ""
    echo "位置参数:"
    echo "  接口       网络接口名 (默认: lo)"
    echo "  激烈程度   马尔可夫强度 1-10 (默认: 5)"
    echo "  时长       持续秒数 (默认: 6000)"
    echo "  场景       测试场景 (默认: markov)"
    echo ""
    echo "场景选项:"
    echo "  markov        - 马尔可夫随机场景（推荐）"
    echo "  progressive   - 渐进式拥塞"
    echo "  burst         - 突发冲击"
    echo "  oscillation   - 周期性波动"
    echo "  bandwidth_drop- 带宽下降"
    echo "  incast        - 微突发"
    echo ""
    echo "示例:"
    echo "  sudo $0 wlp6s0 7 60 markov"
    exit 0
fi

# 验证激烈程度是数字
if ! [[ "$MARKOV_INTENSITY" =~ ^[0-9]+$ ]]; then
    echo -e "${RED}错误: 激烈程度必须是数字 (1-10)，收到: $MARKOV_INTENSITY${NC}" >&2
    exit 1
fi

# 默认瓶颈带宽（降低到 2Mbps，更容易触发拥塞）
DEFAULT_BOTTLENECK_KBIT=2000

# =============================================================================
# 显示实时状态（预定义场景用）
# =============================================================================
show_causal_status() {
    local scenario="$1"
    local phase="$2"
    local phase_desc="$3"
    local load_percent="$4"
    local bottleneck_kbit="$5"
    local elapsed="$6"
    local remaining="$7"

    # 获取队列统计（仅上行）
    local egress_stats
    egress_stats=$(get_queue_stats "$INTERFACE")

    # 解析统计数据（包含 DSCP 统计）
    local backlog_bytes backlog_pkts drops overlimits high_pkts high_drops low_pkts low_drops
    IFS=':' read -r backlog_bytes backlog_pkts drops overlimits high_pkts high_drops low_pkts low_drops <<< "$egress_stats"

    # 计算队列延迟
    local queue_delay_us
    queue_delay_us=$(calc_queue_delay_us "$backlog_bytes" "$bottleneck_kbit")
    local queue_delay_ms=$((queue_delay_us / 1000))

    # 计算实际发送率
    local send_rate=$((bottleneck_kbit * load_percent / 100))

    # 清屏并显示
    clear

    echo "╔══════════════════════════════════════════════════════════════════════╗"
    echo "║         NetPredictor - 因果模式网络模拟器 [上行限速]                 ║"
    echo "╠══════════════════════════════════════════════════════════════════════╣"
    printf "║ 场景: %-20s  接口: %-30s ║\n" "$scenario" "$INTERFACE"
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

    # DSCP 优先级队列统计（如果启用）
    if [ "$high_pkts" -gt 0 ] || [ "$low_pkts" -gt 0 ]; then
        echo "╠══════════════════════════════════════════════════════════════════════╣"
        echo "║                    DSCP 优先级队列统计                                ║"
        echo "╠══════════════════════════════════════════════════════════════════════╣"

        local total_pkts=$((high_pkts + low_pkts))
        local qos_ratio=0
        [ "$total_pkts" -gt 0 ] && qos_ratio=$((high_pkts * 100 / total_pkts))

        printf "║ 高优先级 (EF/CS7): %8d 包  丢弃: %6d                          ║\n" "$high_pkts" "$high_drops"
        printf "║ 低优先级 (BE):     %8d 包  丢弃: %6d                          ║\n" "$low_pkts" "$low_drops"
        printf "║ QoS 生效率:        %3d%%                                              ║\n" "$qos_ratio"
    fi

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
# 显示马尔可夫模式实时状态
# =============================================================================
show_markov_causal_status() {
    local state_name="$1"
    local state_desc="$2"
    local state_progress="$3"
    local load_percent="$4"
    local bottleneck_kbit="$5"
    local bw_factor="$6"
    local elapsed="$7"
    local remaining="$8"
    local intensity="$9"
    local transition_count="${10}"

    # 获取队列统计（仅上行）
    local egress_stats
    egress_stats=$(get_queue_stats "$INTERFACE")

    # 解析统计数据（包含 DSCP 统计）
    local backlog_bytes backlog_pkts drops overlimits high_pkts high_drops low_pkts low_drops
    IFS=':' read -r backlog_bytes backlog_pkts drops overlimits high_pkts high_drops low_pkts low_drops <<< "$egress_stats"

    # 计算有效瓶颈带宽
    local effective_bw=$((bottleneck_kbit * bw_factor / 100))

    # 计算队列延迟
    local queue_delay_us
    queue_delay_us=$(calc_queue_delay_us "$backlog_bytes" "$effective_bw")
    local queue_delay_ms=$((queue_delay_us / 1000))

    # 计算实际发送率
    local send_rate=$((bottleneck_kbit * load_percent / 100))

    # 计算等效负载（考虑带宽因子）
    local effective_load=$load_percent
    if [ "$bw_factor" -lt 100 ] && [ "$bw_factor" -gt 0 ]; then
        effective_load=$((load_percent * 100 / bw_factor))
    fi

    # 清屏并显示
    clear

    echo "╔══════════════════════════════════════════════════════════════════════╗"
    echo "║       NetPredictor - 因果马尔可夫模拟器 [上行限速]                   ║"
    echo "╠══════════════════════════════════════════════════════════════════════╣"
    printf "║ 激烈程度: %-3d    状态转移: %-4d 次    接口: %-10s             ║\n" "$intensity" "$transition_count" "$INTERFACE"
    printf "║ 时间: %3d秒 / %3d秒          剩余: %3d秒                            ║\n" "$elapsed" "$DURATION" "$remaining"
    echo "╠══════════════════════════════════════════════════════════════════════╣"

    # 状态进度条
    local progress_bar=""
    local filled=$((state_progress / 10))
    for ((i=0; i<10; i++)); do
        if [ $i -lt $filled ]; then
            progress_bar="${progress_bar}█"
        else
            progress_bar="${progress_bar}░"
        fi
    done

    printf "║ 状态: %-18s [%s] %3d%%                       ║\n" "$state_desc" "$progress_bar" "$state_progress"
    echo "╠══════════════════════════════════════════════════════════════════════╣"
    echo "║                         因果链状态                                    ║"
    echo "╠══════════════════════════════════════════════════════════════════════╣"

    # 负载可视化
    local load_bar=""
    if [ "$effective_load" -lt 80 ]; then
        load_bar="${GREEN}▓▓▓▓${NC}░░░░░░"
    elif [ "$effective_load" -lt 100 ]; then
        load_bar="${YELLOW}▓▓▓▓▓▓▓${NC}░░░"
    elif [ "$effective_load" -lt 150 ]; then
        load_bar="${YELLOW}▓▓▓▓▓▓▓▓▓${NC}░"
    else
        load_bar="${RED}▓▓▓▓▓▓▓▓▓▓${NC}"
    fi

    # 队列可视化
    local queue_fill=$((backlog_pkts * 10 / 50))
    [ "$queue_fill" -gt 10 ] && queue_fill=10
    local queue_bar=""
    for ((i=0; i<10; i++)); do
        if [ $i -lt $queue_fill ]; then
            queue_bar="${queue_bar}▓"
        else
            queue_bar="${queue_bar}░"
        fi
    done

    printf "║  目标负载: %3d%%   实际发送: %6d kbps                            ║\n" "$load_percent" "$send_rate"
    
    # 如果带宽因子不是100%，显示带宽调整信息
    if [ "$bw_factor" -ne 100 ]; then
        printf "║  带宽因子: %3d%%   等效负载: %3d%%   ${YELLOW}(链路降级中)${NC}                  ║\n" "$bw_factor" "$effective_load"
    fi

    echo -e "║  到达率: [${load_bar}]                                               ║"
    printf "║  服务率: %6d kbps  (有效瓶颈: %6d kbps)                       ║\n" "$bottleneck_kbit" "$effective_bw"
    printf "║  队列:   %6d 包    [%s]  积压: %d 字节                   ║\n" "$backlog_pkts" "$queue_bar" "$backlog_bytes"
    printf "║  排队延迟: %4d ms     丢包: %d 包     超限: %d 次                  ║\n" "$queue_delay_ms" "$drops" "$overlimits"

    # DSCP 优先级队列统计（如果启用）
    if [ "$high_pkts" -gt 0 ] || [ "$low_pkts" -gt 0 ]; then
        echo "╠══════════════════════════════════════════════════════════════════════╣"
        echo "║                    DSCP 优先级队列统计                                ║"
        echo "╠══════════════════════════════════════════════════════════════════════╣"

        local total_pkts=$((high_pkts + low_pkts))
        local qos_ratio=0
        [ "$total_pkts" -gt 0 ] && qos_ratio=$((high_pkts * 100 / total_pkts))

        printf "║ 高优先级 (EF/CS7): %8d 包  丢弃: %6d                          ║\n" "$high_pkts" "$high_drops"
        printf "║ 低优先级 (BE):     %8d 包  丢弃: %6d                          ║\n" "$low_pkts" "$low_drops"
        printf "║ QoS 生效率:        %3d%%                                              ║\n" "$qos_ratio"
    fi

    echo "╠══════════════════════════════════════════════════════════════════════╣"

    # 状态指示器
    local status_msg=""
    if [ "$effective_load" -lt 80 ]; then
        status_msg="${GREEN}[正常] 队列空闲，无拥塞风险${NC}"
    elif [ "$effective_load" -lt 100 ]; then
        status_msg="${YELLOW}[预警] 队列开始堆积，RTT 上升中${NC}"
    elif [ "$effective_load" -lt 150 ]; then
        status_msg="${YELLOW}[拥塞] 队列持续增长，即将丢包${NC}"
    else
        status_msg="${RED}[严重] 队列溢出，正在丢包!${NC}"
    fi

    echo -e "║  状态: $status_msg"
    echo "╚══════════════════════════════════════════════════════════════════════╝"

    # 因果链解释
    echo ""
    local cmp_symbol="≤"
    [ $effective_load -ge 100 ] && cmp_symbol=">"
    echo "因果链: 到达率(${send_rate}kbps) $cmp_symbol 服务率(${effective_bw}kbps)"
    echo "        → 队列$([ $backlog_pkts -gt 10 ] && echo '堆积' || echo '空闲') → RTT$([ $queue_delay_ms -gt 10 ] && echo '上升' || echo '正常') → $([ $drops -gt 0 ] && echo '丢包!' || echo '无丢包')"
}

# =============================================================================
# 运行马尔可夫因果场景
# =============================================================================
run_markov_causal_scenario() {
    local scenario_duration="$1"
    local intensity="$2"

    # 加载马尔可夫模块
    source "$SCRIPT_DIR/netsim/causal_markov_engine.sh"

    echo "场景: 马尔可夫因果模拟 (激烈程度: $intensity)"
    echo "瓶颈带宽: ${DEFAULT_BOTTLENECK_KBIT} kbit/s"
    echo "限速模式: 仅上行 (egress)"
    echo ""

    # 设置上行限速（仅 egress）
    parse_queue_config "$QUEUE_WIFI_CONGESTED"
    echo "正在配置队列..."
    echo "  上行: tc htb/police (出站流量)"
    setup_queue_htb "$INTERFACE" "$QUEUE_WIFI_CONGESTED"

    echo ""
    echo -e "${CYAN}════════════════════════════════════════════════════════════════${NC}"
    echo -e "${CYAN}  已接管 $INTERFACE 的上行流量${NC}"
    echo -e "${CYAN}  请自行产生网络流量（浏览网页、下载/上传文件、看视频等）${NC}"
    echo -e "${CYAN}════════════════════════════════════════════════════════════════${NC}"
    echo ""
    sleep 2

    # 初始化马尔可夫引擎
    init_causal_markov_engine "$intensity"

    local start_time=$(date +%s)

    # 隐藏光标
    tput civis 2>/dev/null || true

    # 主循环
    while true; do
        local now=$(date +%s)
        local elapsed=$((now - start_time))
        local remaining=$((scenario_duration - elapsed))

        if [ $elapsed -ge $scenario_duration ]; then
            break
        fi

        # 更新马尔可夫引擎
        update_causal_markov_engine

        # 获取当前状态信息
        local state_info=$(get_causal_markov_state_info)
        IFS=':' read -r current_state state_elapsed state_remaining state_desc <<< "$state_info"

        # 获取状态进度
        local state_progress=$(get_causal_state_progress)

        # 获取负载信息
        local load_info=$(get_causal_load_info)
        IFS=':' read -r current_load bw_factor <<< "$load_info"

        # 动态调整带宽限制（仅上行）
        local effective_bw=$DEFAULT_BOTTLENECK_KBIT
        if [ "$bw_factor" -ne 100 ]; then
            effective_bw=$((DEFAULT_BOTTLENECK_KBIT * bw_factor / 100))
        fi

        adjust_bandwidth "$INTERFACE" "$effective_bw"

        # 显示状态
        show_markov_causal_status \
            "$current_state" \
            "$state_desc" \
            "$state_progress" \
            "$current_load" \
            "$DEFAULT_BOTTLENECK_KBIT" \
            "$bw_factor" \
            "$elapsed" \
            "$remaining" \
            "$CAUSAL_MARKOV_INTENSITY" \
            "$CAUSAL_MARKOV_TRANSITION_COUNT"

        sleep 0.3
    done

    tput cnorm 2>/dev/null || true

    # 打印统计报告
    print_causal_markov_report
}

# =============================================================================
# 运行预定义场景
# =============================================================================
run_predefined_scenario() {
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
    echo "限速模式: 仅上行 (egress)"
    echo ""

    # 设置上行限速（仅 egress）
    echo "正在配置队列..."
    echo "  上行: tc htb/police (出站流量)"
    setup_queue_htb "$INTERFACE" "$bottleneck_config"

    echo ""
    echo -e "${CYAN}════════════════════════════════════════════════════════════════${NC}"
    echo -e "${CYAN}  已接管 $INTERFACE 的上行流量${NC}"
    echo -e "${CYAN}  请自行产生网络流量（浏览网页、下载/上传文件、看视频等）${NC}"
    echo -e "${CYAN}════════════════════════════════════════════════════════════════${NC}"
    echo ""
    sleep 2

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

        # 阶段切换时调整带宽
        if [ $target_phase -ne $current_phase ]; then
            current_phase=$target_phase

            # 解析新阶段
            parse_causal_phase "${phases_ref[$current_phase]}"

            # 根据负载百分比计算等效带宽限制
            # 例如：负载 150% 时，带宽限制为基准的 67%（模拟过载）
            local effective_bw=$bottleneck_kbit
            if [ "$PHASE_LOAD" -gt 100 ]; then
                effective_bw=$((bottleneck_kbit * 100 / PHASE_LOAD))
            fi

            # 调整上行带宽
            adjust_bandwidth "$INTERFACE" "$effective_bw"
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

# =============================================================================
# 清理函数
# =============================================================================
cleanup_causal() {
    tput cnorm 2>/dev/null || true

    echo ""
    echo -e "${YELLOW}正在清理...${NC}"

    # 获取最终统计（在清理前获取，仅上行）
    local egress_stats
    egress_stats=$(get_queue_stats "$INTERFACE" 2>/dev/null || echo "0:0:0:0")
    
    local final_drops
    IFS=':' read -r _ _ final_drops _ <<< "$egress_stats"

    # 清理队列配置（仅上行）
    cleanup_queue "$INTERFACE"

    echo ""
    echo "════════════════════════════════════════════════════════════════"
    echo "                        因果模拟完成"
    echo "════════════════════════════════════════════════════════════════"
    echo "  场景: $SCENARIO"
    echo "  接口: $INTERFACE"
    echo "  限速模式: 仅上行 (egress)"
    echo "  总丢包: $final_drops 包"
    echo ""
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

    echo "NetPredictor 因果网络模拟器"
    echo "接口: $INTERFACE"

    # 验证场景
    case "$SCENARIO" in
        progressive|burst|oscillation|bandwidth_drop|incast|markov)
            ;;
        *)
            echo -e "${RED}未知场景: $SCENARIO${NC}"
            echo ""
            echo "可用场景:"
            echo "  progressive   - 渐进式拥塞（有明显预警窗口）"
            echo "  burst         - 突发冲击（快速响应测试）"
            echo "  oscillation   - 周期性波动（锯齿形RTT）"
            echo "  bandwidth_drop- 带宽下降（路由/链路变化）"
            echo "  incast        - 微突发（数据中心场景）"
            echo "  markov        - 马尔可夫随机场景（状态机驱动的因果模拟）"
            exit 1
            ;;
    esac

    trap cleanup_causal EXIT INT TERM

    # 初始化
    init_netsim_dir

    # 根据场景类型运行
    if [ "$SCENARIO" = "markov" ]; then
        run_markov_causal_scenario "$DURATION" "$MARKOV_INTENSITY"
    else
        run_predefined_scenario
    fi
}

main "$@"

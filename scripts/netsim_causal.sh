#!/bin/bash
# =============================================================================
# 网络模拟器 - 因果模式 (Causal Mode)
# =============================================================================
#
# 兼容旧调用：
#   sudo ./scripts/netsim_causal.sh [接口] [激烈程度] [时长] [场景]
#
# 新增长参数：
#   --scenario NAME  --duration SEC  --intensity N
#   --quiet          --csv PATH      --label NAME
# =============================================================================

set -e

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
source "$SCRIPT_DIR/netsim/config.sh"
source "$SCRIPT_DIR/netsim/queue.sh"
source "$SCRIPT_DIR/netsim/causal_scenarios.sh"

INTERFACE="lo"
MARKOV_INTENSITY="5"
DURATION="6000"
SCENARIO="markov"
QUIET=0
CSV_FILE=""
RUN_LABEL=""
DURATION_EXPLICIT=0
FINAL_DROPS=0
CURRENT_EFFECTIVE_BW=0
CURRENT_LOAD_PERCENT=0
CURRENT_PHASE_DESC=""
CURRENT_PHASE_INDEX="0/0"

print_help() {
    cat <<HELP
用法:
  $0 [接口] [激烈程度] [时长] [场景]
  $0 [--interface IFACE] [--intensity N] [--duration SEC] [--scenario NAME] [--quiet] [--csv PATH] [--label NAME]

功能:
  接管网卡上行流量，动态调整带宽限制，模拟因果拥塞。
  脚本本身不产生流量，需要配合 iperf3 或真实业务流量。

位置参数（兼容旧版本）:
  接口       网络接口名 (默认: lo)
  激烈程度   马尔可夫强度 1-10 (默认: 5)
  时长       持续秒数 (默认: 6000)
  场景       测试场景 (默认: markov)

长参数:
  --interface IFACE  指定网络接口
  --intensity N      指定马尔可夫强度
  --duration SEC     指定时长
  --scenario NAME    指定场景
  --quiet            安静模式（单行输出，不清屏）
  --csv PATH         每秒导出队列统计 CSV
  --label NAME       输出标签（写入 CSV）

场景:
HELP
    list_causal_scenarios
    cat <<HELP

示例:
  sudo $0 eth0 5 60 markov
  sudo $0 --interface eth0 --scenario demo_predictive --duration 70 --quiet --csv /tmp/demo.csv
HELP
}

parse_args() {
    local positional=()

    while [ $# -gt 0 ]; do
        case "$1" in
            -h|--help)
                print_help
                exit 0
                ;;
            --interface)
                INTERFACE="$2"
                shift 2
                ;;
            --scenario)
                SCENARIO="$2"
                shift 2
                ;;
            --duration)
                DURATION="$2"
                DURATION_EXPLICIT=1
                shift 2
                ;;
            --intensity)
                MARKOV_INTENSITY="$2"
                shift 2
                ;;
            --quiet)
                QUIET=1
                shift
                ;;
            --csv)
                CSV_FILE="$2"
                shift 2
                ;;
            --label)
                RUN_LABEL="$2"
                shift 2
                ;;
            --*)
                echo -e "${RED}未知参数: $1${NC}" >&2
                exit 1
                ;;
            *)
                positional+=("$1")
                shift
                ;;
        esac
    done

    if [ ${#positional[@]} -ge 1 ]; then
        INTERFACE="${positional[0]}"
    fi
    if [ ${#positional[@]} -ge 2 ]; then
        MARKOV_INTENSITY="${positional[1]}"
    fi
    if [ ${#positional[@]} -ge 3 ]; then
        DURATION="${positional[2]}"
        DURATION_EXPLICIT=1
    fi
    if [ ${#positional[@]} -ge 4 ]; then
        SCENARIO="${positional[3]}"
    fi

    if ! [[ "$MARKOV_INTENSITY" =~ ^[0-9]+$ ]]; then
        echo -e "${RED}错误: 激烈程度必须是数字 (1-10)，收到: $MARKOV_INTENSITY${NC}" >&2
        exit 1
    fi
    if ! [[ "$DURATION" =~ ^[0-9]+$ ]]; then
        echo -e "${RED}错误: 时长必须是数字秒数，收到: $DURATION${NC}" >&2
        exit 1
    fi

    if [ "$DURATION_EXPLICIT" -eq 0 ]; then
        local scenario_default
        scenario_default=$(get_causal_default_duration "$SCENARIO")
        if [ "$scenario_default" -gt 0 ]; then
            DURATION="$scenario_default"
        fi
    fi
}

init_csv() {
    if [ -z "$CSV_FILE" ]; then
        return
    fi

    mkdir -p "$(dirname "$CSV_FILE")"
    cat > "$CSV_FILE" <<CSV
label,timestamp,elapsed,scenario,phase_index,phase_desc,load_percent,effective_bw_kbit,backlog_bytes,backlog_pkts,drops,overlimits,high_pkts,high_drops,low_pkts,low_drops
CSV
}

append_csv_row() {
    local elapsed="$1"
    local phase_index="$2"
    local phase_desc="$3"
    local load_percent="$4"
    local effective_bw="$5"
    local stats_line="$6"

    [ -z "$CSV_FILE" ] && return

    local ts
    ts=$(date +%s)
    local backlog_bytes backlog_pkts drops overlimits high_pkts high_drops low_pkts low_drops
    IFS=':' read -r backlog_bytes backlog_pkts drops overlimits high_pkts high_drops low_pkts low_drops <<< "$stats_line"

    printf '%s,%s,%s,%s,%s,%s,%s,%s,%s,%s,%s,%s,%s,%s,%s,%s\n' \
        "${RUN_LABEL:-default}" "$ts" "$elapsed" "$SCENARIO" "$phase_index" "$phase_desc" \
        "$load_percent" "$effective_bw" "$backlog_bytes" "$backlog_pkts" "$drops" "$overlimits" \
        "$high_pkts" "$high_drops" "$low_pkts" "$low_drops" >> "$CSV_FILE"
}

format_quiet_line() {
    local elapsed="$1"
    local remaining="$2"
    local phase_desc="$3"
    local load_percent="$4"
    local effective_bw="$5"
    local stats_line="$6"

    local backlog_bytes backlog_pkts drops overlimits high_pkts high_drops low_pkts low_drops
    IFS=':' read -r backlog_bytes backlog_pkts drops overlimits high_pkts high_drops low_pkts low_drops <<< "$stats_line"

    printf '\r[%s] %3ss/%3ss | %-18s | load=%3s%% | bw=%5skbit | q=%4sp | drop=%-6s | ovl=%-6s | hi=%-7s' \
        "$SCENARIO" "$elapsed" "$remaining" "$phase_desc" "$load_percent" "$effective_bw" \
        "$backlog_pkts" "$drops" "$overlimits" "$high_pkts"
}

render_predefined_status() {
    local phase_index="$1"
    local phase_desc="$2"
    local load_percent="$3"
    local bottleneck_kbit="$4"
    local elapsed="$5"
    local remaining="$6"
    local effective_bw="$7"

    local egress_stats
    egress_stats=$(get_queue_stats "$INTERFACE")

    CURRENT_EFFECTIVE_BW="$effective_bw"
    CURRENT_LOAD_PERCENT="$load_percent"
    CURRENT_PHASE_DESC="$phase_desc"
    CURRENT_PHASE_INDEX="$phase_index"

    append_csv_row "$elapsed" "$phase_index" "$phase_desc" "$load_percent" "$effective_bw" "$egress_stats"

    if [ "$QUIET" -eq 1 ]; then
        format_quiet_line "$elapsed" "$remaining" "$phase_desc" "$load_percent" "$effective_bw" "$egress_stats"
        return
    fi

    local backlog_bytes backlog_pkts drops overlimits high_pkts high_drops low_pkts low_drops
    IFS=':' read -r backlog_bytes backlog_pkts drops overlimits high_pkts high_drops low_pkts low_drops <<< "$egress_stats"
    local queue_delay_us queue_delay_ms send_rate total_pkts qos_ratio queue_fill queue_bar status_msg
    queue_delay_us=$(calc_queue_delay_us "$backlog_bytes" "$effective_bw")
    queue_delay_ms=$((queue_delay_us / 1000))
    send_rate=$((bottleneck_kbit * load_percent / 100))

    clear
    echo "╔══════════════════════════════════════════════════════════════════════╗"
    echo "║         NetPredictor - 因果模式网络模拟器 [上行限速]                 ║"
    echo "╠══════════════════════════════════════════════════════════════════════╣"
    printf "║ 场景: %-20s  接口: %-30s ║\n" "$SCENARIO" "$INTERFACE"
    printf "║ 时间: %3d秒 / %3d秒          剩余: %3d秒                            ║\n" "$elapsed" "$DURATION" "$remaining"
    echo "╠══════════════════════════════════════════════════════════════════════╣"
    printf "║ 当前阶段: %-58s ║\n" "$phase_desc"
    echo "╠══════════════════════════════════════════════════════════════════════╣"
    printf "║  到达率: %6d kbps  负载: %3d%%                                   ║\n" "$send_rate" "$load_percent"
    printf "║  服务率: %6d kbps  (有效瓶颈: %6d kbps)                       ║\n" "$bottleneck_kbit" "$effective_bw"
    printf "║  队列:   %6d 包     积压: %-10d 字节                           ║\n" "$backlog_pkts" "$backlog_bytes"
    printf "║  排队延迟: %4d ms     丢包: %-6d   超限: %-6d                   ║\n" "$queue_delay_ms" "$drops" "$overlimits"

    if [ "$high_pkts" -gt 0 ] || [ "$low_pkts" -gt 0 ]; then
        total_pkts=$((high_pkts + low_pkts))
        qos_ratio=0
        [ "$total_pkts" -gt 0 ] && qos_ratio=$((high_pkts * 100 / total_pkts))
        echo "╠══════════════════════════════════════════════════════════════════════╣"
        printf "║ 高优先级(EF/CS7): %8d 包  丢弃: %6d                          ║\n" "$high_pkts" "$high_drops"
        printf "║ 低优先级(BE):     %8d 包  丢弃: %6d                          ║\n" "$low_pkts" "$low_drops"
        printf "║ QoS 生效率:       %3d%%                                              ║\n" "$qos_ratio"
    fi

    if [ "$load_percent" -lt 80 ]; then
        status_msg="[正常] 队列空闲，无拥塞风险"
    elif [ "$load_percent" -lt 100 ]; then
        status_msg="[预警] 队列开始堆积，RTT 上升中"
    elif [ "$load_percent" -lt 130 ]; then
        status_msg="[拥塞] 队列持续增长，即将丢包"
    else
        status_msg="[严重] 队列溢出，正在丢包!"
    fi

    echo "╠══════════════════════════════════════════════════════════════════════╣"
    printf "║ 状态: %-60s ║\n" "$status_msg"
    echo "╚══════════════════════════════════════════════════════════════════════╝"
}

render_markov_status() {
    local state_desc="$1"
    local state_progress="$2"
    local load_percent="$3"
    local bottleneck_kbit="$4"
    local bw_factor="$5"
    local elapsed="$6"
    local remaining="$7"
    local intensity="$8"
    local transition_count="$9"

    local effective_bw=$((bottleneck_kbit * bw_factor / 100))
    [ "$effective_bw" -le 0 ] && effective_bw=1
    local egress_stats
    egress_stats=$(get_queue_stats "$INTERFACE")

    CURRENT_EFFECTIVE_BW="$effective_bw"
    CURRENT_LOAD_PERCENT="$load_percent"
    CURRENT_PHASE_DESC="$state_desc"
    CURRENT_PHASE_INDEX="$transition_count"

    append_csv_row "$elapsed" "$transition_count" "$state_desc" "$load_percent" "$effective_bw" "$egress_stats"

    if [ "$QUIET" -eq 1 ]; then
        format_quiet_line "$elapsed" "$remaining" "$state_desc" "$load_percent" "$effective_bw" "$egress_stats"
        return
    fi

    local backlog_bytes backlog_pkts drops overlimits high_pkts high_drops low_pkts low_drops
    IFS=':' read -r backlog_bytes backlog_pkts drops overlimits high_pkts high_drops low_pkts low_drops <<< "$egress_stats"
    local queue_delay_us queue_delay_ms
    queue_delay_us=$(calc_queue_delay_us "$backlog_bytes" "$effective_bw")
    queue_delay_ms=$((queue_delay_us / 1000))

    clear
    echo "╔══════════════════════════════════════════════════════════════════════╗"
    echo "║       NetPredictor - 因果马尔可夫模拟器 [上行限速]                   ║"
    echo "╠══════════════════════════════════════════════════════════════════════╣"
    printf "║ 激烈程度: %-3d    状态转移: %-4d 次    接口: %-10s             ║\n" "$intensity" "$transition_count" "$INTERFACE"
    printf "║ 时间: %3d秒 / %3d秒          剩余: %3d秒                            ║\n" "$elapsed" "$DURATION" "$remaining"
    echo "╠══════════════════════════════════════════════════════════════════════╣"
    printf "║ 状态: %-18s  进度: %3d%%                                         ║\n" "$state_desc" "$state_progress"
    printf "║ 目标负载: %3d%%   有效瓶颈: %6d kbps                             ║\n" "$load_percent" "$effective_bw"
    printf "║ 队列:   %6d 包     积压: %-10d 字节                           ║\n" "$backlog_pkts" "$backlog_bytes"
    printf "║ 排队延迟: %4d ms     丢包: %-6d   超限: %-6d                   ║\n" "$queue_delay_ms" "$drops" "$overlimits"
    echo "╚══════════════════════════════════════════════════════════════════════╝"
}

announce_start() {
    local title="$1"
    local bottleneck_kbit="$2"
    local queue_limit="$3"

    echo "场景: $title"
    echo "接口: $INTERFACE"
    echo "时长: $DURATION 秒"
    echo "瓶颈带宽: ${bottleneck_kbit} kbit/s"
    [ -n "$queue_limit" ] && echo "队列深度: ${queue_limit} 包"
    echo "限速模式: 仅上行 (egress)"
    [ "$QUIET" -eq 1 ] && echo "输出模式: quiet"
    [ -n "$CSV_FILE" ] && echo "CSV 输出: $CSV_FILE"
    echo ""
    echo "正在配置队列..."
    setup_queue_htb "$INTERFACE" "$1" >/dev/null 2>&1
}

setup_and_announce() {
    local config="$1"
    local title="$2"

    parse_queue_config "$config"
    echo "场景: $title"
    echo "接口: $INTERFACE"
    echo "时长: $DURATION 秒"
    echo "瓶颈带宽: ${Q_RATE} kbit/s"
    echo "队列深度: ${Q_LIMIT} 包"
    echo "限速模式: 仅上行 (egress)"
    [ "$QUIET" -eq 1 ] && echo "输出模式: quiet"
    [ -n "$CSV_FILE" ] && echo "CSV 输出: $CSV_FILE"
    echo ""
    echo "正在配置队列..."
    echo "  上行: tc htb/police (出站流量)"
    setup_queue_htb "$INTERFACE" "$config"
    echo ""
    echo -e "${CYAN}════════════════════════════════════════════════════════════════${NC}"
    echo -e "${CYAN}  已接管 $INTERFACE 的上行流量${NC}"
    echo -e "${CYAN}  请自行产生网络流量（浏览网页、下载/上传文件、看视频等）${NC}"
    echo -e "${CYAN}════════════════════════════════════════════════════════════════${NC}"
    echo ""
    sleep 2
}

run_markov_causal_scenario() {
    local scenario_duration="$1"
    local intensity="$2"
    local bottleneck_kbit

    source "$SCRIPT_DIR/netsim/causal_markov_engine.sh"
    setup_and_announce "$QUEUE_WIFI_CONGESTED" "马尔可夫因果模拟"
    parse_queue_config "$QUEUE_WIFI_CONGESTED"
    bottleneck_kbit="$Q_RATE"

    init_causal_markov_engine "$intensity"

    local start_time last_reported
    start_time=$(date +%s)
    last_reported=-1
    [ "$QUIET" -eq 0 ] && tput civis 2>/dev/null || true

    while true; do
        local now elapsed remaining
        now=$(date +%s)
        elapsed=$((now - start_time))
        remaining=$((scenario_duration - elapsed))

        [ "$elapsed" -ge "$scenario_duration" ] && break

        update_causal_markov_engine

        local state_info state_progress load_info current_state state_desc current_load bw_factor effective_bw
        state_info=$(get_causal_markov_state_info)
        IFS=':' read -r current_state _ _ state_desc <<< "$state_info"
        state_progress=$(get_causal_state_progress)
        load_info=$(get_causal_load_info)
        IFS=':' read -r current_load bw_factor <<< "$load_info"

        effective_bw=$bottleneck_kbit
        if [ "$bw_factor" -ne 100 ]; then
            effective_bw=$((bottleneck_kbit * bw_factor / 100))
        fi
        adjust_bandwidth "$INTERFACE" "$effective_bw"

        if [ "$QUIET" -eq 1 ]; then
            if [ "$elapsed" -ne "$last_reported" ]; then
                render_markov_status "$state_desc" "$state_progress" "$current_load" "$bottleneck_kbit" "$bw_factor" "$elapsed" "$remaining" "$CAUSAL_MARKOV_INTENSITY" "$CAUSAL_MARKOV_TRANSITION_COUNT"
                last_reported="$elapsed"
            fi
        else
            render_markov_status "$state_desc" "$state_progress" "$current_load" "$bottleneck_kbit" "$bw_factor" "$elapsed" "$remaining" "$CAUSAL_MARKOV_INTENSITY" "$CAUSAL_MARKOV_TRANSITION_COUNT"
        fi

        sleep 0.3
    done

    [ "$QUIET" -eq 0 ] && tput cnorm 2>/dev/null || true
    [ "$QUIET" -eq 1 ] && echo ""
    print_causal_markov_report
}

run_predefined_scenario() {
    local bottleneck_config="" phases_name=""
    while IFS= read -r line; do
        case "$line" in
            bottleneck:*) bottleneck_config="${line#bottleneck:}" ;;
            phases:*)     phases_name="${line#phases:}" ;;
        esac
    done < <(get_causal_scenario "$SCENARIO")

    parse_queue_config "$bottleneck_config"
    local bottleneck_kbit="$Q_RATE"
    setup_and_announce "$bottleneck_config" "$SCENARIO"

    local -n phases_ref="$phases_name"
    local total_phases=${#phases_ref[@]}
    local total_phase_time=0
    local config
    for config in "${phases_ref[@]}"; do
        IFS=':' read -r _ dur _ <<< "$config"
        total_phase_time=$((total_phase_time + dur))
    done

    local scale=1
    if [ "$total_phase_time" -gt 0 ] && [ "$total_phase_time" -ne "$DURATION" ]; then
        scale=$((DURATION * 100 / total_phase_time))
    fi

    local start_time current_phase last_reported
    start_time=$(date +%s)
    current_phase=0
    last_reported=-1
    [ "$QUIET" -eq 0 ] && tput civis 2>/dev/null || true

    while true; do
        local now elapsed remaining
        now=$(date +%s)
        elapsed=$((now - start_time))
        remaining=$((DURATION - elapsed))
        [ "$elapsed" -ge "$DURATION" ] && break

        local acc=0 target_phase=0 i
        for ((i=0; i<total_phases; i++)); do
            IFS=':' read -r _ dur _ <<< "${phases_ref[$i]}"
            local scaled_dur=$((dur * scale / 100))
            [ "$scaled_dur" -lt 1 ] && scaled_dur=1
            acc=$((acc + scaled_dur))
            if [ "$elapsed" -lt "$acc" ]; then
                target_phase=$i
                break
            fi
            target_phase=$i
        done

        if [ "$target_phase" -ne "$current_phase" ]; then
            current_phase=$target_phase
        fi

        parse_causal_phase "${phases_ref[$current_phase]}"

        local effective_bw="$bottleneck_kbit"
        if [ "$PHASE_LOAD" -gt 100 ]; then
            effective_bw=$((bottleneck_kbit * 100 / PHASE_LOAD))
        fi
        adjust_bandwidth "$INTERFACE" "$effective_bw"

        if [ "$QUIET" -eq 1 ]; then
            if [ "$elapsed" -ne "$last_reported" ]; then
                render_predefined_status "$((current_phase + 1))/$total_phases" "$PHASE_DESC" "$PHASE_LOAD" "$bottleneck_kbit" "$elapsed" "$remaining" "$effective_bw"
                last_reported="$elapsed"
            fi
        else
            render_predefined_status "$((current_phase + 1))/$total_phases" "$PHASE_DESC" "$PHASE_LOAD" "$bottleneck_kbit" "$elapsed" "$remaining" "$effective_bw"
        fi

        sleep 0.5
    done

    [ "$QUIET" -eq 0 ] && tput cnorm 2>/dev/null || true
    [ "$QUIET" -eq 1 ] && echo ""
}

cleanup_causal() {
    [ "$QUIET" -eq 0 ] && tput cnorm 2>/dev/null || true

    local egress_stats
    egress_stats=$(get_queue_stats "$INTERFACE" 2>/dev/null || echo "0:0:0:0:0:0:0:0")
    IFS=':' read -r _ _ FINAL_DROPS _ _ _ _ _ <<< "$egress_stats"
    cleanup_queue "$INTERFACE"

    echo ""
    echo "════════════════════════════════════════════════════════════════"
    echo "                        因果模拟完成"
    echo "════════════════════════════════════════════════════════════════"
    echo "  场景: $SCENARIO"
    echo "  接口: $INTERFACE"
    echo "  限速模式: 仅上行 (egress)"
    echo "  总丢包: $FINAL_DROPS 包"
    [ -n "$CSV_FILE" ] && echo "  CSV: $CSV_FILE"
    echo "════════════════════════════════════════════════════════════════"
}

main() {
    parse_args "$@"

    if [ -n "${NETSIM_RUN_ID:-}" ]; then
        set_netsim_run_id "$NETSIM_RUN_ID"
    else
        set_netsim_run_id "causal_${SCENARIO}_$(date +%Y%m%d_%H%M%S)_$$"
    fi

    if [ "$EUID" -ne 0 ]; then
        echo -e "${RED}请使用 sudo 运行此脚本${NC}"
        exit 1
    fi

    case "$SCENARIO" in
        progressive|burst|oscillation|bandwidth_drop|incast|markov|demo_predictive|demo_qos|demo_defense)
            ;;
        *)
            echo -e "${RED}未知场景: $SCENARIO${NC}"
            echo ""
            list_causal_scenarios
            exit 1
            ;;
    esac

    init_netsim_dir
    init_csv
    trap cleanup_causal EXIT INT TERM

    echo "NetPredictor 因果网络模拟器"

    if [ "$SCENARIO" = "markov" ]; then
        run_markov_causal_scenario "$DURATION" "$MARKOV_INTENSITY"
    else
        run_predefined_scenario
    fi
}

main "$@"

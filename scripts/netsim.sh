#!/bin/bash
# =============================================================================
# 网络状况模拟器 v2.0 - 高保真拥塞模拟
#
# 核心特性：
#   1. Gilbert-Elliot 突发丢包模型 - 真实的连续丢包行为
#   2. 真实的拥塞前兆 - RTT 上升 → 抖动增大 → 丢包
#   3. 多种真实场景 - 拥塞周期、路由切换、WiFi干扰等
#   4. 平滑过渡 - 阶段间渐变而非跳变
#
# 使用：
#   sudo ./scripts/netsim.sh [接口] [持续时间] [场景]
#
# 场景选项：
#   congestion    - 经典拥塞周期（有明显RTT前兆）
#   oscillation   - 周期性震荡（AI应识别为安全）
#   route_change  - 路由切换（高偏差+零加速度）
#   burst         - 突发拥塞（测试响应速度）
#   wifi          - WiFi干扰（随机突发丢包）
#   international - 跨国链路（高延迟拥塞）
#   datacenter    - 数据中心（微秒级突发）
#   all           - 依次运行全部场景
#
# 示例：
#   sudo ./scripts/netsim.sh eth0 120 congestion
#   sudo ./scripts/netsim.sh lo 60 burst
# =============================================================================

set -e

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"

# 加载模块
source "$SCRIPT_DIR/netsim/config.sh"
source "$SCRIPT_DIR/netsim/models.sh"
source "$SCRIPT_DIR/netsim/scenarios.sh"
source "$SCRIPT_DIR/netsim/probe.sh"
source "$SCRIPT_DIR/netsim/dashboard.sh"

# =============================================================================
# 参数解析
# =============================================================================
INTERFACE="${1:-$DEFAULT_INTERFACE}"
DURATION="${2:-$DEFAULT_DURATION}"
SCENARIO="${3:-$DEFAULT_MODE}"

# 基础延迟（根据场景调整）
case "$SCENARIO" in
    international) BASE_DELAY=150 ;;
    datacenter)    BASE_DELAY=1 ;;
    wifi)          BASE_DELAY=10 ;;
    *)             BASE_DELAY=50 ;;
esac

# =============================================================================
# 运行单个场景
# =============================================================================
run_scenario() {
    local scenario="$1"
    local scenario_duration="$2"

    local scenario_desc=$(get_scenario_description "$scenario")
    echo "$scenario" > "$MODE_FILE"

    # 重置统计
    reset_probe_stats

    # 获取场景数组名
    local array_name=$(get_scenario_phases "$scenario")

    # 复制数组 (bash 间接引用)
    local -n phases_ref="$array_name"
    local total_phases=${#phases_ref[@]}

    # 计算每阶段时间（在循环外只计算一次）
    local total_phase_time=0
    local -a phase_durations=()
    for ((i=0; i<total_phases; i++)); do
        local config="${phases_ref[$i]}"
        local dur
        IFS=':' read -r _ _ _ _ dur _ <<< "$config"
        total_phase_time=$((total_phase_time + dur))
        phase_durations+=("$dur")
    done

    # 时间缩放因子
    local scale=1000  # ms to iterations
    if [ $total_phase_time -gt 0 ]; then
        scale=$((scenario_duration * 1000 / total_phase_time))
        [ $scale -lt 1 ] && scale=1
    fi

    # 预计算 total_cycle_ms（在循环外只计算一次）
    local total_cycle_ms=0
    local -a scaled_durations=()
    for ((i=0; i<total_phases; i++)); do
        local phase_dur=$((phase_durations[i] * scale / 1000))
        [ $phase_dur -lt 500 ] && phase_dur=500
        total_cycle_ms=$((total_cycle_ms + phase_dur))
        scaled_durations+=("$phase_dur")
    done

    local scenario_start=$(date +%s)
    local current_phase=1

    # 初始化第一阶段
    parse_phase_config "${phases_ref[0]}"
    apply_network_config "$INTERFACE" "$BASE_DELAY" "$PHASE_DELAY" "$PHASE_JITTER" "$PHASE_LOSS_LEVEL" "$PHASE_REORDER"
    echo "1" > "$PHASE_FILE"

    while true; do
        local now=$(date +%s)
        local elapsed=$((now - scenario_start))

        if [ $elapsed -ge $scenario_duration ]; then
            break
        fi

        # 更新探测统计
        update_probe_stats

        # 计算当前应该在哪个阶段
        local elapsed_ms=$((elapsed * 1000))

        # Get elapsed time within current cycle (for looping scenarios)
        local cycle_elapsed_ms=$elapsed_ms
        if [ $total_cycle_ms -gt 0 ]; then
            cycle_elapsed_ms=$((elapsed_ms % total_cycle_ms))
        fi

        # Find current phase within the cycle (使用预计算的 scaled_durations)
        local target_phase=1
        local acc=0
        for ((i=0; i<total_phases; i++)); do
            acc=$((acc + scaled_durations[i]))
            if [ $cycle_elapsed_ms -lt $acc ]; then
                target_phase=$((i + 1))
                break
            fi
            # 如果循环结束还没找到，说明在最后一个阶段
            if [ $i -eq $((total_phases - 1)) ]; then
                target_phase=$total_phases
            fi
        done

        # 阶段切换
        if [ $target_phase -ne $current_phase ]; then
            current_phase=$target_phase
            echo "$current_phase" > "$PHASE_FILE"

            local idx=$((current_phase - 1))
            parse_phase_config "${phases_ref[$idx]}"
            apply_network_config "$INTERFACE" "$BASE_DELAY" "$PHASE_DELAY" "$PHASE_JITTER" "$PHASE_LOSS_LEVEL" "$PHASE_REORDER"
        fi

        # 读取当前配置（用于显示）
        local idx=$((current_phase - 1))
        parse_phase_config "${phases_ref[$idx]}"
        local total_delay=$((BASE_DELAY + PHASE_DELAY))

        # 获取统计
        local stats=$(get_stats_summary)
        IFS=':' read -r probe_total probe_lost loss_rate avg_rtt min_rtt max_rtt measured_jitter <<< "$stats"

        # 计算剩余时间
        local remaining=$((scenario_duration - elapsed))

        # 渲染面板
        render_dashboard \
            "$scenario" \
            "$scenario_desc" \
            "$current_phase" \
            "$total_phases" \
            "$PHASE_DESC" \
            "$elapsed" \
            "$remaining" \
            "$INTERFACE" \
            "$BASE_DELAY" \
            "$total_delay" \
            "$PHASE_JITTER" \
            "$PHASE_LOSS_LEVEL" \
            "$PHASE_REORDER" \
            "$probe_total" \
            "$probe_lost" \
            "$loss_rate" \
            "$avg_rtt" \
            "$min_rtt" \
            "$max_rtt" \
            "$measured_jitter" \
            "$LAST_RTT" \
            "$LAST_STATUS"

        sleep 0.3
    done
}

# =============================================================================
# 清理
# =============================================================================
cleanup() {
    tput cnorm 2>/dev/null || true

    echo ""
    echo -e "${YELLOW}正在清理...${NC}"

    # Stop probe loop first
    rm -f "$RUNNING_FLAG"

    # Kill probe process explicitly
    if [ -n "$PROBE_PID" ] && kill -0 "$PROBE_PID" 2>/dev/null; then
        kill "$PROBE_PID" 2>/dev/null
        wait "$PROBE_PID" 2>/dev/null
    fi

    cleanup_netsim "$INTERFACE"

    # 获取最终统计
    local stats=$(get_stats_summary)
    IFS=':' read -r probe_total probe_lost loss_rate avg_rtt min_rtt max_rtt measured_jitter <<< "$stats"

    render_final_report "$probe_total" "$probe_lost" "$loss_rate" "$avg_rtt" "$min_rtt" "$max_rtt"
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

    # 验证场景
    case "$SCENARIO" in
        congestion|oscillation|route_change|burst|wifi|international|datacenter|all) ;;
        *)
            echo -e "${RED}未知场景: $SCENARIO${NC}"
            echo "可用场景: congestion, oscillation, route_change, burst, wifi, international, datacenter, all"
            exit 1
            ;;
    esac

    trap cleanup EXIT INT TERM

    # 初始化
    init_netsim_dir
    tc qdisc del dev "$INTERFACE" root 2>/dev/null || true

    # 启动探测线程
    touch "$RUNNING_FLAG"
    local probe_target=$(get_probe_target "$INTERFACE")
    probe_loop "$probe_target" &
    PROBE_PID=$!

    # 隐藏光标
    tput civis
    clear

    GLOBAL_START_TIME=$(date +%s)

    # 运行场景
    if [ "$SCENARIO" = "all" ]; then
        local scenarios=(congestion oscillation route_change burst wifi)
        local per_scenario=$((DURATION / ${#scenarios[@]}))
        [ $per_scenario -lt 20 ] && per_scenario=20

        for s in "${scenarios[@]}"; do
            run_scenario "$s" "$per_scenario"
            # 短暂恢复
            tc qdisc del dev "$INTERFACE" root 2>/dev/null || true
            sleep 2
        done
    else
        run_scenario "$SCENARIO" "$DURATION"
    fi

    tput cnorm
}

main "$@"

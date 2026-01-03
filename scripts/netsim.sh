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
#   markov        - 马尔可夫随机场景（状态机驱动）
#
# 示例：
#   sudo ./scripts/netsim.sh eth0 120 congestion
#   sudo ./scripts/netsim.sh lo 60 burst
#   sudo ./scripts/netsim.sh eth0 120 markov 7    # 马尔可夫场景，激烈程度7
# =============================================================================

set -e

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"

# 加载模块
source "$SCRIPT_DIR/netsim/config.sh"
source "$SCRIPT_DIR/netsim/models.sh"
source "$SCRIPT_DIR/netsim/scenarios.sh"
source "$SCRIPT_DIR/netsim/dynamics.sh"
source "$SCRIPT_DIR/netsim/probe.sh"
source "$SCRIPT_DIR/netsim/dashboard.sh"

# 动态模式开关（默认开启）
DYNAMIC_MODE="${DYNAMIC_MODE:-1}"
UPDATE_INTERVAL=0.1  # 100ms 更新间隔

# =============================================================================
# 参数解析
# =============================================================================
INTERFACE="${1:-$DEFAULT_INTERFACE}"
DURATION="${2:-$DEFAULT_DURATION}"
SCENARIO="${3:-$DEFAULT_MODE}"
MARKOV_INTENSITY="${4:-5}"  # 马尔可夫场景激烈程度（默认5）

# 基础延迟（根据场景调整）
case "$SCENARIO" in
    international) BASE_DELAY=150 ;;
    datacenter)    BASE_DELAY=1 ;;
    wifi)          BASE_DELAY=10 ;;
    markov)        BASE_DELAY=50 ;;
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

    # 初始化动态系统
    if [ "$DYNAMIC_MODE" = "1" ]; then
        init_dynamics
    fi

    # 初始化第一阶段
    parse_phase_config "${phases_ref[0]}"
    if [ "$DYNAMIC_MODE" = "1" ]; then
        set_target_values "$PHASE_DELAY" "$PHASE_JITTER" "$PHASE_LOSS_LEVEL" "$PHASE_REORDER"
        update_current_values
        apply_dynamic_config "$INTERFACE" "$BASE_DELAY"
    else
        apply_network_config "$INTERFACE" "$BASE_DELAY" "$PHASE_DELAY" "$PHASE_JITTER" "$PHASE_LOSS_LEVEL" "$PHASE_REORDER"
    fi
    echo "1" > "$PHASE_FILE"

    # 使用更精确的时间戳（毫秒级）
    local start_ms=$(($(date +%s%N) / 1000000))

    while true; do
        local now_ms=$(($(date +%s%N) / 1000000))
        local elapsed_ms=$((now_ms - start_ms))
        local elapsed=$((elapsed_ms / 1000))

        if [ $elapsed -ge $scenario_duration ]; then
            break
        fi

        # 更新探测统计
        update_probe_stats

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

            if [ "$DYNAMIC_MODE" = "1" ]; then
                # 动态模式：设置新目标（带随机化）
                set_target_values "$PHASE_DELAY" "$PHASE_JITTER" "$PHASE_LOSS_LEVEL" "$PHASE_REORDER"
            else
                apply_network_config "$INTERFACE" "$BASE_DELAY" "$PHASE_DELAY" "$PHASE_JITTER" "$PHASE_LOSS_LEVEL" "$PHASE_REORDER"
            fi
        fi

        # 动态模式：每 tick 更新（渐变 + 噪声）
        if [ "$DYNAMIC_MODE" = "1" ]; then
            update_current_values
            apply_dynamic_config "$INTERFACE" "$BASE_DELAY"
        fi

        # 读取当前配置（用于显示）
        local idx=$((current_phase - 1))
        parse_phase_config "${phases_ref[$idx]}"

        # 动态模式下显示实际值，否则显示阶段目标值
        local display_delay display_jitter display_loss display_reorder
        if [ "$DYNAMIC_MODE" = "1" ]; then
            display_delay=$((BASE_DELAY + DYN_CURRENT_DELAY))
            display_jitter=$DYN_CURRENT_JITTER
            display_loss=$DYN_CURRENT_LOSS
            display_reorder=$DYN_CURRENT_REORDER
        else
            display_delay=$((BASE_DELAY + PHASE_DELAY))
            display_jitter=$PHASE_JITTER
            display_loss=$PHASE_LOSS_LEVEL
            display_reorder=$PHASE_REORDER
        fi

        # 获取统计（RTT 值现在是微秒）
        local stats=$(get_stats_summary)
        IFS=':' read -r probe_total probe_lost loss_rate avg_rtt_us min_rtt_us max_rtt_us jitter_us <<< "$stats"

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
            "$display_delay" \
            "$display_jitter" \
            "$display_loss" \
            "$display_reorder" \
            "$probe_total" \
            "$probe_lost" \
            "$loss_rate" \
            "$avg_rtt_us" \
            "$min_rtt_us" \
            "$max_rtt_us" \
            "$jitter_us" \
            "$LAST_RTT" \
            "$LAST_STATUS"

        # 动态间隔：从第二层 OU 获取；静态模式：固定 100ms
        if [ "$DYNAMIC_MODE" = "1" ]; then
            sleep $(get_current_interval)
        else
            sleep $UPDATE_INTERVAL
        fi
    done
}

# =============================================================================
# 运行马尔可夫随机场景
# =============================================================================
# 马尔可夫场景使用状态机驱动，状态转移遵循概率矩阵
# 与预定义场景不同，这里的状态切换是随机的
#
run_markov_scenario() {
    local scenario_duration="$1"
    local intensity="$2"

    # 加载马尔可夫模块
    source "$SCRIPT_DIR/netsim/markov_states.sh"
    source "$SCRIPT_DIR/netsim/markov_engine.sh"

    local scenario_desc="马尔可夫随机场景 (激烈程度: $intensity)"
    echo "markov" > "$MODE_FILE"

    # 重置统计
    reset_probe_stats

    # 初始化马尔可夫引擎
    init_markov_engine "$intensity"

    local scenario_start=$(date +%s)
    local start_ms=$(($(date +%s%N) / 1000000))

    while true; do
        local now_ms=$(($(date +%s%N) / 1000000))
        local elapsed_ms=$((now_ms - start_ms))
        local elapsed=$((elapsed_ms / 1000))

        if [ $elapsed -ge $scenario_duration ]; then
            break
        fi

        # 更新探测统计
        update_probe_stats

        # 更新马尔可夫引擎（可能触发状态转移）
        update_markov_engine

        # 应用网络配置
        apply_dynamic_config "$INTERFACE" "$BASE_DELAY"

        # 获取当前状态信息
        local state_info=$(get_markov_state_info)
        IFS=':' read -r current_state state_elapsed state_remaining state_desc <<< "$state_info"

        # 计算状态进度
        local state_progress=$(get_state_progress)

        # 动态模式下显示实际值
        local display_delay=$((BASE_DELAY + DYN_CURRENT_DELAY))
        local display_jitter=$DYN_CURRENT_JITTER
        local display_loss=$DYN_CURRENT_LOSS
        local display_reorder=$DYN_CURRENT_REORDER

        # 获取统计
        local stats=$(get_stats_summary)
        IFS=':' read -r probe_total probe_lost loss_rate avg_rtt_us min_rtt_us max_rtt_us jitter_us <<< "$stats"

        # 计算剩余时间
        local remaining=$((scenario_duration - elapsed))

        # 渲染马尔可夫专用面板
        render_markov_dashboard \
            "$scenario_desc" \
            "$current_state" \
            "$state_desc" \
            "$state_progress" \
            "$MARKOV_STATE_DURATION_MS" \
            "$MARKOV_TRANSITION_COUNT" \
            "$intensity" \
            "$elapsed" \
            "$remaining" \
            "$INTERFACE" \
            "$BASE_DELAY" \
            "$display_delay" \
            "$display_jitter" \
            "$display_loss" \
            "$display_reorder" \
            "$probe_total" \
            "$probe_lost" \
            "$loss_rate" \
            "$avg_rtt_us" \
            "$min_rtt_us" \
            "$max_rtt_us" \
            "$jitter_us" \
            "$LAST_RTT" \
            "$LAST_STATUS"

        # 动态间隔
        sleep $(get_current_interval)
    done

    # 打印马尔可夫统计报告
    print_markov_report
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

    # 获取最终统计（RTT 值现在是微秒）
    local stats=$(get_stats_summary)
    IFS=':' read -r probe_total probe_lost loss_rate avg_rtt_us min_rtt_us max_rtt_us jitter_us <<< "$stats"

    render_final_report "$probe_total" "$probe_lost" "$loss_rate" "$avg_rtt_us" "$min_rtt_us" "$max_rtt_us"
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
        congestion|oscillation|route_change|burst|wifi|international|datacenter|markov|all) ;;
        *)
            echo -e "${RED}未知场景: $SCENARIO${NC}"
            echo "可用场景: congestion, oscillation, route_change, burst, wifi, international, datacenter, markov, all"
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
        # 修复：添加遗漏的 international 和 datacenter 场景
        local scenarios=(congestion oscillation route_change burst wifi international datacenter)
        local per_scenario=$((DURATION / ${#scenarios[@]}))
        [ $per_scenario -lt 20 ] && per_scenario=20

        for s in "${scenarios[@]}"; do
            # 为 international/datacenter 场景动态调整 BASE_DELAY
            case "$s" in
                international) BASE_DELAY=150 ;;
                datacenter)    BASE_DELAY=1 ;;
                wifi)          BASE_DELAY=10 ;;
                *)             BASE_DELAY=50 ;;
            esac
            run_scenario "$s" "$per_scenario"
            # 短暂恢复
            tc qdisc del dev "$INTERFACE" root 2>/dev/null || true
            sleep 2
        done
    elif [ "$SCENARIO" = "markov" ]; then
        # 马尔可夫随机场景
        run_markov_scenario "$DURATION" "$MARKOV_INTENSITY"
    else
        run_scenario "$SCENARIO" "$DURATION"
    fi

    tput cnorm
}

main "$@"

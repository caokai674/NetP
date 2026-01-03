#!/bin/bash
# =============================================================================
# 网络模拟器 - 因果马尔可夫引擎
# =============================================================================
#
# 与传统 markov_engine.sh 的区别
# --------------------------------
# 传统引擎输出：delay, jitter, loss（效果参数）
# 本引擎输出：load_percent, bandwidth_factor（因果参数）
#
# 核心功能：
#   1. 状态转移决策：基于转移概率矩阵选择下一状态
#   2. 负载生成：根据状态参数生成带随机偏移的负载百分比
#   3. 持续时间生成：使用 OU 过程控制状态持续时间
#   4. 带宽调整：某些状态会调整瓶颈带宽（模拟链路变化）
#
# =============================================================================

source "$(dirname "${BASH_SOURCE[0]}")/config.sh"
source "$(dirname "${BASH_SOURCE[0]}")/causal_markov_states.sh"

# =============================================================================
# 全局状态变量
# =============================================================================
declare -g CAUSAL_MARKOV_CURRENT_STATE="NORMAL"
declare -g CAUSAL_MARKOV_PREV_STATE="NORMAL"
declare -g CAUSAL_MARKOV_STATE_START_MS=0
declare -g CAUSAL_MARKOV_STATE_DURATION_MS=5000
declare -g CAUSAL_MARKOV_INTENSITY=5        # 激烈程度 (1-10)

# 当前负载值（每 tick 更新）
declare -g CAUSAL_BASE_LOAD=40              # 基础负载百分比（渐变目标）
declare -g CAUSAL_CURRENT_LOAD=40           # 当前负载百分比（含噪声）
declare -g CAUSAL_TARGET_LOAD=40            # 目标负载百分比
declare -g CAUSAL_CURRENT_BW_FACTOR=100     # 当前带宽因子

# OU 过程状态
declare -g CAUSAL_DURATION_OU=0
declare -g CAUSAL_LOAD_OU=0

# 统计变量
declare -g CAUSAL_MARKOV_TRANSITION_COUNT=0
declare -gA CAUSAL_MARKOV_STATE_COUNT

# 日志
declare -g CAUSAL_MARKOV_LOG_FILE=""
declare -g CAUSAL_MARKOV_LOG_ENABLED=1

# =============================================================================
# 初始化因果马尔可夫引擎
# =============================================================================
init_causal_markov_engine() {
    local intensity="${1:-5}"

    # 验证激烈程度范围
    if [ "$intensity" -lt 1 ] || [ "$intensity" -gt 10 ]; then
        echo "警告：激烈程度 $intensity 超出范围 [1-10]，使用默认值 5" >&2
        intensity=5
    fi

    # 验证转移概率矩阵
    if ! validate_causal_transition_matrix; then
        echo "错误：转移概率矩阵验证失败" >&2
        return 1
    fi

    CAUSAL_MARKOV_INTENSITY=$intensity
    CAUSAL_MARKOV_CURRENT_STATE="NORMAL"
    CAUSAL_MARKOV_PREV_STATE="NORMAL"
    CAUSAL_MARKOV_STATE_START_MS=$(($(date +%s%N) / 1000000))
    CAUSAL_DURATION_OU=0
    CAUSAL_LOAD_OU=0
    CAUSAL_BASE_LOAD=40
    CAUSAL_CURRENT_LOAD=40
    CAUSAL_MARKOV_TRANSITION_COUNT=0

    # 初始化状态计数
    for state in "${CAUSAL_MARKOV_STATE_LIST[@]}"; do
        CAUSAL_MARKOV_STATE_COUNT[$state]=0
    done
    CAUSAL_MARKOV_STATE_COUNT[NORMAL]=1

    # 生成初始状态持续时间
    CAUSAL_MARKOV_STATE_DURATION_MS=$(generate_causal_state_duration "NORMAL")

    # 初始化日志
    init_causal_markov_log

    # 设置初始负载
    apply_causal_state_params "NORMAL"

    # 记录初始状态
    log_causal_transition "START" "NORMAL" "$CAUSAL_MARKOV_STATE_DURATION_MS" "init"
}

# =============================================================================
# 初始化日志文件
# =============================================================================
init_causal_markov_log() {
    if [ "$CAUSAL_MARKOV_LOG_ENABLED" != "1" ]; then
        return
    fi

    CAUSAL_MARKOV_LOG_FILE="${NETSIM_DIR}/causal_markov_transitions.log"

    {
        echo "# ==================================================================="
        echo "# 因果马尔可夫状态转移日志"
        echo "# ==================================================================="
        echo "# 格式: timestamp_ms|from_state|to_state|duration_ms|load%|intensity|reason"
        echo "# 开始时间: $(date '+%Y-%m-%d %H:%M:%S')"
        echo "# 激烈程度: $CAUSAL_MARKOV_INTENSITY"
        echo "# ==================================================================="
    } > "$CAUSAL_MARKOV_LOG_FILE"
}

# =============================================================================
# 记录状态转移
# =============================================================================
log_causal_transition() {
    if [ "$CAUSAL_MARKOV_LOG_ENABLED" != "1" ] || [ -z "$CAUSAL_MARKOV_LOG_FILE" ]; then
        return
    fi

    local from="$1"
    local to="$2"
    local duration="$3"
    local reason="${4:-scheduled}"
    local ts=$(($(date +%s%N) / 1000000))

    echo "$ts|$from|$to|$duration|$CAUSAL_CURRENT_LOAD|$CAUSAL_MARKOV_INTENSITY|$reason" >> "$CAUSAL_MARKOV_LOG_FILE"
}

# =============================================================================
# 生成状态持续时间（OU 过程）
# =============================================================================
generate_causal_state_duration() {
    local state="$1"

    parse_causal_duration_params "$state"

    # OU 过程更新
    local theta=10
    local noise=$(( RANDOM % (CAUSAL_DURATION_SIGMA * 2 + 1) - CAUSAL_DURATION_SIGMA ))
    CAUSAL_DURATION_OU=$(( CAUSAL_DURATION_OU + theta * (0 - CAUSAL_DURATION_OU) / 100 + noise ))

    # 计算基础持续时间
    local duration=$(( CAUSAL_DURATION_MU + CAUSAL_DURATION_OU ))

    # 激烈程度调整
    local severity="${CAUSAL_MARKOV_STATE_SEVERITY[$state]:-0}"
    if [ "$severity" -ge 2 ]; then
        # 恶化状态：激烈程度越高，持续越长
        duration=$(( duration * (100 + (CAUSAL_MARKOV_INTENSITY - 5) * 5) / 100 ))
    elif [ "$severity" -eq 0 ]; then
        # 正常状态：激烈程度越高，持续越短
        duration=$(( duration * (100 - (CAUSAL_MARKOV_INTENSITY - 5) * 5) / 100 ))
    fi

    # 边界限制
    [ $duration -lt $CAUSAL_DURATION_MIN ] && duration=$CAUSAL_DURATION_MIN
    [ $duration -gt $CAUSAL_DURATION_MAX ] && duration=$CAUSAL_DURATION_MAX

    echo "$duration"
}

# =============================================================================
# 根据激烈程度调整转移概率
# =============================================================================
adjust_causal_probability() {
    local from="$1"
    local to="$2"
    local base_prob="$3"

    local direction=$(get_causal_transition_direction "$from" "$to")

    local factor=100
    if [ "$direction" -ne 0 ]; then
        factor=$(( 100 + direction * (CAUSAL_MARKOV_INTENSITY - 5) * 10 ))
        [ $factor -lt 20 ] && factor=20
        [ $factor -gt 200 ] && factor=200
    fi

    echo $(( base_prob * factor / 100 ))
}

# =============================================================================
# 执行状态转移
# =============================================================================
do_causal_state_transition() {
    local from="$CAUSAL_MARKOV_CURRENT_STATE"
    local now_ms=$(($(date +%s%N) / 1000000))

    # 收集可达状态及其调整后的概率
    local -a candidates=()
    local -a probs=()
    local total_prob=0

    for to in "${CAUSAL_MARKOV_STATE_LIST[@]}"; do
        local base_prob="${CAUSAL_MARKOV_TRANSITION[$from:$to]:-0}"
        if [ "$base_prob" -gt 0 ]; then
            local adjusted_prob=$(adjust_causal_probability "$from" "$to" "$base_prob")
            candidates+=("$to")
            probs+=("$adjusted_prob")
            total_prob=$((total_prob + adjusted_prob))
        fi
    done

    # 安全检查
    if [ "$total_prob" -eq 0 ]; then
        echo "错误：状态 $from 没有可达状态" >&2
        echo "$from"
        return
    fi

    # 轮盘赌选择
    local rand=$((RANDOM % total_prob))
    local cumulative=0
    local next_state="$from"

    for ((i=0; i<${#candidates[@]}; i++)); do
        cumulative=$((cumulative + probs[i]))
        if [ $rand -lt $cumulative ]; then
            next_state="${candidates[i]}"
            break
        fi
    done

    # 更新状态
    CAUSAL_MARKOV_PREV_STATE="$CAUSAL_MARKOV_CURRENT_STATE"
    if [ "$next_state" != "$CAUSAL_MARKOV_CURRENT_STATE" ]; then
        CAUSAL_MARKOV_CURRENT_STATE="$next_state"
        CAUSAL_MARKOV_TRANSITION_COUNT=$((CAUSAL_MARKOV_TRANSITION_COUNT + 1))
        CAUSAL_MARKOV_STATE_COUNT[$next_state]=$((${CAUSAL_MARKOV_STATE_COUNT[$next_state]:-0} + 1))

        # 应用新状态参数
        apply_causal_state_params "$next_state"
    fi

    # 生成新的持续时间
    CAUSAL_MARKOV_STATE_START_MS=$now_ms
    CAUSAL_MARKOV_STATE_DURATION_MS=$(generate_causal_state_duration "$next_state")

    # 记录转移
    log_causal_transition "$CAUSAL_MARKOV_PREV_STATE" "$next_state" "$CAUSAL_MARKOV_STATE_DURATION_MS" "scheduled"

    echo "$next_state"
}

# =============================================================================
# 应用状态参数
# =============================================================================
apply_causal_state_params() {
    local state="$1"

    parse_causal_state_params "$state"

    # 生成带随机偏移的目标负载
    local load=$CAUSAL_STATE_LOAD_BASE
    if [ "$CAUSAL_STATE_LOAD_RANGE" -gt 0 ]; then
        load=$((load + (RANDOM % (CAUSAL_STATE_LOAD_RANGE * 2 + 1)) - CAUSAL_STATE_LOAD_RANGE))
    fi

    # 边界保护
    [ $load -lt 10 ] && load=10
    [ $load -gt 500 ] && load=500

    CAUSAL_TARGET_LOAD=$load
    CAUSAL_CURRENT_BW_FACTOR=$CAUSAL_STATE_BW_FACTOR
    
    # 注意：不直接设置 CAUSAL_BASE_LOAD，让渐变自然过渡
}

# =============================================================================
# 更新当前负载值（渐变 + OU 噪声）
# =============================================================================
# 修复：分离基础值（CAUSAL_BASE_LOAD）和噪声（CAUSAL_LOAD_OU）
# 基础值只受渐变影响，噪声不会累积到基础值中
#
update_causal_load() {
    # 渐变系数（0.1 = 10% 靠近目标）
    local alpha=10
    
    # 基础值向目标渐变（不包含噪声）
    local diff=$((CAUSAL_TARGET_LOAD - CAUSAL_BASE_LOAD))
    local step=$((diff * alpha / 100))
    
    # 防止过小的步进
    if [ $step -eq 0 ] && [ $diff -ne 0 ]; then
        [ $diff -gt 0 ] && step=1 || step=-1
    fi
    
    CAUSAL_BASE_LOAD=$((CAUSAL_BASE_LOAD + step))

    # 添加 OU 过程噪声（均值回归到 0）
    local noise_theta=15
    local noise_sigma=5
    local noise=$(( RANDOM % (noise_sigma * 2 + 1) - noise_sigma ))
    CAUSAL_LOAD_OU=$(( CAUSAL_LOAD_OU + noise_theta * (0 - CAUSAL_LOAD_OU) / 100 + noise ))
    
    # 最终负载 = 基础值 + 噪声（噪声不累积）
    CAUSAL_CURRENT_LOAD=$((CAUSAL_BASE_LOAD + CAUSAL_LOAD_OU))
    
    # 边界保护
    [ $CAUSAL_CURRENT_LOAD -lt 10 ] && CAUSAL_CURRENT_LOAD=10
    [ $CAUSAL_CURRENT_LOAD -gt 500 ] && CAUSAL_CURRENT_LOAD=500
}

# =============================================================================
# 主更新函数（每 tick 调用）
# =============================================================================
update_causal_markov_engine() {
    local now_ms=$(($(date +%s%N) / 1000000))
    local elapsed_ms=$((now_ms - CAUSAL_MARKOV_STATE_START_MS))

    local state_changed=0

    # 检查是否需要状态转移
    if [ $elapsed_ms -ge $CAUSAL_MARKOV_STATE_DURATION_MS ]; then
        do_causal_state_transition > /dev/null
        state_changed=1
    fi

    # 更新当前负载值
    update_causal_load

    return $state_changed
}

# =============================================================================
# 获取当前状态信息
# =============================================================================
get_causal_markov_state_info() {
    local now_ms=$(($(date +%s%N) / 1000000))
    local elapsed_ms=$((now_ms - CAUSAL_MARKOV_STATE_START_MS))
    local remaining_ms=$((CAUSAL_MARKOV_STATE_DURATION_MS - elapsed_ms))
    [ $remaining_ms -lt 0 ] && remaining_ms=0

    echo "$CAUSAL_MARKOV_CURRENT_STATE:$elapsed_ms:$remaining_ms:${CAUSAL_MARKOV_STATE_DESC[$CAUSAL_MARKOV_CURRENT_STATE]}"
}

# =============================================================================
# 获取状态进度百分比
# =============================================================================
get_causal_state_progress() {
    local now_ms=$(($(date +%s%N) / 1000000))
    local elapsed_ms=$((now_ms - CAUSAL_MARKOV_STATE_START_MS))
    local progress=$((elapsed_ms * 100 / CAUSAL_MARKOV_STATE_DURATION_MS))
    [ $progress -gt 100 ] && progress=100
    echo "$progress"
}

# =============================================================================
# 获取当前负载和带宽因子
# =============================================================================
get_causal_load_info() {
    echo "$CAUSAL_CURRENT_LOAD:$CAUSAL_CURRENT_BW_FACTOR"
}

# =============================================================================
# 计算实际发送速率
# =============================================================================
calc_causal_send_rate() {
    local bottleneck_kbit="$1"
    
    # 实际发送速率 = 瓶颈带宽 * 负载百分比 / 100
    echo $(( bottleneck_kbit * CAUSAL_CURRENT_LOAD / 100 ))
}

# =============================================================================
# 计算有效瓶颈带宽
# =============================================================================
calc_effective_bottleneck() {
    local base_bottleneck_kbit="$1"
    
    # 有效瓶颈 = 基础瓶颈 * 带宽因子 / 100
    echo $(( base_bottleneck_kbit * CAUSAL_CURRENT_BW_FACTOR / 100 ))
}

# =============================================================================
# 打印最终统计报告
# =============================================================================
print_causal_markov_report() {
    echo ""
    echo "因果马尔可夫状态统计:"
    echo "  总转移次数: $CAUSAL_MARKOV_TRANSITION_COUNT"
    echo "  激烈程度: $CAUSAL_MARKOV_INTENSITY"
    echo "  状态分布:"

    local total=0
    for state in "${CAUSAL_MARKOV_STATE_LIST[@]}"; do
        total=$((total + ${CAUSAL_MARKOV_STATE_COUNT[$state]:-0}))
    done

    for state in "${CAUSAL_MARKOV_STATE_LIST[@]}"; do
        local count=${CAUSAL_MARKOV_STATE_COUNT[$state]:-0}
        if [ $count -gt 0 ]; then
            local percent=0
            if [ $total -gt 0 ]; then
                percent=$((count * 1000 / total))
            fi
            printf "    %-20s: %3d 次 (%2d.%d%%)\n" \
                "${CAUSAL_MARKOV_STATE_DESC[$state]}" \
                "$count" \
                "$((percent / 10))" \
                "$((percent % 10))"
        fi
    done

    if [ -n "$CAUSAL_MARKOV_LOG_FILE" ] && [ -f "$CAUSAL_MARKOV_LOG_FILE" ]; then
        echo "  日志文件: $CAUSAL_MARKOV_LOG_FILE"
    fi
}


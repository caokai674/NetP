#!/bin/bash
# =============================================================================
# 网络模拟器 - 马尔可夫引擎
# =============================================================================
#
# 马尔可夫引擎核心功能
# --------------------
# 1. 状态转移决策：基于转移概率矩阵选择下一状态
# 2. 持续时间生成：使用 OU 过程控制状态持续时间
# 3. 参数微扰：在状态参数范围内添加随机偏移
# 4. 激烈程度调整：动态调整转移概率和持续时间
# 5. 日志记录：记录状态转移历史
#
# 算法说明
# --------
# 状态转移采用轮盘赌选择算法：
#   1. 收集当前状态的所有可达状态及其概率
#   2. 根据激烈程度调整概率
#   3. 生成随机数，按累积概率选择下一状态
#
# 持续时间使用 OU 过程实现自相关性：
#   duration = μ + OU_noise
#   OU_new = OU_old + θ × (0 - OU_old) / 100 + σ × random
#
# =============================================================================

source "$(dirname "${BASH_SOURCE[0]}")/config.sh"
source "$(dirname "${BASH_SOURCE[0]}")/markov_states.sh"
source "$(dirname "${BASH_SOURCE[0]}")/dynamics.sh"

# =============================================================================
# 全局状态变量
# =============================================================================
declare -g MARKOV_CURRENT_STATE="NORMAL"    # 当前状态
declare -g MARKOV_PREV_STATE="NORMAL"       # 上一个状态（用于日志）
declare -g MARKOV_STATE_START_MS=0          # 当前状态开始时间（毫秒）
declare -g MARKOV_STATE_DURATION_MS=5000    # 当前状态持续时间（毫秒）
declare -g MARKOV_INTENSITY=5               # 激烈程度 (1-10)

# 持续时间 OU 状态
declare -g MARKOV_DURATION_OU=0

# 统计变量
declare -g MARKOV_TRANSITION_COUNT=0        # 总转移次数
declare -gA MARKOV_STATE_COUNT              # 每个状态的进入次数

# 日志文件
declare -g MARKOV_LOG_FILE=""
declare -g MARKOV_LOG_ENABLED=1

# 路由切换冷却期
# BGP 路由收敛通常需要数十秒，短时间内不应连续发生路由切换
declare -g ROUTE_CHANGE_COOLDOWN_MS=60000   # 冷却期 60 秒
declare -g ROUTE_CHANGE_LAST_MS=0           # 上次路由切换时间戳

# =============================================================================
# 初始化马尔可夫引擎
# =============================================================================
# 参数：
#   $1 - 激烈程度 (1-10，默认 5)
#
init_markov_engine() {
    local intensity="${1:-5}"

    # 验证激烈程度范围
    if [ "$intensity" -lt 1 ] || [ "$intensity" -gt 10 ]; then
        echo "警告：激烈程度 $intensity 超出范围 [1-10]，使用默认值 5" >&2
        intensity=5
    fi

    # 验证转移概率矩阵的数学正确性
    if ! validate_transition_matrix; then
        echo "错误：转移概率矩阵验证失败" >&2
        return 1
    fi

    MARKOV_INTENSITY=$intensity
    MARKOV_CURRENT_STATE="NORMAL"
    MARKOV_PREV_STATE="NORMAL"
    MARKOV_STATE_START_MS=$(($(date +%s%N) / 1000000))
    MARKOV_DURATION_OU=0
    MARKOV_TRANSITION_COUNT=0

    # 初始化状态计数
    for state in "${MARKOV_STATE_LIST[@]}"; do
        MARKOV_STATE_COUNT[$state]=0
    done
    MARKOV_STATE_COUNT[NORMAL]=1

    # 生成初始状态持续时间
    MARKOV_STATE_DURATION_MS=$(generate_state_duration "NORMAL")

    # 初始化日志
    init_markov_log

    # 初始化动态系统
    init_dynamics

    # 设置初始状态参数
    apply_state_params "NORMAL"

    # 记录初始状态
    log_transition "START" "NORMAL" "$MARKOV_STATE_DURATION_MS" "init"
}

# =============================================================================
# 初始化日志文件
# =============================================================================
init_markov_log() {
    if [ "$MARKOV_LOG_ENABLED" != "1" ]; then
        return
    fi

    MARKOV_LOG_FILE="${NETSIM_DIR}/markov_transitions.log"

    {
        echo "# ==================================================================="
        echo "# 马尔可夫状态转移日志"
        echo "# ==================================================================="
        echo "# 格式: timestamp_ms|from_state|to_state|duration_ms|intensity|reason"
        echo "# 开始时间: $(date '+%Y-%m-%d %H:%M:%S')"
        echo "# 激烈程度: $MARKOV_INTENSITY"
        echo "# ==================================================================="
    } > "$MARKOV_LOG_FILE"
}

# =============================================================================
# 记录状态转移
# =============================================================================
# 参数：
#   $1 - 源状态
#   $2 - 目标状态
#   $3 - 持续时间（毫秒）
#   $4 - 原因（scheduled/init/forced）
#
log_transition() {
    if [ "$MARKOV_LOG_ENABLED" != "1" ] || [ -z "$MARKOV_LOG_FILE" ]; then
        return
    fi

    local from="$1"
    local to="$2"
    local duration="$3"
    local reason="${4:-scheduled}"
    local ts=$(($(date +%s%N) / 1000000))

    echo "$ts|$from|$to|$duration|$MARKOV_INTENSITY|$reason" >> "$MARKOV_LOG_FILE"
}

# =============================================================================
# 生成状态持续时间（OU 过程）
# =============================================================================
# 使用 OU 过程生成具有自相关性的持续时间
#
# 公式：
#   duration = μ + OU_noise
#   OU_new = OU_old + θ × (0 - OU_old) / 100 + σ × random[-1,1]
#
# 激烈程度调整：
#   - 恶化状态：持续时间 × (1 + (intensity - 5) × 0.05)
#   - 改善状态：持续时间 × (1 - (intensity - 5) × 0.05)
#
# 参数：
#   $1 - 状态名称
# 返回：
#   持续时间（毫秒）
#
generate_state_duration() {
    local state="$1"

    parse_duration_params "$state"

    # OU 过程更新
    local theta=10  # 回归速率
    local noise=$(( RANDOM % (DURATION_SIGMA * 2 + 1) - DURATION_SIGMA ))
    MARKOV_DURATION_OU=$(( MARKOV_DURATION_OU + theta * (0 - MARKOV_DURATION_OU) / 100 + noise ))

    # 计算基础持续时间
    local duration=$(( DURATION_MU + MARKOV_DURATION_OU ))

    # 激烈程度调整
    local severity="${MARKOV_STATE_SEVERITY[$state]:-0}"
    if [ "$severity" -ge 2 ]; then
        # 恶化状态：激烈程度越高，持续越长
        duration=$(( duration * (100 + (MARKOV_INTENSITY - 5) * 5) / 100 ))
    elif [ "$severity" -eq 0 ]; then
        # 正常状态：激烈程度越高，持续越短
        duration=$(( duration * (100 - (MARKOV_INTENSITY - 5) * 5) / 100 ))
    fi

    # 边界限制
    [ $duration -lt $DURATION_MIN ] && duration=$DURATION_MIN
    [ $duration -gt $DURATION_MAX ] && duration=$DURATION_MAX

    echo "$duration"
}

# =============================================================================
# 根据激烈程度调整转移概率
# =============================================================================
# 规则：
#   - 恶化转移：概率 × (1 + (intensity - 5) × 0.1)
#   - 改善转移：概率 × (1 - (intensity - 5) × 0.1)
#   - 中性转移：概率不变
#
# 参数：
#   $1 - 源状态
#   $2 - 目标状态
#   $3 - 基础概率（千分比）
# 返回：
#   调整后的概率（千分比）
#
adjust_probability() {
    local from="$1"
    local to="$2"
    local base_prob="$3"

    # 获取转移方向
    local direction=$(get_transition_direction "$from" "$to")

    # 计算调整因子
    local factor=100
    if [ "$direction" -ne 0 ]; then
        factor=$(( 100 + direction * (MARKOV_INTENSITY - 5) * 10 ))
        # 限制调整范围 [20%, 200%]
        [ $factor -lt 20 ] && factor=20
        [ $factor -gt 200 ] && factor=200
    fi

    echo $(( base_prob * factor / 100 ))
}

# =============================================================================
# 执行状态转移
# =============================================================================
# 算法：轮盘赌选择
#   1. 收集当前状态的所有可达状态及其调整后的概率
#   2. 归一化概率
#   3. 生成随机数，按累积概率选择下一状态
#
# 返回：
#   新状态名称
#
do_state_transition() {
    local from="$MARKOV_CURRENT_STATE"
    local now_ms=$(($(date +%s%N) / 1000000))

    # 检查 ROUTE_CHANGE 冷却期
    local route_change_allowed=1
    if [ "$ROUTE_CHANGE_LAST_MS" -gt 0 ]; then
        local elapsed_since_route=$((now_ms - ROUTE_CHANGE_LAST_MS))
        if [ "$elapsed_since_route" -lt "$ROUTE_CHANGE_COOLDOWN_MS" ]; then
            route_change_allowed=0
        fi
    fi

    # 收集可达状态及其调整后的概率
    local -a candidates=()
    local -a probs=()
    local total_prob=0

    for to in "${MARKOV_STATE_LIST[@]}"; do
        # 冷却期内跳过 ROUTE_CHANGE
        if [ "$to" = "ROUTE_CHANGE" ] && [ "$route_change_allowed" -eq 0 ]; then
            continue
        fi

        local base_prob="${MARKOV_TRANSITION[$from:$to]:-0}"
        if [ "$base_prob" -gt 0 ]; then
            local adjusted_prob=$(adjust_probability "$from" "$to" "$base_prob")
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
    local next_state="$from"  # 默认保持当前状态

    for ((i=0; i<${#candidates[@]}; i++)); do
        cumulative=$((cumulative + probs[i]))
        if [ $rand -lt $cumulative ]; then
            next_state="${candidates[i]}"
            break
        fi
    done

    # 更新状态
    MARKOV_PREV_STATE="$MARKOV_CURRENT_STATE"
    if [ "$next_state" != "$MARKOV_CURRENT_STATE" ]; then
        MARKOV_CURRENT_STATE="$next_state"
        MARKOV_TRANSITION_COUNT=$((MARKOV_TRANSITION_COUNT + 1))
        MARKOV_STATE_COUNT[$next_state]=$((${MARKOV_STATE_COUNT[$next_state]:-0} + 1))

        # 记录路由切换时间（用于冷却期计算）
        if [ "$next_state" = "ROUTE_CHANGE" ]; then
            ROUTE_CHANGE_LAST_MS=$now_ms
        fi

        # 应用新状态参数
        apply_state_params "$next_state"
    fi

    # 生成新的持续时间
    MARKOV_STATE_START_MS=$now_ms
    MARKOV_STATE_DURATION_MS=$(generate_state_duration "$next_state")

    # 记录转移
    log_transition "$MARKOV_PREV_STATE" "$next_state" "$MARKOV_STATE_DURATION_MS" "scheduled"

    echo "$next_state"
}

# =============================================================================
# 应用状态参数到动态系统
# =============================================================================
# 将状态参数（带随机偏移）设置为动态系统的目标值
#
# 参数：
#   $1 - 状态名称
#
apply_state_params() {
    local state="$1"

    parse_state_params "$state"

    # 生成带随机偏移的目标值
    local delay=$STATE_DELAY_BASE
    local jitter=$STATE_JITTER_BASE
    local loss=$STATE_LOSS_BASE
    local reorder=$STATE_REORDER

    # 添加随机偏移
    if [ "$STATE_DELAY_RANGE" -gt 0 ]; then
        delay=$((delay + (RANDOM % (STATE_DELAY_RANGE * 2 + 1)) - STATE_DELAY_RANGE))
    fi
    if [ "$STATE_JITTER_RANGE" -gt 0 ]; then
        jitter=$((jitter + (RANDOM % (STATE_JITTER_RANGE * 2 + 1)) - STATE_JITTER_RANGE))
    fi
    if [ "$STATE_LOSS_RANGE" -gt 0 ]; then
        loss=$((loss + (RANDOM % (STATE_LOSS_RANGE * 2 + 1)) - STATE_LOSS_RANGE))
    fi

    # 边界保护
    [ $delay -lt 0 ] && delay=0
    [ $jitter -lt 1 ] && jitter=1
    [ $loss -lt 0 ] && loss=0
    [ $loss -gt 100 ] && loss=100

    # 设置动态系统目标
    set_target_values "$delay" "$jitter" "$loss" "$reorder"
}

# =============================================================================
# 主更新函数（每 tick 调用）
# =============================================================================
# 检查是否需要状态转移，并更新动态系统
#
# 返回值：
#   0 - 状态未变
#   1 - 状态已转移
#
update_markov_engine() {
    local now_ms=$(($(date +%s%N) / 1000000))
    local elapsed_ms=$((now_ms - MARKOV_STATE_START_MS))

    local state_changed=0

    # 检查是否需要状态转移
    if [ $elapsed_ms -ge $MARKOV_STATE_DURATION_MS ]; then
        do_state_transition > /dev/null
        state_changed=1
    fi

    # 更新动态系统（渐变 + OU 噪声）
    update_current_values

    return $state_changed
}

# =============================================================================
# 获取当前状态信息
# =============================================================================
# 返回格式：state:elapsed_ms:remaining_ms:description
#
get_markov_state_info() {
    local now_ms=$(($(date +%s%N) / 1000000))
    local elapsed_ms=$((now_ms - MARKOV_STATE_START_MS))
    local remaining_ms=$((MARKOV_STATE_DURATION_MS - elapsed_ms))
    [ $remaining_ms -lt 0 ] && remaining_ms=0

    echo "$MARKOV_CURRENT_STATE:$elapsed_ms:$remaining_ms:${MARKOV_STATE_DESC[$MARKOV_CURRENT_STATE]}"
}

# =============================================================================
# 获取状态进度百分比
# =============================================================================
get_state_progress() {
    local now_ms=$(($(date +%s%N) / 1000000))
    local elapsed_ms=$((now_ms - MARKOV_STATE_START_MS))
    local progress=$((elapsed_ms * 100 / MARKOV_STATE_DURATION_MS))
    [ $progress -gt 100 ] && progress=100
    echo "$progress"
}

# =============================================================================
# 获取统计信息
# =============================================================================
get_markov_stats() {
    echo "transitions:$MARKOV_TRANSITION_COUNT:intensity:$MARKOV_INTENSITY"
}

# =============================================================================
# 打印最终统计报告
# =============================================================================
print_markov_report() {
    echo ""
    echo "马尔可夫状态统计:"
    echo "  总转移次数: $MARKOV_TRANSITION_COUNT"
    echo "  激烈程度: $MARKOV_INTENSITY"
    echo "  状态分布:"

    local total=0
    for state in "${MARKOV_STATE_LIST[@]}"; do
        total=$((total + ${MARKOV_STATE_COUNT[$state]:-0}))
    done

    for state in "${MARKOV_STATE_LIST[@]}"; do
        local count=${MARKOV_STATE_COUNT[$state]:-0}
        if [ $count -gt 0 ]; then
            local percent=0
            if [ $total -gt 0 ]; then
                percent=$((count * 1000 / total))
            fi
            printf "    %-20s: %3d 次 (%2d.%d%%)\n" \
                "${MARKOV_STATE_DESC[$state]}" \
                "$count" \
                "$((percent / 10))" \
                "$((percent % 10))"
        fi
    done

    if [ -n "$MARKOV_LOG_FILE" ] && [ -f "$MARKOV_LOG_FILE" ]; then
        echo "  日志文件: $MARKOV_LOG_FILE"
    fi
}

# =============================================================================
# 强制切换到指定状态（用于测试）
# =============================================================================
force_state_transition() {
    local target_state="$1"

    # 验证状态有效性
    local valid=0
    for state in "${MARKOV_STATE_LIST[@]}"; do
        if [ "$state" = "$target_state" ]; then
            valid=1
            break
        fi
    done

    if [ $valid -eq 0 ]; then
        echo "错误：无效状态 $target_state" >&2
        return 1
    fi

    # 记录强制转移
    log_transition "$MARKOV_CURRENT_STATE" "$target_state" "0" "forced"

    # 更新状态
    MARKOV_PREV_STATE="$MARKOV_CURRENT_STATE"
    MARKOV_CURRENT_STATE="$target_state"
    MARKOV_TRANSITION_COUNT=$((MARKOV_TRANSITION_COUNT + 1))
    MARKOV_STATE_COUNT[$target_state]=$((${MARKOV_STATE_COUNT[$target_state]:-0} + 1))

    # 重置时间
    MARKOV_STATE_START_MS=$(($(date +%s%N) / 1000000))
    MARKOV_STATE_DURATION_MS=$(generate_state_duration "$target_state")

    # 应用新状态参数
    apply_state_params "$target_state"

    return 0
}

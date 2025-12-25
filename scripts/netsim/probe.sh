#!/bin/bash
# =============================================================================
# 网络模拟器 - 探测与统计
# =============================================================================

source "$(dirname "${BASH_SOURCE[0]}")/config.sh"

# 统计变量
declare -g TOTAL_PROBES=0
declare -g TOTAL_LOST=0
declare -g RTT_SUM=0
declare -g RTT_COUNT=0
declare -g RTT_MIN=999999
declare -g RTT_MAX=0
declare -g LAST_RTT="-"
declare -g LAST_STATUS="unknown"

# RTT 历史 (用于计算抖动)
declare -ga RTT_HISTORY=()
declare -g RTT_HISTORY_SIZE=10

# 用于去重的序列号
declare -g LAST_PROBE_SEQ=-1

# =============================================================================
# 重置统计
# =============================================================================
reset_probe_stats() {
    TOTAL_PROBES=0
    TOTAL_LOST=0
    RTT_SUM=0
    RTT_COUNT=0
    RTT_MIN=999999
    RTT_MAX=0
    LAST_RTT="-"
    LAST_STATUS="unknown"
    RTT_HISTORY=()
    LAST_PROBE_SEQ=-1
}

# =============================================================================
# 后台探测循环
# =============================================================================
probe_loop() {
    local target="$1"
    local seq=0

    while [ -f "$RUNNING_FLAG" ]; do
        local result
        local start_ns=$(date +%s%N)

        result=$(ping -c 1 -W 2 "$target" 2>/dev/null)
        local exit_code=$?

        seq=$((seq + 1))

        # 使用原子写入：先写临时文件再 mv
        local tmp_file="${PROBE_FILE}.tmp.$$"
        if [ $exit_code -eq 0 ]; then
            local rtt
            # Use sed for better compatibility (grep -oP not available on all systems)
            rtt=$(echo "$result" | sed -n 's/.*time=\([0-9.]*\).*/\1/p' | head -1)
            if [ -n "$rtt" ]; then
                echo "${seq}:ok:$rtt" > "$tmp_file"
                mv -f "$tmp_file" "$PROBE_FILE"
            fi
        else
            echo "${seq}:lost:0" > "$tmp_file"
            mv -f "$tmp_file" "$PROBE_FILE"
        fi

        sleep 0.3
    done
}

# =============================================================================
# 读取探测结果并更新统计
# =============================================================================
update_probe_stats() {
    if [ ! -f "$PROBE_FILE" ]; then
        return
    fi

    local data
    data=$(cat "$PROBE_FILE" 2>/dev/null)

    # 解析格式: "seq:status:rtt"
    local seq="${data%%:*}"
    local rest="${data#*:}"
    local status="${rest%%:*}"
    local rtt="${rest##*:}"

    # 检查是否是新的探测结果（去重）
    if [ "$seq" = "$LAST_PROBE_SEQ" ]; then
        return  # 已处理过，跳过
    fi
    LAST_PROBE_SEQ="$seq"

    TOTAL_PROBES=$((TOTAL_PROBES + 1))

    if [ "$status" = "ok" ] && [ -n "$rtt" ]; then
        local rtt_int=${rtt%.*}
        [ -z "$rtt_int" ] && rtt_int=0

        RTT_SUM=$((RTT_SUM + rtt_int))
        RTT_COUNT=$((RTT_COUNT + 1))

        [ $rtt_int -lt $RTT_MIN ] && RTT_MIN=$rtt_int
        [ $rtt_int -gt $RTT_MAX ] && RTT_MAX=$rtt_int

        # 更新历史
        RTT_HISTORY+=("$rtt_int")
        if [ ${#RTT_HISTORY[@]} -gt $RTT_HISTORY_SIZE ]; then
            RTT_HISTORY=("${RTT_HISTORY[@]:1}")
        fi

        LAST_RTT="$rtt"
        LAST_STATUS="ok"
    else
        TOTAL_LOST=$((TOTAL_LOST + 1))
        LAST_RTT="-"
        LAST_STATUS="lost"
    fi
}

# =============================================================================
# 计算抖动 (标准差近似)
# =============================================================================
calc_jitter() {
    if [ ${#RTT_HISTORY[@]} -lt 2 ]; then
        echo "0"
        return
    fi

    local sum=0
    local count=${#RTT_HISTORY[@]}

    # 计算平均值
    for rtt in "${RTT_HISTORY[@]}"; do
        sum=$((sum + rtt))
    done
    local avg=$((sum / count))

    # 计算方差
    local var_sum=0
    for rtt in "${RTT_HISTORY[@]}"; do
        local diff=$((rtt - avg))
        var_sum=$((var_sum + diff * diff))
    done

    # 标准差 (整数近似)
    local variance=$((var_sum / count))
    # 简单的整数平方根
    local std=0
    while [ $((std * std)) -lt $variance ]; do
        std=$((std + 1))
    done

    echo "$std"
}

# =============================================================================
# 获取统计摘要
# =============================================================================
get_stats_summary() {
    local loss_rate=0
    if [ $TOTAL_PROBES -gt 0 ]; then
        loss_rate=$((TOTAL_LOST * 100 / TOTAL_PROBES))
    fi

    local avg_rtt=0
    if [ $RTT_COUNT -gt 0 ]; then
        avg_rtt=$((RTT_SUM / RTT_COUNT))
    fi

    local jitter=$(calc_jitter)

    echo "$TOTAL_PROBES:$TOTAL_LOST:$loss_rate:$avg_rtt:$RTT_MIN:$RTT_MAX:$jitter"
}

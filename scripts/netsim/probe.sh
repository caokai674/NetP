#!/bin/bash
# =============================================================================
# 网络模拟器 - 探测与统计
# =============================================================================

source "$(dirname "${BASH_SOURCE[0]}")/config.sh"

# 统计变量
# 注意：内部使用微秒 (us) 存储，避免 <1ms RTT 的精度损失
declare -g TOTAL_PROBES=0
declare -g TOTAL_LOST=0
declare -g RTT_SUM_US=0      # 微秒累加
declare -g RTT_COUNT=0
declare -g RTT_MIN_US=999999000  # 微秒
declare -g RTT_MAX_US=0          # 微秒
declare -g LAST_RTT="-"
declare -g LAST_STATUS="unknown"

# RTT 历史 (用于计算抖动，单位：微秒)
declare -ga RTT_HISTORY_US=()
declare -g RTT_HISTORY_SIZE=10

# 用于去重的序列号
declare -g LAST_PROBE_SEQ=-1

# =============================================================================
# 重置统计
# =============================================================================
reset_probe_stats() {
    TOTAL_PROBES=0
    TOTAL_LOST=0
    RTT_SUM_US=0
    RTT_COUNT=0
    RTT_MIN_US=999999000
    RTT_MAX_US=0
    LAST_RTT="-"
    LAST_STATUS="unknown"
    RTT_HISTORY_US=()
    LAST_PROBE_SEQ=-1
}

# =============================================================================
# 后台探测循环
#
# 修复：使用 timeout 命令包装 ping，确保探测周期一致
# 问题：原实现中 ping -W 2 会导致丢包时阻塞 2 秒，探测频率不一致
# =============================================================================
probe_loop() {
    local target="$1"
    local seq=0
    local probe_timeout=0.5  # 500ms 超时，保证探测周期稳定

    while [ -f "$RUNNING_FLAG" ]; do
        local result
        local exit_code

        seq=$((seq + 1))

        # 使用 timeout 包装 ping，确保最多等待 500ms
        # -W 1 是 ping 自身超时（秒），timeout 提供更精确的控制
        result=$(timeout "$probe_timeout" ping -c 1 -W 1 "$target" 2>/dev/null)
        exit_code=$?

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
        # 修复：将 RTT (ms) 转换为微秒 (us)，保留精度
        # 使用 awk 进行浮点乘法，然后取整
        local rtt_us
        rtt_us=$(awk "BEGIN {printf \"%.0f\", $rtt * 1000}" 2>/dev/null)
        [ -z "$rtt_us" ] && rtt_us=0

        RTT_SUM_US=$((RTT_SUM_US + rtt_us))
        RTT_COUNT=$((RTT_COUNT + 1))

        [ $rtt_us -lt $RTT_MIN_US ] && RTT_MIN_US=$rtt_us
        [ $rtt_us -gt $RTT_MAX_US ] && RTT_MAX_US=$rtt_us

        # 更新历史（微秒）
        RTT_HISTORY_US+=("$rtt_us")
        if [ ${#RTT_HISTORY_US[@]} -gt $RTT_HISTORY_SIZE ]; then
            RTT_HISTORY_US=("${RTT_HISTORY_US[@]:1}")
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
# 计算抖动 (标准差近似，单位：微秒)
# =============================================================================
calc_jitter_us() {
    if [ ${#RTT_HISTORY_US[@]} -lt 2 ]; then
        echo "0"
        return
    fi

    local sum=0
    local count=${#RTT_HISTORY_US[@]}

    # 计算平均值
    for rtt in "${RTT_HISTORY_US[@]}"; do
        sum=$((sum + rtt))
    done
    local avg=$((sum / count))

    # 计算方差
    local var_sum=0
    for rtt in "${RTT_HISTORY_US[@]}"; do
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
# 输出格式：probe_total:probe_lost:loss_rate:avg_rtt_us:min_rtt_us:max_rtt_us:jitter_us
# 注意：RTT 值现在返回微秒，由 dashboard 负责格式化显示
# =============================================================================
get_stats_summary() {
    local loss_rate=0
    if [ $TOTAL_PROBES -gt 0 ]; then
        loss_rate=$((TOTAL_LOST * 100 / TOTAL_PROBES))
    fi

    # 返回微秒值，保留完整精度
    local avg_rtt_us=0
    if [ $RTT_COUNT -gt 0 ]; then
        avg_rtt_us=$((RTT_SUM_US / RTT_COUNT))
    fi

    local min_rtt_us=$RTT_MIN_US
    local max_rtt_us=$RTT_MAX_US

    # 抖动（微秒）
    local jitter_us=$(calc_jitter_us)

    echo "$TOTAL_PROBES:$TOTAL_LOST:$loss_rate:$avg_rtt_us:$min_rtt_us:$max_rtt_us:$jitter_us"
}

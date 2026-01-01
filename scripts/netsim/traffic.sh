#!/bin/bash
# =============================================================================
# 网络模拟器 - 流量生成器模块
#
# 核心功能：产生可控的超额流量，触发队列堆积和自然丢包
#
# 因果机制的关键：
#   只有 "到达率 > 服务率" 时，队列才会堆积
#   这个模块负责产生超过瓶颈带宽的流量
#
# 支持的流量模式：
#   1. 恒定比特率 (CBR) - 稳定的背景负载
#   2. 突发流量 (Burst) - 瞬时高峰
#   3. 泊松到达 (Poisson) - 真实的随机到达
#   4. ON-OFF 模型 - 模拟视频流/大文件传输
# =============================================================================

source "$(dirname "${BASH_SOURCE[0]}")/config.sh"

# =============================================================================
# 全局配置
# =============================================================================

# 流量生成器 PID 文件
TRAFFIC_PID_FILE="$NETSIM_DIR/traffic.pid"

# 默认目标（本地回环测试）
TRAFFIC_TARGET="${TRAFFIC_TARGET:-127.0.0.1}"

# =============================================================================
# 检测可用的流量生成工具
#
# 优先级：iperf3 > hping3 > nc (netcat) > dd+socat
# =============================================================================
detect_traffic_tool() {
    if command -v iperf3 &>/dev/null; then
        echo "iperf3"
    elif command -v hping3 &>/dev/null; then
        echo "hping3"
    elif command -v nc &>/dev/null; then
        echo "nc"
    elif command -v socat &>/dev/null; then
        echo "socat"
    else
        echo "none"
    fi
}

# =============================================================================
# 使用 iperf3 生成流量（推荐）
#
# iperf3 的优势：
#   - 精确的带宽控制 (-b 参数)
#   - 支持 TCP/UDP
#   - 实时统计输出
#
# 参数：
#   $1 - 目标地址
#   $2 - 目标端口
#   $3 - 带宽 (例如 "5M" 表示 5Mbps)
#   $4 - 持续时间 (秒)
#   $5 - 协议 ("tcp" 或 "udp")
# =============================================================================
start_iperf3_traffic() {
    local target="$1"
    local port="${2:-5201}"
    local bandwidth="$3"
    local duration="$4"
    local protocol="${5:-udp}"

    local proto_flag=""
    [ "$protocol" = "udp" ] && proto_flag="-u"

    # 启动 iperf3 客户端（后台运行）
    iperf3 -c "$target" -p "$port" $proto_flag \
        -b "$bandwidth" \
        -t "$duration" \
        --logfile "$NETSIM_DIR/iperf3.log" \
        &>/dev/null &

    echo $! > "$TRAFFIC_PID_FILE"
}

# =============================================================================
# 使用 hping3 生成流量
#
# hping3 的优势：
#   - 精细的包间隔控制
#   - 可以发送任意包大小
#   - 适合测试边界情况
#
# 参数：
#   $1 - 目标地址
#   $2 - 目标端口
#   $3 - 包间隔 (微秒)
#   $4 - 包大小 (字节)
#   $5 - 包数量 (0 = 无限)
# =============================================================================
start_hping3_traffic() {
    local target="$1"
    local port="${2:-80}"
    local interval_us="${3:-1000}"   # 1000us = 1ms
    local pkt_size="${4:-1400}"
    local count="${5:-0}"

    local count_flag=""
    [ "$count" -gt 0 ] && count_flag="-c $count"

    # 计算理论带宽: rate = pkt_size * 8 / interval_us (Mbps)
    local rate_mbps=$(echo "scale=2; $pkt_size * 8 / $interval_us" | bc 2>/dev/null || echo "N/A")

    hping3 "$target" -p "$port" \
        --udp \
        -i "u$interval_us" \
        -d "$pkt_size" \
        $count_flag \
        &>/dev/null &

    echo $! > "$TRAFFIC_PID_FILE"
}

# =============================================================================
# 使用 dd + netcat 生成流量（最大兼容性）
#
# 适合没有 iperf3/hping3 的环境
# 原理：dd 产生随机数据，通过 nc 发送
#
# 参数：
#   $1 - 目标地址
#   $2 - 目标端口
#   $3 - 发送速率限制 (KB/s)，0 表示全速
# =============================================================================
start_nc_traffic() {
    local target="$1"
    local port="${2:-12345}"
    local rate_kbs="${3:-0}"

    if [ "$rate_kbs" -gt 0 ]; then
        # 使用 pv 限速（如果可用）
        if command -v pv &>/dev/null; then
            dd if=/dev/urandom bs=1K 2>/dev/null | \
                pv -q -L "${rate_kbs}K" | \
                nc -u "$target" "$port" &>/dev/null &
        else
            # 没有 pv，用 sleep 粗略限速
            while true; do
                dd if=/dev/urandom bs=1K count=1 2>/dev/null | nc -u "$target" "$port"
                sleep $(echo "scale=4; 1 / $rate_kbs" | bc)
            done &
        fi
    else
        # 全速发送
        dd if=/dev/urandom bs=64K 2>/dev/null | nc -u "$target" "$port" &>/dev/null &
    fi

    echo $! > "$TRAFFIC_PID_FILE"
}

# =============================================================================
# 突发流量生成
#
# 模拟真实的突发模式：
#   - 平静期：低负载或无负载
#   - 突发期：瞬时高负载（超过瓶颈带宽）
#
# 参数：
#   $1 - 目标地址
#   $2 - 基线带宽 (kbit/s)
#   $3 - 突发带宽 (kbit/s)
#   $4 - 突发持续时间 (秒)
#   $5 - 平静持续时间 (秒)
#   $6 - 总运行时间 (秒)
# =============================================================================
start_burst_traffic() {
    local target="$1"
    local baseline_kbit="${2:-1000}"
    local burst_kbit="${3:-10000}"
    local burst_duration="${4:-2}"
    local calm_duration="${5:-5}"
    local total_duration="${6:-60}"

    local tool=$(detect_traffic_tool)

    (
        local elapsed=0
        while [ $elapsed -lt $total_duration ]; do
            # 平静期
            if [ "$tool" = "iperf3" ]; then
                timeout "$calm_duration" iperf3 -c "$target" -u -b "${baseline_kbit}K" -t "$calm_duration" &>/dev/null
            fi
            elapsed=$((elapsed + calm_duration))

            if [ $elapsed -ge $total_duration ]; then break; fi

            # 突发期
            if [ "$tool" = "iperf3" ]; then
                timeout "$burst_duration" iperf3 -c "$target" -u -b "${burst_kbit}K" -t "$burst_duration" &>/dev/null
            fi
            elapsed=$((elapsed + burst_duration))
        done
    ) &

    echo $! > "$TRAFFIC_PID_FILE"
}

# =============================================================================
# 渐进式负载生成
#
# 模拟拥塞演进过程：
#   负载从 0% 逐渐增加到 150%（超额），然后恢复
#   这会产生：正常 → 积压 → 溢出 → 恢复 的完整因果链
#
# 参数：
#   $1 - 目标地址
#   $2 - 瓶颈带宽 (kbit/s)
#   $3 - 最大负载比例 (例如 150 表示 150%)
#   $4 - 上升时间 (秒)
#   $5 - 峰值持续时间 (秒)
#   $6 - 下降时间 (秒)
# =============================================================================
start_progressive_traffic() {
    local target="$1"
    local bottleneck_kbit="${2:-5000}"
    local max_load_percent="${3:-150}"
    local ramp_up_sec="${4:-10}"
    local peak_sec="${5:-5}"
    local ramp_down_sec="${6:-10}"

    local tool=$(detect_traffic_tool)
    [ "$tool" != "iperf3" ] && {
        echo "渐进式流量需要 iperf3" >&2
        return 1
    }

    (
        local step_duration=1
        local steps=$ramp_up_sec

        # 上升阶段
        for ((i=1; i<=steps; i++)); do
            local load_percent=$((i * max_load_percent / steps))
            local rate=$((bottleneck_kbit * load_percent / 100))
            timeout "$step_duration" iperf3 -c "$target" -u -b "${rate}K" -t "$step_duration" &>/dev/null
        done

        # 峰值阶段
        local peak_rate=$((bottleneck_kbit * max_load_percent / 100))
        timeout "$peak_sec" iperf3 -c "$target" -u -b "${peak_rate}K" -t "$peak_sec" &>/dev/null

        # 下降阶段
        steps=$ramp_down_sec
        for ((i=steps; i>=1; i--)); do
            local load_percent=$((i * max_load_percent / steps))
            local rate=$((bottleneck_kbit * load_percent / 100))
            timeout "$step_duration" iperf3 -c "$target" -u -b "${rate}K" -t "$step_duration" &>/dev/null
        done
    ) &

    echo $! > "$TRAFFIC_PID_FILE"
}

# =============================================================================
# 多流并发生成
#
# 模拟真实场景：多个用户/应用同时使用网络
# 这会触发 fq_codel 的公平队列机制
#
# 参数：
#   $1 - 目标地址
#   $2 - 单流带宽 (kbit/s)
#   $3 - 并发流数量
#   $4 - 持续时间 (秒)
# =============================================================================
start_multiflow_traffic() {
    local target="$1"
    local per_flow_kbit="${2:-1000}"
    local flow_count="${3:-5}"
    local duration="${4:-60}"

    local tool=$(detect_traffic_tool)
    [ "$tool" != "iperf3" ] && {
        echo "多流流量需要 iperf3" >&2
        return 1
    }

    local pids=""
    for ((i=0; i<flow_count; i++)); do
        local port=$((5201 + i))
        iperf3 -c "$target" -p "$port" -u -b "${per_flow_kbit}K" -t "$duration" &>/dev/null &
        pids="$pids $!"
    done

    echo "$pids" > "$TRAFFIC_PID_FILE"
}

# =============================================================================
# 停止所有流量生成器
# =============================================================================
stop_all_traffic() {
    if [ -f "$TRAFFIC_PID_FILE" ]; then
        local pids
        pids=$(cat "$TRAFFIC_PID_FILE")
        for pid in $pids; do
            kill "$pid" 2>/dev/null || true
        done
        rm -f "$TRAFFIC_PID_FILE"
    fi

    # 额外清理可能残留的进程
    pkill -f "iperf3 -c" 2>/dev/null || true
    pkill -f "hping3" 2>/dev/null || true
}

# =============================================================================
# 启动 iperf3 服务端（本地测试用）
#
# 在本地回环测试时，需要一个服务端接收流量
# =============================================================================
start_iperf3_server() {
    local port="${1:-5201}"

    # 检查是否已运行
    if pgrep -f "iperf3 -s" &>/dev/null; then
        return 0
    fi

    iperf3 -s -p "$port" -D --logfile "$NETSIM_DIR/iperf3_server.log"
    echo "iperf3 服务端已启动 (端口 $port)"
}

# =============================================================================
# 停止 iperf3 服务端
# =============================================================================
stop_iperf3_server() {
    pkill -f "iperf3 -s" 2>/dev/null || true
}

# =============================================================================
# 获取流量统计
#
# 返回格式: "tx_bytes:tx_packets:rx_bytes:rx_packets"
# =============================================================================
get_traffic_stats() {
    local iface="$1"

    local tx_bytes tx_packets rx_bytes rx_packets

    tx_bytes=$(cat "/sys/class/net/$iface/statistics/tx_bytes" 2>/dev/null || echo 0)
    tx_packets=$(cat "/sys/class/net/$iface/statistics/tx_packets" 2>/dev/null || echo 0)
    rx_bytes=$(cat "/sys/class/net/$iface/statistics/rx_bytes" 2>/dev/null || echo 0)
    rx_packets=$(cat "/sys/class/net/$iface/statistics/rx_packets" 2>/dev/null || echo 0)

    echo "$tx_bytes:$tx_packets:$rx_bytes:$rx_packets"
}

# =============================================================================
# 计算瞬时吞吐量
#
# 比较两次采样，计算吞吐量
# 参数：
#   $1 - 接口名
#   $2 - 采样间隔 (秒)
# 返回：tx_kbps:rx_kbps
# =============================================================================
measure_throughput() {
    local iface="$1"
    local interval="${2:-1}"

    local stats1 stats2
    stats1=$(get_traffic_stats "$iface")
    sleep "$interval"
    stats2=$(get_traffic_stats "$iface")

    IFS=':' read -r tx1 _ rx1 _ <<< "$stats1"
    IFS=':' read -r tx2 _ rx2 _ <<< "$stats2"

    local tx_kbps=$(( (tx2 - tx1) * 8 / interval / 1000 ))
    local rx_kbps=$(( (rx2 - rx1) * 8 / interval / 1000 ))

    echo "$tx_kbps:$rx_kbps"
}

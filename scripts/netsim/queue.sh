#!/bin/bash
# =============================================================================
# 网络模拟器 - 队列因果机制模块
#
# 核心原理：通过带宽限制 + 有限队列 + 超额流量，实现真实的拥塞因果链
#
# 因果链模型：
#   到达率 λ > 服务率 μ → 队列堆积 → RTT上升 → 队列满 → 丢包
#
# 与 netem 的区别：
#   netem：直接注入延迟和丢包（效果模拟）
#   本模块：创建带宽瓶颈，让队列自然溢出（因果模拟）
#
# Linux tc 层级：
#   root (htb) → class (带宽分配) → qdisc (fq_codel/pfifo) → netem (传播延迟)
# =============================================================================

source "$(dirname "${BASH_SOURCE[0]}")/config.sh"

# =============================================================================
# 队列配置结构
#
# 使用预定义的瓶颈配置，模拟不同网络环境的带宽限制
# =============================================================================

# 瓶颈配置: "name:rate_kbit:burst_kb:queue_packets:target_ms:description"
#   rate_kbit     - 带宽限制 (kbit/s)，决定服务率 μ
#   burst_kb      - 令牌桶突发 (KB)，允许短时超发
#   queue_packets - 队列深度 (包数)，满后开始丢包
#   target_ms     - fq_codel 目标延迟 (ms)，AQM 开始主动丢包的阈值
#   description   - 场景描述

# 家庭宽带上行（典型 ADSL/低端光纤）
QUEUE_HOME_UPLOAD="home_upload:1500:6:40:15:家庭上行1.5Mbps"

# 移动网络 4G（典型峰值，降低以更容易拥塞）
QUEUE_4G="4g:5000:16:60:10:4G移动网络5Mbps"

# WiFi 拥塞（多用户共享，降低带宽）
QUEUE_WIFI_CONGESTED="wifi_congested:2000:8:25:10:拥塞WiFi-2Mbps"

# 数据中心内网（高带宽但微突发敏感）
QUEUE_DATACENTER="datacenter:50000:32:150:5:数据中心50Mbps"

# 跨国链路（带宽受限 + 高基础延迟）
QUEUE_INTERNATIONAL="international:500:2:15:50:跨国链路0.5Mbps"

# 极端拥塞（测试边界情况）
QUEUE_EXTREME="extreme:300:1:8:100:极端拥塞0.3Mbps"

# =============================================================================
# 解析队列配置
# =============================================================================
parse_queue_config() {
    local config="$1"
    IFS=':' read -r Q_NAME Q_RATE Q_BURST Q_LIMIT Q_TARGET Q_DESC <<< "$config"
}

# =============================================================================
# 设置队列因果机制（完整版）
#
# 层级结构：
#   root: htb (分层令牌桶，控制带宽)
#     └── class 1:10: htb (流量类，设置 rate/ceil)
#           └── qdisc: fq_codel (公平队列 + CoDel AQM)
#                 └── [可选] netem (传播延迟)
#
# 参数：
#   $1 - 网络接口
#   $2 - 队列配置字符串
#   $3 - 基础传播延迟 (ms)，可选
# =============================================================================
setup_queue_htb() {
    local iface="$1"
    local config="$2"
    local prop_delay="${3:-0}"

    parse_queue_config "$config"

    # 应用 lo 接口基础限速
    local effective_rate
    effective_rate=$(get_effective_rate "$iface" "$Q_RATE")
    
    if [ "$effective_rate" != "$Q_RATE" ]; then
        echo "  [lo 限速] 原始速率 ${Q_RATE}kbit/s → 有效速率 ${effective_rate}kbit/s"
    fi

    # 检查是否存在 clsact qdisc（NetPredictor 使用它）
    local has_clsact=false
    if tc qdisc show dev "$iface" 2>/dev/null | grep -q "clsact"; then
        has_clsact=true
        echo "  [兼容模式] 检测到 clsact qdisc，使用 netem rate 限速"
    fi

    if [ "$has_clsact" = true ]; then
        # 兼容模式：使用 netem rate 限速（不破坏 clsact）
        # netem 可以挂载在 clsact 的 egress 方向
        # 先删除可能存在的旧 netem
        tc qdisc del dev "$iface" root netem 2>/dev/null || true
        
        # 使用 tc filter + netem 在 clsact egress 上限速
        # 注意：这种方式限速精度略低于 htb，但能与 BPF 共存
        tc filter del dev "$iface" egress prio 100 2>/dev/null || true
        
        # 添加 netem qdisc 作为 clsact 的子 qdisc（通过 filter）
        # 使用 matchall + action police 做限速
        tc filter add dev "$iface" egress prio 100 protocol all matchall \
            action police rate "${effective_rate}kbit" burst "${Q_BURST}kb" \
            conform-exceed drop/pipe 2>/dev/null || {
            echo "  警告: 无法在 clsact 上添加限速，尝试备用方案..."
            # 备用方案：直接用 netem rate（会影响所有流量）
            tc qdisc add dev "$iface" root netem rate "${effective_rate}kbit" limit "$Q_LIMIT" 2>/dev/null || true
        }
    else
        # 标准模式：使用 HTB（无 clsact 冲突）
        # 清理旧配置
        tc qdisc del dev "$iface" root 2>/dev/null || true

        # 第一层：HTB 根队列规则
        tc qdisc add dev "$iface" root handle 1: htb default 10

        # 第二层：流量类定义
        tc class add dev "$iface" parent 1: classid 1:10 htb \
            rate "${effective_rate}kbit" \
            ceil "${effective_rate}kbit" \
            burst "${Q_BURST}kb"

        # 第三层：叶子队列规则 - fq_codel
        tc qdisc add dev "$iface" parent 1:10 handle 10: fq_codel \
            limit "$Q_LIMIT" \
            target "${Q_TARGET}ms" \
            interval 100ms \
            flows 1024
    fi

    # 可选：添加传播延迟
    if [ "$prop_delay" -gt 0 ]; then
        echo "提示: 传播延迟 ${prop_delay}ms 需要 IFB 支持，暂未启用" >&2
    fi

    echo "$Q_NAME:$effective_rate:$Q_BURST:$Q_LIMIT:$Q_TARGET" > "$CURRENT_CONFIG"
}

# =============================================================================
# 设置队列因果机制（简化版 - 使用 TBF）
#
# TBF (Token Bucket Filter) 更简单，适合只需要限速的场景
#
# 参数：
#   $1 - 网络接口
#   $2 - 速率 (kbit/s)
#   $3 - 令牌桶大小 (KB)
#   $4 - 最大延迟 (ms)，队列满后开始丢包
# =============================================================================
setup_queue_tbf() {
    local iface="$1"
    local rate_kbit="$2"
    local burst_kb="$3"
    local latency_ms="$4"

    # 应用 lo 接口基础限速
    local effective_rate
    effective_rate=$(get_effective_rate "$iface" "$rate_kbit")

    tc qdisc del dev "$iface" root 2>/dev/null || true

    # TBF 核心参数：
    #   rate: 令牌生成速率 = 服务率 μ
    #   burst: 令牌桶容量 = 允许突发量
    #   latency: 最大排队时间 = 队列深度 / 服务率
    #            超过此延迟的包被丢弃
    tc qdisc add dev "$iface" root tbf \
        rate "${effective_rate}kbit" \
        burst "${burst_kb}kb" \
        latency "${latency_ms}ms"
}

# =============================================================================
# 设置混合模式：HTB + netem
#
# 这是兼容现有脚本的过渡方案：
#   - 用 HTB 控制带宽（因果机制）
#   - 用 netem 添加额外的随机效应（补充效果）
#
# 参数：
#   $1 - 网络接口
#   $2 - 速率 (kbit/s)
#   $3 - 队列深度 (包数)
#   $4 - netem 延迟 (ms)
#   $5 - netem 抖动 (ms)
#   $6 - netem 丢包率 (%)
# =============================================================================
setup_queue_hybrid() {
    local iface="$1"
    local rate_kbit="$2"
    local queue_limit="$3"
    local netem_delay="$4"
    local netem_jitter="$5"
    local netem_loss="$6"

    # 应用 lo 接口基础限速
    local effective_rate
    effective_rate=$(get_effective_rate "$iface" "$rate_kbit")

    tc qdisc del dev "$iface" root 2>/dev/null || true

    # 根队列：HTB
    tc qdisc add dev "$iface" root handle 1: htb default 10

    # 流量类：带宽限制
    tc class add dev "$iface" parent 1: classid 1:10 htb \
        rate "${effective_rate}kbit" \
        ceil "${effective_rate}kbit" \
        burst 8kb

    # 子队列：pfifo（简单 FIFO 队列）
    # limit 控制队列深度，满后丢包
    tc qdisc add dev "$iface" parent 1:10 handle 10: pfifo limit "$queue_limit"

    # netem 作为辅助（挂在 pfifo 之后有问题，改用 filter 方式）
    # 注意：这种方式 netem 和 pfifo 是并列的，不是串联的
    # 真正的串联需要 IFB 或者使用 netem 自带的 rate 参数

    # 折中方案：用 netem 的 rate 参数
    if [ "$netem_delay" -gt 0 ] || [ "$netem_loss" -gt 0 ]; then
        tc qdisc del dev "$iface" root 2>/dev/null || true

        local cmd="tc qdisc add dev $iface root netem"
        cmd+=" rate ${effective_rate}kbit"
        cmd+=" limit $queue_limit"
        [ "$netem_delay" -gt 0 ] && cmd+=" delay ${netem_delay}ms ${netem_jitter}ms"
        [ "$netem_loss" -gt 0 ] && cmd+=" loss ${netem_loss}%"

        eval "$cmd"
    fi
}

# =============================================================================
# 动态调整带宽（模拟拥塞演进）
#
# 通过动态调整 HTB rate，模拟可用带宽的变化
# 这是实现"因果拥塞"的关键：降低服务率 → 队列自然堆积
#
# 参数：
#   $1 - 网络接口
#   $2 - 新速率 (kbit/s)
# =============================================================================
adjust_bandwidth() {
    local iface="$1"
    local new_rate="$2"

    # 应用 lo 接口基础限速
    local effective_rate
    effective_rate=$(get_effective_rate "$iface" "$new_rate")

    # 检查是否使用 clsact 兼容模式
    if tc qdisc show dev "$iface" 2>/dev/null | grep -q "clsact"; then
        # clsact 模式：更新 police filter
        tc filter del dev "$iface" egress prio 100 2>/dev/null || true
        tc filter add dev "$iface" egress prio 100 protocol all matchall \
            action police rate "${effective_rate}kbit" burst 16kb \
            conform-exceed drop/pipe 2>/dev/null || true
    else
        # HTB 模式：直接修改 class 的 rate
        tc class change dev "$iface" parent 1: classid 1:10 htb \
            rate "${effective_rate}kbit" \
            ceil "${effective_rate}kbit" 2>/dev/null || true
    fi
}

# =============================================================================
# 获取当前队列状态
#
# 返回格式: "backlog_bytes:backlog_packets:drops:overlimits"
#   backlog_bytes   - 当前队列积压（字节）
#   backlog_packets - 当前队列积压（包数）
#   drops           - 累计丢包数
#   overlimits      - 超限次数（被限速的包数）
# =============================================================================
get_queue_stats() {
    local iface="$1"

    # 解析 tc -s qdisc show 输出
    local stats
    stats=$(tc -s qdisc show dev "$iface" 2>/dev/null | grep -A2 "qdisc")

    local backlog_bytes=0
    local backlog_packets=0
    local drops=0
    local overlimits=0

    # 提取 backlog（使用 sed 替代 grep -oP 以兼容 Alpine/BSD）
    if echo "$stats" | grep -q "backlog"; then
        backlog_bytes=$(echo "$stats" | sed -n 's/.*backlog \([0-9]*\)b.*/\1/p' | head -1)
        backlog_packets=$(echo "$stats" | sed -n 's/.*backlog [0-9]*b \([0-9]*\)p.*/\1/p' | head -1)
    fi

    # 提取 dropped
    if echo "$stats" | grep -q "dropped"; then
        drops=$(echo "$stats" | sed -n 's/.*dropped \([0-9]*\).*/\1/p' | head -1)
    fi

    # 提取 overlimits
    if echo "$stats" | grep -q "overlimits"; then
        overlimits=$(echo "$stats" | sed -n 's/.*overlimits \([0-9]*\).*/\1/p' | head -1)
    fi

    echo "${backlog_bytes:-0}:${backlog_packets:-0}:${drops:-0}:${overlimits:-0}"
}

# =============================================================================
# 计算理论排队延迟
#
# 根据当前积压和服务率，计算理论排队延迟
# 公式：delay = backlog_bytes * 8 / rate_bps
#
# 参数：
#   $1 - 积压字节数
#   $2 - 服务率 (kbit/s)
# 返回：延迟 (微秒)
# =============================================================================
calc_queue_delay_us() {
    local backlog_bytes="$1"
    local rate_kbit="$2"

    if [ "$rate_kbit" -le 0 ]; then
        echo 0
        return
    fi

    # delay_us = backlog_bytes * 8 * 1000 / rate_kbit
    local delay_us=$(( backlog_bytes * 8000 / rate_kbit ))
    echo "$delay_us"
}

# =============================================================================
# 预设场景快捷函数
# =============================================================================

# 家庭上行拥塞场景
setup_home_congestion() {
    local iface="$1"
    setup_queue_htb "$iface" "$QUEUE_HOME_UPLOAD" 0
}

# 4G 网络场景
setup_4g_network() {
    local iface="$1"
    setup_queue_htb "$iface" "$QUEUE_4G" 0
}

# WiFi 拥塞场景
setup_wifi_congestion() {
    local iface="$1"
    setup_queue_htb "$iface" "$QUEUE_WIFI_CONGESTED" 0
}

# 数据中心场景
setup_datacenter() {
    local iface="$1"
    setup_queue_htb "$iface" "$QUEUE_DATACENTER" 0
}

# 跨国链路场景
setup_international() {
    local iface="$1"
    setup_queue_htb "$iface" "$QUEUE_INTERNATIONAL" 0
}

# =============================================================================
# 清理队列配置
# =============================================================================
cleanup_queue() {
    local iface="$1"
    tc qdisc del dev "$iface" root 2>/dev/null || true
    tc qdisc del dev "$iface" ingress 2>/dev/null || true
}

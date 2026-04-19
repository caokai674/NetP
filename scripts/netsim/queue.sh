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

extract_qdisc_block() {
    local stats="$1"
    local handle="$2"

    awk -v handle="$handle" '
        $1 == "qdisc" {
            in_block = ($3 == handle)
        }
        in_block {
            print
        }
    ' <<< "$stats"
}

extract_backlog_bytes_from_stats() {
    local stats="$1"
    local value
    value=$(sed -n 's/.*backlog \([0-9]*\)b.*/\1/p' <<< "$stats" | head -1)
    echo "${value:-0}"
}

extract_backlog_packets_from_stats() {
    local stats="$1"
    local value
    value=$(sed -n 's/.*backlog [0-9]*b \([0-9]*\)p.*/\1/p' <<< "$stats" | head -1)
    echo "${value:-0}"
}

extract_drops_from_stats() {
    local stats="$1"
    local value
    value=$(sed -n 's/.*dropped \([0-9]*\).*/\1/p' <<< "$stats" | head -1)
    echo "${value:-0}"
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
netsim_use_dscp_aware() {
    if [ "${NETSIM_DSCP_AWARE:-0}" = "1" ]; then
        return 0
    fi

    case "${SCENARIO:-}" in
        demo_qos)
            return 0
            ;;
        *)
            return 1
            ;;
    esac
}

setup_queue_police_single() {
    local iface="$1"
    local total_rate="$2"
    local total_burst="$3"

    local burst_bytes=$((total_burst * 1024))
    [ "$burst_bytes" -lt 1600 ] && burst_bytes=1600

    tc filter del dev "$iface" egress prio 65535 2>/dev/null || true
    tc filter add dev "$iface" egress prio 65535 protocol all matchall \
        action police rate "${total_rate}kbit" burst "${burst_bytes}" \
        conform-exceed pass/drop 2>/dev/null || true

    echo "  [兼容模式] 单通道 police: ${total_rate}kbit/s"
}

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
        # =========================================================================
        # clsact 兼容模式 - 与 NetPredictor BPF 程序共存
        # =========================================================================
        #
        # 问题背景：
        #   NetPredictor 使用 clsact egress 挂载 BPF 程序进行数据包监控。
        #   需要在不破坏 BPF 监控的前提下实现 egress 限速。
        #
        # 解决方案：
        #   使用 IFB 虚拟设备实现真正的 DSCP 优先级队列
        #   - 物理接口保留 clsact（BPF 程序）
        #   - IFB 设备运行 HTB + fq_codel（真实排队延迟）
        #
        # =========================================================================

        echo "  [clsact 兼容模式] 检测到 NetPredictor BPF 程序"
        echo "  使用 IFB 方案实现兼容整形"

        # 保存配置信息供后续使用
        CLSACT_COMPAT_MODE=true
        export CLSACT_COMPAT_MODE

        local compat_mode="ifb_single"
        if netsim_use_dscp_aware; then
            compat_mode="ifb_dscp"
        fi

        if setup_queue_ifb "$iface" "$effective_rate" "$Q_BURST" "$Q_LIMIT" "$Q_TARGET" "$compat_mode"; then
            echo "  上行限速: ${effective_rate} kbit/s (IFB + HTB)"
            echo "$Q_NAME:$effective_rate:$Q_BURST:$Q_LIMIT:$Q_TARGET:$compat_mode" > "$CURRENT_CONFIG"
        else
            compat_mode="clsact_single"
            setup_queue_police_single "$iface" "$effective_rate" "$Q_BURST"
            echo "$Q_NAME:$effective_rate:$Q_BURST:$Q_LIMIT:$Q_TARGET:$compat_mode" > "$CURRENT_CONFIG"
        fi

        # 传播延迟现在可以支持了
        if [ "$prop_delay" -gt 0 ]; then
            tc qdisc add dev ifb0 parent 10: handle 100: netem delay "${prop_delay}ms" 2>/dev/null || true
            if [ "$compat_mode" = "ifb_dscp" ]; then
                tc qdisc add dev ifb0 parent 20: handle 200: netem delay "${prop_delay}ms" 2>/dev/null || true
            fi
            echo "  [IFB 模式] 已添加传播延迟: ${prop_delay}ms"
        fi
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

        # 可选：添加传播延迟
        if [ "$prop_delay" -gt 0 ]; then
            echo "提示: 传播延迟 ${prop_delay}ms 需要 IFB 支持，暂未启用" >&2
        fi
        
        echo "$Q_NAME:$effective_rate:$Q_BURST:$Q_LIMIT:$Q_TARGET" > "$CURRENT_CONFIG"
    fi
}

# =============================================================================
# 设置 DSCP 感知的优先级队列（clsact 兼容模式专用）
#
# 核心创新：多层 Police Filter 实现优先级队列
#   - 高优先级通道（DSCP EF/CS7）：80% 带宽配额，2x burst
#   - 低优先级通道（其他流量）：20% 带宽配额，1x burst
#
# 工作原理：
#   1. prio 100 filter 匹配 DSCP EF (0xB8) 和 CS7 (0xE0)
#   2. 高优先级包通过 police 限速后 pass/pipe（继续到下一层）
#   3. prio 200 filter 匹配所有剩余流量（低优先级）
#   4. 低优先级包通过更严格的 police 限速，超限 drop
#
# 参数：
#   $1 - 网络接口
#   $2 - 总带宽 (kbit/s)
#   $3 - 总 burst (KB)
# =============================================================================
setup_queue_dscp_aware() {
    local iface="$1"
    local total_rate="$2"
    local total_burst="$3"

    # 带宽分配策略：80% 高优先级，20% 低优先级
    local high_rate=$((total_rate * 80 / 100))
    local low_rate=$((total_rate * 20 / 100))

    # Burst 计算：高优先级 2x，低优先级 1x
    local high_burst=$((total_burst * 2 * 1024))
    local low_burst=$((total_burst * 1024))
    [ "$high_burst" -lt 1600 ] && high_burst=1600
    [ "$low_burst" -lt 1600 ] && low_burst=1600

    echo "  [DSCP 优先级队列] 高优先级: ${high_rate}kbit/s, 低优先级: ${low_rate}kbit/s"

    # 清理旧的 filter
    tc filter del dev "$iface" egress prio 100 2>/dev/null || true
    tc filter del dev "$iface" egress prio 200 2>/dev/null || true
    tc filter del dev "$iface" egress prio 65535 2>/dev/null || true

    # 高优先级通道 1: DSCP EF (0xB8)
    # TOS 字段掩码 0xfc 用于匹配 DSCP 部分（忽略 ECN 位）
    tc filter add dev "$iface" egress prio 100 protocol ip \
        u32 match ip tos 0xb8 0xfc \
        action police rate "${high_rate}kbit" burst "${high_burst}" \
        conform-exceed pass/pipe 2>/dev/null || {
        echo "  警告: 无法添加 DSCP EF filter"
    }

    # 高优先级通道 2: DSCP CS7 (0xE0)
    tc filter add dev "$iface" egress prio 100 protocol ip \
        u32 match ip tos 0xe0 0xfc \
        action police rate "${high_rate}kbit" burst "${high_burst}" \
        conform-exceed pass/pipe 2>/dev/null || {
        echo "  警告: 无法添加 DSCP CS7 filter"
    }

    # 低优先级通道: 所有其他流量
    # matchall 匹配所有未被前面 filter 处理的包
    tc filter add dev "$iface" egress prio 200 protocol all matchall \
        action police rate "${low_rate}kbit" burst "${low_burst}" \
        conform-exceed pass/drop 2>/dev/null || {
        echo "  警告: 无法添加低优先级 filter"
    }
}

# =============================================================================
# 设置 IFB 优先级队列（clsact 兼容模式专用）
#
# 核心架构：使用 IFB 虚拟设备解决 HTB 与 clsact 的冲突
#   物理接口 (clsact egress) → mirred redirect → IFB (HTB + fq_codel) → 发送
#
# 优势：
#   1. 真实的排队延迟（fq_codel 产生真实 backlog）
#   2. 完整的优先级队列（HTB 分层 + 带宽共享）
#   3. 与 NetPredictor BPF 程序完全兼容
#
# 参数：
#   $1 - 网络接口
#   $2 - 总带宽 (kbit/s)
#   $3 - 总 burst (KB)
#   $4 - 队列深度 (包数)
#   $5 - fq_codel target (ms)
# =============================================================================
setup_queue_ifb() {
    local iface="$1"
    local total_rate="$2"
    local total_burst="$3"
    local queue_limit="$4"
    local queue_target="$5"
    local mode="${6:-ifb_single}"

    # 加载 IFB 模块并启用设备
    if ! modprobe ifb numifbs=1 2>/dev/null; then
        echo "  警告: IFB 模块不可用，无法使用 IFB 兼容模式"
        return 1
    fi

    ip link set dev ifb0 up 2>/dev/null || {
        echo "  错误: 无法启用 ifb0 设备"
        return 1
    }

    # 清理 IFB 旧配置
    tc qdisc del dev ifb0 root 2>/dev/null || true

    # 清理物理接口旧 filter
    tc filter del dev "$iface" egress prio 100 2>/dev/null || true
    tc filter del dev "$iface" egress prio 200 2>/dev/null || true
    tc filter del dev "$iface" egress prio 65535 2>/dev/null || true

    if [ "$mode" = "ifb_dscp" ]; then
        # 在 IFB 上设置 HTB root qdisc
        tc qdisc add dev ifb0 root handle 1: htb default 2

        # 带宽分配：80% 高优先级，20% 低优先级
        local high_rate=$((total_rate * 80 / 100))
        local low_rate=$((total_rate * 20 / 100))

        # 创建 HTB class
        tc class add dev ifb0 parent 1: classid 1:1 htb \
            rate "${high_rate}kbit" ceil "${high_rate}kbit" burst "${total_burst}kb"

        tc class add dev ifb0 parent 1: classid 1:2 htb \
            rate "${low_rate}kbit" ceil "${low_rate}kbit" burst "${total_burst}kb"

        # 叶子队列：fq_codel（产生真实排队延迟）
        tc qdisc add dev ifb0 parent 1:1 handle 10: fq_codel \
            limit "$queue_limit" target "${queue_target}ms" interval 100ms flows 1024

        tc qdisc add dev ifb0 parent 1:2 handle 20: fq_codel \
            limit $((queue_limit / 4)) target "${queue_target}ms" interval 100ms flows 1024

        # 在 IFB 上设置 DSCP 分类器
        tc filter add dev ifb0 parent 1: protocol ip prio 1 \
            u32 match ip tos 0xb8 0xfc flowid 1:1

        tc filter add dev ifb0 parent 1: protocol ip prio 1 \
            u32 match ip tos 0xe0 0xfc flowid 1:1

        tc filter add dev ifb0 parent 1: protocol all prio 2 \
            matchall flowid 1:2

        echo "  [IFB 模式] DSCP 分流: 高优先级 ${high_rate}kbit/s, 低优先级 ${low_rate}kbit/s"
        echo "  [IFB 模式] 队列深度: ${queue_limit} 包, target: ${queue_target}ms"
    else
        tc qdisc add dev ifb0 root handle 1: htb default 1
        tc class add dev ifb0 parent 1: classid 1:1 htb \
            rate "${total_rate}kbit" ceil "${total_rate}kbit" burst "${total_burst}kb"
        tc qdisc add dev ifb0 parent 1:1 handle 10: fq_codel \
            limit "$queue_limit" target "${queue_target}ms" interval 100ms flows 1024

        echo "  [IFB 模式] 单通道整形: ${total_rate}kbit/s"
        echo "  [IFB 模式] 队列深度: ${queue_limit} 包, target: ${queue_target}ms"
    fi

    # 在物理接口上设置 mirred redirect
    tc filter add dev "$iface" egress prio 100 protocol all matchall \
        action mirred egress redirect dev ifb0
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
        # 从配置文件读取 burst 值
        local saved_burst=1
        if [ -f "$CURRENT_CONFIG" ]; then
            saved_burst=$(awk -F: '{print $3}' "$CURRENT_CONFIG" 2>/dev/null)
            [ -z "$saved_burst" ] && saved_burst=1
        fi

        # 检查是否使用 IFB 模式
        if [ -f "$CURRENT_CONFIG" ] && grep -q "ifb_dscp" "$CURRENT_CONFIG"; then
            # IFB 模式：修改 IFB 上的 HTB class
            local high_rate=$((effective_rate * 80 / 100))
            local low_rate=$((effective_rate * 20 / 100))

            tc class change dev ifb0 parent 1: classid 1:1 htb \
                rate "${high_rate}kbit" ceil "${high_rate}kbit" burst "${saved_burst}kb" 2>/dev/null || true

            tc class change dev ifb0 parent 1: classid 1:2 htb \
                rate "${low_rate}kbit" ceil "${low_rate}kbit" burst "${saved_burst}kb" 2>/dev/null || true

        elif [ -f "$CURRENT_CONFIG" ] && grep -q "ifb_single" "$CURRENT_CONFIG"; then
            tc class change dev ifb0 parent 1: classid 1:1 htb \
                rate "${effective_rate}kbit" ceil "${effective_rate}kbit" burst "${saved_burst}kb" 2>/dev/null || true

        elif [ -f "$CURRENT_CONFIG" ] && grep -q "clsact_dscp" "$CURRENT_CONFIG"; then
            # DSCP 感知模式：重新设置多层 filter
            setup_queue_dscp_aware "$iface" "$effective_rate" "$saved_burst"
        elif [ -f "$CURRENT_CONFIG" ] && grep -q "clsact_single" "$CURRENT_CONFIG"; then
            setup_queue_police_single "$iface" "$effective_rate" "$saved_burst"
        else
            # 传统单层 police 模式
            tc filter del dev "$iface" egress prio 65535 2>/dev/null || true

            local burst_bytes=$((saved_burst * 1024))
            [ "$burst_bytes" -lt 1600 ] && burst_bytes=1600

            tc filter add dev "$iface" egress prio 65535 protocol all matchall \
                action police rate "${effective_rate}kbit" burst "${burst_bytes}" \
                conform-exceed pass/drop 2>/dev/null || true
        fi

        # 更新配置文件中的速率
        if [ -f "$CURRENT_CONFIG" ]; then
            local old_config
            old_config=$(cat "$CURRENT_CONFIG")
            local new_config
            new_config=$(echo "$old_config" | awk -F: -v rate="$effective_rate" 'BEGIN{OFS=":"} {$2=rate; print}')
            echo "$new_config" > "$CURRENT_CONFIG"
        fi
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
# 返回格式: "backlog_bytes:backlog_packets:drops:overlimits:high_pkts:high_drops:low_pkts:low_drops"
#   backlog_bytes   - 当前队列积压（字节）
#   backlog_packets - 当前队列积压（包数）
#   drops           - 累计丢包数
#   overlimits      - 超限次数（被限速的包数）
#   high_pkts       - 高优先级包数（DSCP 模式）
#   high_drops      - 高优先级丢包数（DSCP 模式）
#   low_pkts        - 低优先级包数（DSCP 模式）
#   low_drops       - 低优先级丢包数（DSCP 模式）
# =============================================================================
get_queue_stats() {
    local iface="$1"

    local backlog_bytes=0
    local backlog_packets=0
    local drops=0
    local overlimits=0
    local high_pkts=0
    local high_drops=0
    local low_pkts=0
    local low_drops=0

    # 检查是否使用 IFB 模式
    if [ -f "$CURRENT_CONFIG" ] && grep -q "ifb_dscp" "$CURRENT_CONFIG"; then
        # IFB 模式：从 IFB 设备读取统计
        local ifb_stats
        ifb_stats=$(tc -s qdisc show dev ifb0 2>/dev/null)
        local high_qdisc_stats
        high_qdisc_stats=$(extract_qdisc_block "$ifb_stats" "10:")
        local low_qdisc_stats
        low_qdisc_stats=$(extract_qdisc_block "$ifb_stats" "20:")

        # 从 HTB class 读取统计
        local class1_stats
        class1_stats=$(tc -s class show dev ifb0 classid 1:1 2>/dev/null)
        local class2_stats
        class2_stats=$(tc -s class show dev ifb0 classid 1:2 2>/dev/null)

        # 解析高优先级统计
        if [ -n "$class1_stats" ]; then
            high_pkts=$(echo "$class1_stats" | sed -n 's/.*Sent [0-9]* bytes \([0-9]*\) pkt.*/\1/p')
            high_drops=$(echo "$class1_stats" | sed -n 's/.*dropped \([0-9]*\).*/\1/p')
        fi

        # 解析低优先级统计
        if [ -n "$class2_stats" ]; then
            low_pkts=$(echo "$class2_stats" | sed -n 's/.*Sent [0-9]* bytes \([0-9]*\) pkt.*/\1/p')
            low_drops=$(echo "$class2_stats" | sed -n 's/.*dropped \([0-9]*\).*/\1/p')
        fi

        # 从 fq_codel 读取 backlog
        if [ -n "$ifb_stats" ]; then
            backlog_bytes=$(( $(extract_backlog_bytes_from_stats "$high_qdisc_stats") + $(extract_backlog_bytes_from_stats "$low_qdisc_stats") ))
            backlog_packets=$(( $(extract_backlog_packets_from_stats "$high_qdisc_stats") + $(extract_backlog_packets_from_stats "$low_qdisc_stats") ))
            high_drops=$(extract_drops_from_stats "$high_qdisc_stats")
            low_drops=$(extract_drops_from_stats "$low_qdisc_stats")
        fi

        drops=$((${high_drops:-0} + ${low_drops:-0}))

        echo "${backlog_bytes:-0}:${backlog_packets:-0}:${drops:-0}:${overlimits:-0}:${high_pkts:-0}:${high_drops:-0}:${low_pkts:-0}:${low_drops:-0}"
        return
    elif [ -f "$CURRENT_CONFIG" ] && grep -q "ifb_single" "$CURRENT_CONFIG"; then
        local ifb_stats
        ifb_stats=$(tc -s qdisc show dev ifb0 2>/dev/null)
        local qdisc_stats
        qdisc_stats=$(extract_qdisc_block "$ifb_stats" "10:")

        local class_stats
        class_stats=$(tc -s class show dev ifb0 classid 1:1 2>/dev/null)

        if [ -n "$class_stats" ]; then
            low_pkts=$(echo "$class_stats" | sed -n 's/.*Sent [0-9]* bytes \([0-9]*\) pkt.*/\1/p')
            low_drops=$(echo "$class_stats" | sed -n 's/.*dropped \([0-9]*\).*/\1/p')
        fi

        if [ -n "$ifb_stats" ]; then
            backlog_bytes=$(extract_backlog_bytes_from_stats "$qdisc_stats")
            backlog_packets=$(extract_backlog_packets_from_stats "$qdisc_stats")
            low_drops=$(extract_drops_from_stats "$qdisc_stats")
        fi

        drops=${low_drops:-0}
        echo "${backlog_bytes:-0}:${backlog_packets:-0}:${drops:-0}:${overlimits:-0}:0:0:${low_pkts:-0}:${low_drops:-0}"
        return
    fi

    # 检查是否使用 clsact 兼容模式
    if tc qdisc show dev "$iface" 2>/dev/null | grep -q "clsact"; then
        # 检查是否使用 DSCP 感知模式
        if [ -f "$CURRENT_CONFIG" ] && grep -q "clsact_dscp" "$CURRENT_CONFIG"; then
            # DSCP 感知模式：收集多层 filter 统计
            local high_stats
            high_stats=$(tc -s filter show dev "$iface" egress prio 100 2>/dev/null)

            local low_stats
            low_stats=$(tc -s filter show dev "$iface" egress prio 200 2>/dev/null)

            # 解析高优先级统计（两个 filter 的总和）
            if [ -n "$high_stats" ]; then
                local sent_pkts
                sent_pkts=$(echo "$high_stats" | grep -o "Sent [0-9]* bytes [0-9]* pkt" | awk '{sum+=$4} END {print sum+0}')
                high_pkts=$sent_pkts

                local dropped
                dropped=$(echo "$high_stats" | sed -n 's/.*dropped \([0-9]*\).*/\1/p' | awk '{sum+=$1} END {print sum+0}')
                high_drops=$dropped
            fi

            # 解析低优先级统计
            if [ -n "$low_stats" ]; then
                low_pkts=$(echo "$low_stats" | grep -o "Sent [0-9]* bytes [0-9]* pkt" | awk '{print $4}')
                low_drops=$(echo "$low_stats" | sed -n 's/.*dropped \([0-9]*\).*/\1/p' | head -1)
            fi

            # 总丢包数和超限次数
            drops=$((high_drops + low_drops))
            overlimits=$(echo "$low_stats" | sed -n 's/.*overlimits \([0-9]*\).*/\1/p' | head -1)

            echo "0:0:${drops:-0}:${overlimits:-0}:${high_pkts:-0}:${high_drops:-0}:${low_pkts:-0}:${low_drops:-0}"
            return
        else
            # 传统单层 police 模式
            local filter_stats
            filter_stats=$(tc -s filter show dev "$iface" egress prio 65535 2>/dev/null)

            if echo "$filter_stats" | grep -q "dropped"; then
                drops=$(echo "$filter_stats" | sed -n 's/.*dropped \([0-9]*\).*/\1/p' | head -1)
            fi
            if echo "$filter_stats" | grep -q "overlimits"; then
                overlimits=$(echo "$filter_stats" | sed -n 's/.*overlimits \([0-9]*\).*/\1/p' | head -1)
            fi

            echo "0:0:${drops:-0}:${overlimits:-0}:0:0:0:0"
            return
        fi
    fi

    # 标准 HTB 模式：解析 tc -s qdisc show 输出
    local stats
    stats=$(tc -s qdisc show dev "$iface" 2>/dev/null | grep -A2 "qdisc")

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

    echo "${backlog_bytes:-0}:${backlog_packets:-0}:${drops:-0}:${overlimits:-0}:0:0:0:0"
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

    # 清理 IFB 设备
    if ip link show ifb0 2>/dev/null | grep -q "UP"; then
        tc qdisc del dev ifb0 root 2>/dev/null || true
        ip link set dev ifb0 down 2>/dev/null || true
        echo "  [IFB] 已清理 ifb0 设备"
    fi

    # 检查是否使用 clsact 兼容模式
    if tc qdisc show dev "$iface" 2>/dev/null | grep -q "clsact"; then
        # clsact 兼容模式：
        # - 删除所有 egress filter（prio 100, 200, 65535）
        # - 不删除 clsact（保护 BPF 程序）
        tc filter del dev "$iface" egress prio 100 2>/dev/null || true
        tc filter del dev "$iface" egress prio 200 2>/dev/null || true
        tc filter del dev "$iface" egress prio 65535 2>/dev/null || true

        echo "  [clsact 兼容模式] 已清理所有 filter，clsact qdisc 保持不变"
    else
        # 标准 HTB 模式：正常清理
        tc qdisc del dev "$iface" root 2>/dev/null || true
        tc qdisc del dev "$iface" ingress 2>/dev/null || true
    fi
}

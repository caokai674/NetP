#!/bin/bash
# =============================================================================
# 网络模拟器 - IFB (Intermediate Functional Block) 模块
#
# 用途：对下行流量（ingress）进行限速
#
# 原理：
#   1. 创建 IFB 虚拟设备
#   2. 在目标接口上配置 ingress qdisc
#   3. 用 tc filter 把入站流量镜像到 IFB 设备
#   4. 在 IFB 设备上用 htb/fq_codel 限速
#
# 流量路径：
#   互联网 → eth0(ingress) → mirred → ifb0(egress) → htb限速 → 协议栈
#
# =============================================================================

source "$(dirname "${BASH_SOURCE[0]}")/config.sh"

# IFB 设备名称
IFB_DEV="ifb0"

# =============================================================================
# 检查 IFB 模块是否可用
# =============================================================================
check_ifb_available() {
    # 尝试加载 ifb 内核模块
    if ! lsmod | grep -q "^ifb"; then
        modprobe ifb numifbs=1 2>/dev/null || {
            echo -e "${RED}错误: 无法加载 ifb 内核模块${NC}" >&2
            echo "请确保内核支持 IFB：sudo modprobe ifb" >&2
            return 1
        }
    fi
    return 0
}

# =============================================================================
# 设置 IFB 下行限速
#
# 参数：
#   $1 - 物理网络接口（如 eth0, wlp6s0）
#   $2 - 下行带宽限制 (kbit/s)
#   $3 - 令牌桶突发 (KB)
#   $4 - 队列深度 (包数)
#   $5 - fq_codel target (ms)
# =============================================================================
setup_ifb_ingress() {
    local iface="$1"
    local rate_kbit="${2:-5000}"
    local burst_kb="${3:-16}"
    local queue_limit="${4:-30}"
    local target_ms="${5:-15}"

    # 应用 lo 接口基础限速
    local effective_rate
    effective_rate=$(get_effective_rate "$iface" "$rate_kbit")
    
    if [ "$effective_rate" != "$rate_kbit" ]; then
        echo "  [lo 限速] 原始速率 ${rate_kbit}kbit/s → 有效速率 ${effective_rate}kbit/s"
    fi

    echo "正在配置下行流量限速 (IFB)..."

    # 1. 检查 IFB 模块
    check_ifb_available || return 1

    # 2. 强制清理旧配置（确保彻底删除）
    tc qdisc del dev "$iface" ingress 2>/dev/null || true
    tc qdisc del dev "$IFB_DEV" root 2>/dev/null || true
    ip link set "$IFB_DEV" down 2>/dev/null || true
    ip link del "$IFB_DEV" 2>/dev/null || true
    sleep 0.1  # 等待内核释放资源

    # 3. 启用 IFB 设备
    ip link add "$IFB_DEV" type ifb 2>/dev/null || true
    ip link set "$IFB_DEV" up

    # 4. 在物理接口上添加 ingress qdisc
    # 检查是否存在 clsact qdisc（netpredictor 使用它）
    local has_clsact=false
    local ingress_parent="ffff:"
    
    # 调试：显示当前 qdisc 配置
    echo "  当前 qdisc 配置:"
    tc qdisc show dev "$iface" 2>&1 | sed 's/^/    /'
    
    if tc qdisc show dev "$iface" 2>/dev/null | grep -q "clsact"; then
        has_clsact=true
        ingress_parent="ffff:fff2"  # clsact ingress 的 parent handle
        echo "  检测到 clsact qdisc，将使用 clsact ingress"
        echo "  [安全] 保持 clsact qdisc 不变，以保护 NetPredictor BPF 程序"
    else
        # 没有 clsact，添加独立的 ingress qdisc
        # 清理可能存在的旧 ingress qdisc
        # 注意：不要删除 clsact，它可能正在被其他程序使用！
        tc qdisc del dev "$iface" ingress 2>/dev/null || true
        sleep 0.2
        
        tc qdisc add dev "$iface" handle ffff: ingress 2>&1 || {
            echo -e "${RED}错误: 无法在 $iface 上添加 ingress qdisc${NC}" >&2
            echo "当前 qdisc:" >&2
            tc qdisc show dev "$iface" 2>&1 | sed 's/^/  /' >&2
            echo "尝试: sudo tc qdisc del dev $iface ingress" >&2
            return 1
        }
    fi

    # 5. 将入站流量重定向到 IFB 设备
    # action mirred egress redirect: 把匹配的包复制到 ifb0 的 egress
    # 先清理可能存在的旧 filter
    tc filter del dev "$iface" parent "$ingress_parent" 2>/dev/null || true
    
    tc filter add dev "$iface" parent "$ingress_parent" protocol ip u32 match u32 0 0 \
        action mirred egress redirect dev "$IFB_DEV"

    # 也处理 IPv6 流量
    tc filter add dev "$iface" parent "$ingress_parent" protocol ipv6 u32 match u32 0 0 \
        action mirred egress redirect dev "$IFB_DEV" 2>/dev/null || true

    # 6. 在 IFB 设备上配置 HTB + fq_codel（与 queue.sh 类似）
    tc qdisc add dev "$IFB_DEV" root handle 1: htb default 10

    tc class add dev "$IFB_DEV" parent 1: classid 1:10 htb \
        rate "${effective_rate}kbit" \
        ceil "${effective_rate}kbit" \
        burst "${burst_kb}kb"

    tc qdisc add dev "$IFB_DEV" parent 1:10 handle 10: fq_codel \
        limit "$queue_limit" \
        target "${target_ms}ms" \
        interval 100ms \
        flows 1024

    echo "  IFB 设备: $IFB_DEV"
    echo "  下行带宽: ${effective_rate} kbit/s"
    echo "  令牌桶突发: ${burst_kb} KB"
    echo "  队列深度: ${queue_limit} 包"
    echo "  目标延迟: ${target_ms} ms"

    return 0
}

# =============================================================================
# 动态调整下行带宽
#
# 参数：
#   $1 - 网络接口（用于 lo 限速检查）
#   $2 - 新速率 (kbit/s)
# =============================================================================
adjust_ifb_bandwidth() {
    local iface="$1"
    local new_rate="$2"

    # 应用 lo 接口基础限速
    local effective_rate
    effective_rate=$(get_effective_rate "$iface" "$new_rate")

    tc class change dev "$IFB_DEV" parent 1: classid 1:10 htb \
        rate "${effective_rate}kbit" \
        ceil "${effective_rate}kbit" 2>/dev/null || true
}

# =============================================================================
# 获取 IFB 队列统计
#
# 返回格式: "backlog_bytes:backlog_packets:drops:overlimits"
# =============================================================================
get_ifb_queue_stats() {
    local stats
    stats=$(tc -s qdisc show dev "$IFB_DEV" 2>/dev/null | grep -A2 "qdisc")

    local backlog_bytes=0
    local backlog_packets=0
    local drops=0
    local overlimits=0

    if echo "$stats" | grep -q "backlog"; then
        backlog_bytes=$(echo "$stats" | sed -n 's/.*backlog \([0-9]*\)b.*/\1/p' | head -1)
        backlog_packets=$(echo "$stats" | sed -n 's/.*backlog [0-9]*b \([0-9]*\)p.*/\1/p' | head -1)
    fi

    if echo "$stats" | grep -q "dropped"; then
        drops=$(echo "$stats" | sed -n 's/.*dropped \([0-9]*\).*/\1/p' | head -1)
    fi

    if echo "$stats" | grep -q "overlimits"; then
        overlimits=$(echo "$stats" | sed -n 's/.*overlimits \([0-9]*\).*/\1/p' | head -1)
    fi

    echo "${backlog_bytes:-0}:${backlog_packets:-0}:${drops:-0}:${overlimits:-0}"
}

# =============================================================================
# 清理 IFB 配置
# =============================================================================
cleanup_ifb_ingress() {
    local iface="$1"

    # 检查是否使用 clsact（不要删除 clsact，只删除 filter）
    if tc qdisc show dev "$iface" 2>/dev/null | grep -q "clsact"; then
        # 只删除我们添加的 filter，保留 clsact qdisc
        tc filter del dev "$iface" parent ffff:fff2 2>/dev/null || true
    else
        # 删除独立的 ingress qdisc
        tc qdisc del dev "$iface" ingress 2>/dev/null || true
    fi

    # 删除 IFB 设备的 qdisc
    tc qdisc del dev "$IFB_DEV" root 2>/dev/null || true

    # 关闭 IFB 设备
    ip link set "$IFB_DEV" down 2>/dev/null || true
    ip link del "$IFB_DEV" 2>/dev/null || true
}

# =============================================================================
# 检查 IFB 是否已配置
# =============================================================================
is_ifb_configured() {
    ip link show "$IFB_DEV" &>/dev/null && \
    tc qdisc show dev "$IFB_DEV" 2>/dev/null | grep -q "htb"
}


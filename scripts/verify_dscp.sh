#!/bin/bash
# =============================================================================
# DSCP 标记验证脚本
#
# 功能：验证 NetPredictor 是否正确标记 DSCP 字段
#
# 使用方法：
#   sudo ./scripts/verify_dscp.sh [接口] [抓包数量]
#
# 示例：
#   sudo ./scripts/verify_dscp.sh eth0 1000
# =============================================================================

set -e

INTERFACE="${1:-lo}"
PACKET_COUNT="${2:-1000}"
CAPTURE_FILE="/tmp/dscp_capture_$$.pcap"
TCPDUMP_SNAPLEN=128

echo "=========================================="
echo "DSCP 标记验证"
echo "=========================================="
echo "接口: $INTERFACE"
echo "抓包数量: $PACKET_COUNT"
echo ""

# 检查 tcpdump 是否安装
if ! command -v tcpdump &> /dev/null; then
    echo "错误: tcpdump 未安装"
    exit 1
fi

# 抓取 DSCP 标记的包
echo "正在抓取 DSCP EF (0xB8) 和 CS7 (0xE0) 标记的数据包..."
timeout 30 tcpdump -i "$INTERFACE" -s "$TCPDUMP_SNAPLEN" -c "$PACKET_COUNT" -w "$CAPTURE_FILE" \
    'ip[1] & 0xfc = 0xb8 or ip[1] & 0xfc = 0xe0' 2>/dev/null || true

# 统计抓到的包数
if [ -f "$CAPTURE_FILE" ]; then
    captured=0
    captured=$(tcpdump -r "$CAPTURE_FILE" 2>/dev/null | wc -l)

    echo ""
    echo "抓取结果: $captured 个 DSCP 标记的数据包"

    # 对比 BPF 统计
    if command -v bpftool &> /dev/null; then
        echo ""
        echo "BPF 统计对比:"
        bpftool map dump name stats_map 2>/dev/null | grep -A1 "key: 5" || echo "无法读取 BPF 统计"
    fi

    # 清理
    rm -f "$CAPTURE_FILE"
else
    echo "未抓取到任何数据包"
fi

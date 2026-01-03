#!/bin/bash
# =============================================================================
# 上行流量测试脚本
# 自动检查 iperf3 服务端并生成测试流量（不限带宽，全速发送）
# =============================================================================

# 默认使用本地，可指定远程服务器 IP
# 用法: ./upload.sh <服务器IP> [时长] [并行流]
TARGET="${1:-127.0.0.1}"
DURATION="${2:-120}"
PARALLEL="${3:-4}"

# 检查 iperf3 服务端是否运行
check_server() {
    if netstat -tlnp 2>/dev/null | grep -q ":5201" || \
       ss -tlnp 2>/dev/null | grep -q ":5201"; then
        return 0
    fi
    return 1
}

# 启动 iperf3 服务端（后台运行）
start_server() {
    echo "正在启动 iperf3 服务端..."
    iperf3 -s > /dev/null 2>&1 &
    SERVER_PID=$!
    sleep 1
    
    if kill -0 $SERVER_PID 2>/dev/null; then
        echo "✓ iperf3 服务端已启动 (PID: $SERVER_PID)"
        echo "  提示: 测试结束后可用 'kill $SERVER_PID' 停止服务端"
        return 0
    else
        echo "✗ 无法启动 iperf3 服务端"
        return 1
    fi
}

# 主逻辑
echo "═══════════════════════════════════════════════════════════════"
echo "  上行流量测试（全速模式）"
echo "═══════════════════════════════════════════════════════════════"
echo "  目标: $TARGET"
echo "  带宽: 不限制（全速发送）"
echo "  时长: ${DURATION}秒"
echo "  并行流: $PARALLEL"
echo ""

# 检查服务端
if ! check_server; then
    echo "⚠️  iperf3 服务端未运行，正在自动启动..."
    if ! start_server; then
        echo ""
        echo "✗ 无法启动 iperf3 服务端"
        echo "请手动启动: iperf3 -s"
        exit 1
    fi
else
    echo "✓ iperf3 服务端已运行"
fi

echo ""
echo "开始生成上行流量..."
echo ""

# 运行测试（无 -b 参数，不限带宽）
iperf3 -4 -c "$TARGET" -t "$DURATION" -P "$PARALLEL"

EXIT_CODE=$?

echo ""
if [ $EXIT_CODE -eq 0 ]; then
    echo "✓ 测试完成！"
else
    echo "✗ 测试失败 (退出码: $EXIT_CODE)"
fi

exit $EXIT_CODE

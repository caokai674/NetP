#!/bin/bash
# =============================================================================
# NetPredictor A/B 对照测试框架
#
# 功能：自动化对比有/无 NetPredictor 的性能差异
#
# 使用方法：
#   sudo ./scripts/netsim_ab_test.sh [接口] [场景] [时长]
#
# 示例：
#   sudo ./scripts/netsim_ab_test.sh eth0 progressive 60
# =============================================================================

set -e

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"

# 加载模块
source "$SCRIPT_DIR/netsim/config.sh"
source "$SCRIPT_DIR/netsim/queue.sh"

# =============================================================================
# 参数解析
# =============================================================================
INTERFACE="${1:-lo}"
SCENARIO="${2:-progressive}"
DURATION="${3:-60}"

if [[ "$1" == "--help" ]] || [[ "$1" == "-h" ]]; then
    echo "用法: $0 [接口] [场景] [时长]"
    echo ""
    echo "功能: A/B 对照测试，对比有/无 NetPredictor 的性能差异"
    echo ""
    echo "参数:"
    echo "  接口    网络接口名 (默认: lo)"
    echo "  场景    测试场景 (默认: progressive)"
    echo "  时长    每组测试时长（秒）(默认: 60)"
    echo ""
    echo "示例:"
    echo "  sudo $0 eth0 progressive 60"
    exit 0
fi

# 结果文件
BASELINE_RESULT="/tmp/netpredictor_baseline_$$.txt"
TREATMENT_RESULT="/tmp/netpredictor_treatment_$$.txt"

# =============================================================================
# 运行对照组（无 NetPredictor）
# =============================================================================
run_baseline() {
    echo "=========================================="
    echo "运行对照组（无 NetPredictor）"
    echo "=========================================="

    # 确保 NetPredictor 未运行
    pkill -9 netpredictor 2>/dev/null || true
    sleep 2

    # 启动网络模拟器
    "$SCRIPT_DIR/netsim_causal.sh" "$INTERFACE" 5 "$DURATION" "$SCENARIO" &
    local sim_pid=$!

    # 等待测试完成
    sleep "$DURATION"

    # 收集统计
    local stats
    stats=$(get_queue_stats "$INTERFACE")
    echo "$stats" > "$BASELINE_RESULT"

    # 清理
    kill $sim_pid 2>/dev/null || true
    cleanup_queue "$INTERFACE"

    echo "对照组测试完成"
}

# =============================================================================
# 运行实验组（有 NetPredictor）
# =============================================================================
run_treatment() {
    echo "=========================================="
    echo "运行实验组（有 NetPredictor）"
    echo "=========================================="

    # 启动 NetPredictor
    if [ -f "$SCRIPT_DIR/../netpredictor" ]; then
        "$SCRIPT_DIR/../netpredictor" "$INTERFACE" &
        local np_pid=$!
        sleep 2
    else
        echo "错误: 找不到 netpredictor 可执行文件"
        exit 1
    fi

    # 启动网络模拟器
    "$SCRIPT_DIR/netsim_causal.sh" "$INTERFACE" 5 "$DURATION" "$SCENARIO" &
    local sim_pid=$!

    # 等待测试完成
    sleep "$DURATION"

    # 收集统计
    local stats
    stats=$(get_queue_stats "$INTERFACE")
    echo "$stats" > "$TREATMENT_RESULT"

    # 清理
    kill $sim_pid 2>/dev/null || true
    kill $np_pid 2>/dev/null || true
    cleanup_queue "$INTERFACE"

    echo "实验组测试完成"
}

# =============================================================================
# 对比结果
# =============================================================================
compare_results() {
    echo ""
    echo "=========================================="
    echo "A/B 测试结果对比"
    echo "=========================================="

    # 读取结果
    local baseline_stats
    local treatment_stats
    baseline_stats=$(cat "$BASELINE_RESULT")
    treatment_stats=$(cat "$TREATMENT_RESULT")

    # 解析统计数据
    local b_backlog b_pkts b_drops b_overlimits b_high_pkts b_high_drops b_low_pkts b_low_drops
    IFS=':' read -r b_backlog b_pkts b_drops b_overlimits b_high_pkts b_high_drops b_low_pkts b_low_drops <<< "$baseline_stats"

    local t_backlog t_pkts t_drops t_overlimits t_high_pkts t_high_drops t_low_pkts t_low_drops
    IFS=':' read -r t_backlog t_pkts t_drops t_overlimits t_high_pkts t_high_drops t_low_pkts t_low_drops <<< "$treatment_stats"

    # 计算改善率
    local drop_improvement=0
    if [ "$b_drops" -gt 0 ]; then
        drop_improvement=$(( (b_drops - t_drops) * 100 / b_drops ))
    fi

    local overlimit_improvement=0
    if [ "$b_overlimits" -gt 0 ]; then
        overlimit_improvement=$(( (b_overlimits - t_overlimits) * 100 / b_overlimits ))
    fi

    # 显示结果
    echo "┌─────────────────────────────────────────────────────────────┐"
    echo "│              NetPredictor A/B 测试结果                       │"
    echo "├─────────────────────────────────────────────────────────────┤"
    printf "│ 场景: %-20s    时长: %3d秒                  │\n" "$SCENARIO" "$DURATION"
    echo "├─────────────────────────────────────────────────────────────┤"
    printf "│ 丢包数 (对照组):       %8d                          │\n" "$b_drops"
    printf "│ 丢包数 (实验组):       %8d                          │\n" "$t_drops"
    printf "│ 改善:                  %3d%%                              │\n" "$drop_improvement"
    echo "├─────────────────────────────────────────────────────────────┤"
    printf "│ 超限次数 (对照组):     %8d                          │\n" "$b_overlimits"
    printf "│ 超限次数 (实验组):     %8d                          │\n" "$t_overlimits"
    printf "│ 改善:                  %3d%%                              │\n" "$overlimit_improvement"
    echo "└─────────────────────────────────────────────────────────────┘"

    # 清理临时文件
    rm -f "$BASELINE_RESULT" "$TREATMENT_RESULT"
}

# =============================================================================
# 主流程
# =============================================================================
main() {
    echo "NetPredictor A/B 对照测试"
    echo "接口: $INTERFACE"
    echo "场景: $SCENARIO"
    echo "时长: $DURATION 秒/组"
    echo ""

    # 运行对照组
    run_baseline
    sleep 5

    # 运行实验组
    run_treatment
    sleep 5

    # 对比结果
    compare_results
}

main

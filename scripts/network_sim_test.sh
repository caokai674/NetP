#!/bin/bash
# =============================================================================
# NetPredictor 网络环境模拟测试脚本
#
# 功能：模拟各种复杂网络条件，测试 AI 预测效果
# 使用：sudo ./scripts/network_sim_test.sh [接口名] [测试场景]
#
# 测试场景：
#   1 - 正常网络 (基线测试)
#   2 - 高延迟网络 (100ms)
#   3 - 网络抖动 (延迟波动)
#   4 - 随机丢包 (5%)
#   5 - 综合恶劣条件
#   all - 运行所有场景
# =============================================================================

set -e

# 颜色定义
RED='\033[0;31m'
GREEN='\033[0;32m'
YELLOW='\033[1;33m'
BLUE='\033[0;34m'
CYAN='\033[0;36m'
NC='\033[0m' # No Color

# 配置参数
INTERFACE="${1:-lo}"          # 默认使用 lo 接口
SCENARIO="${2:-all}"          # 默认运行所有场景
SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
PROJECT_DIR="$(dirname "$SCRIPT_DIR")"
TEST_DURATION=10              # 每个场景测试时长(秒)
PING_TARGET="127.0.0.1"       # ping 目标

# 如果使用真实网卡，改为外部地址
if [ "$INTERFACE" != "lo" ]; then
    PING_TARGET="8.8.8.8"
fi

# =============================================================================
# 辅助函数
# =============================================================================

print_header() {
    echo ""
    echo -e "${CYAN}============================================${NC}"
    echo -e "${CYAN}  $1${NC}"
    echo -e "${CYAN}============================================${NC}"
}

print_info() {
    echo -e "${BLUE}[INFO]${NC} $1"
}

print_success() {
    echo -e "${GREEN}[OK]${NC} $1"
}

print_warning() {
    echo -e "${YELLOW}[WARN]${NC} $1"
}

print_error() {
    echo -e "${RED}[ERROR]${NC} $1"
}

# 检查 root 权限
check_root() {
    if [ "$EUID" -ne 0 ]; then
        print_error "请使用 sudo 运行此脚本"
        exit 1
    fi
}

# 清理网络模拟设置
cleanup_netem() {
    print_info "清理网络模拟配置..."
    tc qdisc del dev "$INTERFACE" root 2>/dev/null || true
    tc qdisc del dev "$INTERFACE" clsact 2>/dev/null || true
}

# 设置网络模拟条件
setup_netem() {
    local delay="$1"
    local jitter="$2"
    local loss="$3"
    local description="$4"

    cleanup_netem

    print_info "配置网络条件: $description"

    if [ -n "$delay" ] || [ -n "$loss" ]; then
        local cmd="tc qdisc add dev $INTERFACE root netem"
        [ -n "$delay" ] && cmd="$cmd delay ${delay}ms"
        [ -n "$jitter" ] && cmd="$cmd ${jitter}ms"
        [ -n "$loss" ] && cmd="$cmd loss ${loss}%"

        eval "$cmd"
        print_success "网络模拟已配置"
    fi
}

# 挂载 eBPF 程序
attach_ebpf() {
    print_info "挂载 eBPF 程序到 $INTERFACE..."

    # 添加 clsact qdisc
    tc qdisc add dev "$INTERFACE" clsact 2>/dev/null || true

    # 挂载 eBPF
    tc filter add dev "$INTERFACE" egress bpf da obj "$PROJECT_DIR/src/bpf/core.bpf.o" sec tc 2>/dev/null

    print_success "eBPF 程序已挂载"
}

# 读取统计数据
get_stats() {
    local stats_id
    stats_id=$(bpftool map list 2>/dev/null | grep "name stats_map" | awk '{print $1}' | tr -d ':')

    if [ -n "$stats_id" ]; then
        bpftool map dump id "$stats_id" 2>/dev/null
    else
        echo "{}"
    fi
}

# 生成流量
generate_traffic() {
    local duration="$1"
    local type="$2"

    print_info "生成 $type 流量 (${duration}秒)..."

    case "$type" in
        "ping")
            ping -c "$duration" -i 0.5 "$PING_TARGET" > /dev/null 2>&1 &
            ;;
        "mixed")
            # 混合流量：ping + curl + nc
            ping -c $((duration * 2)) -i 0.5 "$PING_TARGET" > /dev/null 2>&1 &

            # 如果是本地接口，启动简单的 TCP 服务
            if [ "$INTERFACE" = "lo" ]; then
                # 启动临时服务器
                (echo "test data" | nc -l 12345 > /dev/null 2>&1) &
                sleep 1
                for i in $(seq 1 "$duration"); do
                    echo "request $i" | nc -w 1 127.0.0.1 12345 2>/dev/null || true
                    sleep 0.5
                done &
            fi
            ;;
        "burst")
            # 突发流量
            for i in $(seq 1 3); do
                ping -c 10 -i 0.1 "$PING_TARGET" > /dev/null 2>&1
                sleep 2
            done &
            ;;
    esac
}

# 运行单个测试场景
run_scenario() {
    local name="$1"
    local delay="$2"
    local jitter="$3"
    local loss="$4"
    local traffic_type="$5"
    local description="$6"

    print_header "场景: $name"
    echo -e "${YELLOW}$description${NC}"
    echo ""

    # 配置网络条件
    if [ -n "$delay" ] || [ -n "$loss" ]; then
        setup_netem "$delay" "$jitter" "$loss" "$name"
    fi

    # 挂载 eBPF
    attach_ebpf

    # 记录初始统计
    local stats_before
    stats_before=$(get_stats)

    # 生成流量
    generate_traffic "$TEST_DURATION" "$traffic_type"

    # 等待流量生成完成
    sleep $((TEST_DURATION + 2))

    # 获取最终统计
    local stats_after
    stats_after=$(get_stats)

    # 显示结果
    echo ""
    echo -e "${GREEN}=== 测试结果 ===${NC}"

    # 解析统计数据
    local packets predicted qos_applied high_risk
    packets=$(echo "$stats_after" | grep -A1 '"key": 0' | grep "value" | awk -F': ' '{print $2}' | tr -d ',')
    predicted=$(echo "$stats_after" | grep -A1 '"key": 1' | grep "value" | awk -F': ' '{print $2}' | tr -d ',')
    qos_applied=$(echo "$stats_after" | grep -A1 '"key": 2' | grep "value" | awk -F': ' '{print $2}' | tr -d ',')
    high_risk=$(echo "$stats_after" | grep -A1 '"key": 3' | grep "value" | awk -F': ' '{print $2}' | tr -d ',')

    echo "  处理包数:     ${packets:-0}"
    echo "  AI预测次数:   ${predicted:-0}"
    echo "  QoS提权次数:  ${qos_applied:-0}"
    echo "  高风险检测:   ${high_risk:-0}"

    # 计算预测覆盖率
    if [ -n "$packets" ] && [ "$packets" -gt 0 ]; then
        local coverage
        coverage=$(echo "scale=1; ${predicted:-0} * 100 / $packets" | bc)
        echo "  预测覆盖率:   ${coverage}%"
    fi

    echo ""

    # 清理
    cleanup_netem
}

# =============================================================================
# 测试场景定义
# =============================================================================

scenario_normal() {
    run_scenario \
        "正常网络 (基线)" \
        "" "" "" \
        "ping" \
        "无任何网络干扰，测试系统基线性能"
}

scenario_high_latency() {
    run_scenario \
        "高延迟网络" \
        "100" "10" "" \
        "mixed" \
        "模拟远程服务器连接 (100ms±10ms延迟)"
}

scenario_jitter() {
    run_scenario \
        "网络抖动" \
        "50" "40" "" \
        "mixed" \
        "模拟无线网络环境 (50ms±40ms 高抖动)"
}

scenario_packet_loss() {
    run_scenario \
        "随机丢包" \
        "20" "5" "5" \
        "burst" \
        "模拟拥塞网络 (5%随机丢包)"
}

scenario_harsh() {
    run_scenario \
        "恶劣网络条件" \
        "150" "50" "10" \
        "burst" \
        "模拟极端条件 (150ms延迟 + 50ms抖动 + 10%丢包)"
}

# =============================================================================
# 主程序
# =============================================================================

main() {
    check_root

    print_header "NetPredictor 网络模拟测试"
    echo "接口: $INTERFACE"
    echo "场景: $SCENARIO"
    echo "目标: $PING_TARGET"
    echo ""

    # 检查 eBPF 程序是否存在
    if [ ! -f "$PROJECT_DIR/src/bpf/core.bpf.o" ]; then
        print_error "找不到 eBPF 程序，请先运行 make"
        exit 1
    fi

    # 清理旧配置
    cleanup_netem

    # 运行测试场景
    case "$SCENARIO" in
        1|normal)
            scenario_normal
            ;;
        2|latency)
            scenario_high_latency
            ;;
        3|jitter)
            scenario_jitter
            ;;
        4|loss)
            scenario_packet_loss
            ;;
        5|harsh)
            scenario_harsh
            ;;
        all)
            scenario_normal
            sleep 2
            scenario_high_latency
            sleep 2
            scenario_jitter
            sleep 2
            scenario_packet_loss
            sleep 2
            scenario_harsh
            ;;
        *)
            print_error "未知场景: $SCENARIO"
            echo "可用场景: 1(normal), 2(latency), 3(jitter), 4(loss), 5(harsh), all"
            exit 1
            ;;
    esac

    # 最终清理
    cleanup_netem

    print_header "测试完成"
    print_success "所有测试场景已完成"
}

# 捕获退出信号，确保清理
trap cleanup_netem EXIT

# 运行主程序
main "$@"

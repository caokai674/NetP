#!/bin/bash

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
source "$SCRIPT_DIR/common.sh"

INTERFACE=""
TARGET=""
PROFILE="predictive"
WARMUP=20
DURATION=0
SAVE_DIR=""
CAPTURE_DSCP="auto"
STARTUP_MODE="warm"
WEIGHT_FILE="/var/netpredictor/weights.bin"
BACKUP_WEIGHT_FILE=""
WEIGHT_EXISTED=0

usage() {
    cat <<HELP
用法:
  $0 IFACE --target HOST [--profile predictive|qos|defense] [--warmup SEC] [--duration SEC] [--save-dir DIR] [--capture-dscp auto|on|off] [--startup-mode warm|cold]
HELP
}

parse_args() {
    if [ $# -lt 1 ]; then
        usage
        exit 1
    fi
    if [ "$1" = "-h" ] || [ "$1" = "--help" ]; then
        usage
        exit 0
    fi
    INTERFACE="$1"
    shift

    while [ $# -gt 0 ]; do
        case "$1" in
            --target) TARGET="$2"; shift 2 ;;
            --profile) PROFILE="$2"; shift 2 ;;
            --warmup) WARMUP="$2"; shift 2 ;;
            --duration) DURATION="$2"; shift 2 ;;
            --save-dir) SAVE_DIR="$2"; shift 2 ;;
            --capture-dscp) CAPTURE_DSCP="$2"; shift 2 ;;
            --startup-mode) STARTUP_MODE="$2"; shift 2 ;;
            -h|--help) usage; exit 0 ;;
            *) fail "未知参数: $1" ;;
        esac
    done

    [ -n "$TARGET" ] || fail "必须指定 --target"
    [[ "$WARMUP" =~ ^[0-9]+$ ]] || fail "--warmup 必须为数字"
    [[ "$DURATION" =~ ^[0-9]+$ ]] || fail "--duration 必须为数字"
    if [ "$DURATION" -eq 0 ]; then
        case "$PROFILE" in
            predictive) DURATION=70 ;;
            qos)        DURATION=60 ;;
            defense)    DURATION=45 ;;
            *) fail "未知 profile: $PROFILE" ;;
        esac
    fi
    case "$PROFILE" in
        predictive|qos|defense) ;;
        *) fail "未知 profile: $PROFILE" ;;
    esac
    case "$CAPTURE_DSCP" in
        auto|on|off) ;;
        *) fail "--capture-dscp 仅支持 auto|on|off" ;;
    esac
    case "$STARTUP_MODE" in
        warm|cold) ;;
        *) fail "--startup-mode 仅支持 warm|cold" ;;
    esac
    if [ -z "$SAVE_DIR" ]; then
        SAVE_DIR=$(default_save_dir "demo_${PROFILE}")
    fi
}

profile_to_scenario() {
    case "$1" in
        predictive) echo "demo_predictive" ;;
        qos)        echo "demo_qos" ;;
        defense)    echo "demo_defense" ;;
        *)          return 1 ;;
    esac
}

cleanup() {
    local code=$?
    if [ -n "${TRAFFIC_PID:-}" ] && kill -0 "$TRAFFIC_PID" 2>/dev/null; then kill "$TRAFFIC_PID" 2>/dev/null || true; fi
    if [ -n "${NETSIM_PID:-}" ] && kill -0 "$NETSIM_PID" 2>/dev/null; then kill "$NETSIM_PID" 2>/dev/null || true; fi
    if [ -n "${METRICS_PID:-}" ] && kill -0 "$METRICS_PID" 2>/dev/null; then kill "$METRICS_PID" 2>/dev/null || true; fi
    if [ -n "${NETPREDICTOR_PID:-}" ] && kill -0 "$NETPREDICTOR_PID" 2>/dev/null; then kill "$NETPREDICTOR_PID" 2>/dev/null || true; fi
    restore_weights
    printf '\n'
    exit "$code"
}

ensure_no_running_netpredictor() {
    local pids
    pids=$(pgrep -x netpredictor 2>/dev/null || true)
    [ -z "$pids" ] || fail "检测到已有 netpredictor 进程在运行，请先停止后再执行 run_demo"
}

prepare_cold_weights() {
    if [ "$STARTUP_MODE" != "cold" ]; then
        return
    fi

    BACKUP_WEIGHT_FILE="$SAVE_DIR/weights.bin.bak"
    if [ -f "$WEIGHT_FILE" ]; then
        WEIGHT_EXISTED=1
        cp "$WEIGHT_FILE" "$BACKUP_WEIGHT_FILE"
        rm -f "$WEIGHT_FILE"
    else
        WEIGHT_EXISTED=0
    fi
}

restore_weights() {
    if [ "$STARTUP_MODE" != "cold" ]; then
        return
    fi

    if [ "$WEIGHT_EXISTED" -eq 1 ] && [ -f "$BACKUP_WEIGHT_FILE" ]; then
        cp "$BACKUP_WEIGHT_FILE" "$WEIGHT_FILE"
    elif [ "$WEIGHT_EXISTED" -eq 0 ]; then
        rm -f "$WEIGHT_FILE"
    fi
}

render_status() {
    local latest_file="$SAVE_DIR/latest.env"
    if [ ! -f "$latest_file" ]; then
        printf '\r[demo:%s] warmup=%ss | waiting for metrics...' "$PROFILE" "$WARMUP"
        return
    fi
    # shellcheck disable=SC1090
    source "$latest_file"
    printf '\r[demo:%s] %3ss | q=%4sp | drop=%-6s | ovl=%-6s | qos=%-6s | clone=%-6s | gate=%-6s%% | rtt=%-7sms | tp=%-7sMbps' \
        "$PROFILE" "${ELAPSED:-0}" "${BACKLOG_PKTS:-0}" "${DROPS:-0}" "${OVERLIMITS:-0}" \
        "${QOS_APPLIED:-0}" "${CLONE_SENT:-0}" "${GATING_FAST_RATIO:-0}" "${RTT_AVG_MS:-0}" "${THROUGHPUT_AVG_MBPS:-0}"
}

main() {
    parse_args "$@"
    local scenario
    scenario=$(profile_to_scenario "$PROFILE")

    if [ -n "${NETSIM_RUN_ID:-}" ]; then
        set_netsim_run_id "$NETSIM_RUN_ID"
    else
        set_netsim_run_id "$(default_netsim_run_id "run_demo_${PROFILE}")"
    fi
    ensure_dir "$SAVE_DIR"
    ensure_dir "$SAVE_DIR/traffic"
    ensure_tool sudo

    trap cleanup EXIT INT TERM

    log_info "保存目录: $SAVE_DIR"
    log_info "预检查远端 iperf3 和路由"
    "$SCRIPT_DIR/traffic.sh" --interface "$INTERFACE" --target "$TARGET" --duration 3 --profile "$PROFILE" --out-dir "$SAVE_DIR/traffic" --precheck-only

    ensure_no_running_netpredictor
    prepare_cold_weights
    log_info "启动 NetPredictor"
    (
        cd "$ROOT_DIR"
        ./netpredictor "$INTERFACE" --silent >"$SAVE_DIR/netpredictor.log" 2>&1
    ) &
    NETPREDICTOR_PID=$!
    sleep 2
    kill -0 "$NETPREDICTOR_PID" 2>/dev/null || fail "netpredictor 启动失败，请查看 $SAVE_DIR/netpredictor.log"

    if [ "$WARMUP" -gt 0 ]; then
        log_info "热身 ${WARMUP}s"
        sleep "$WARMUP"
    fi

    log_info "启动指标采样"
    "$SCRIPT_DIR/metrics.sh" --interface "$INTERFACE" --duration "$DURATION" --out-dir "$SAVE_DIR" --capture-dscp "$CAPTURE_DSCP" --label treatment --scenario "$scenario" &
    METRICS_PID=$!

    log_info "启动因果场景 $scenario"
    "$ROOT_DIR/scripts/netsim_causal.sh" --interface "$INTERFACE" --scenario "$scenario" --duration "$DURATION" --quiet --csv "$SAVE_DIR/netsim.csv" --label treatment >"$SAVE_DIR/netsim.log" 2>&1 &
    NETSIM_PID=$!
    sleep 1

    log_info "启动自动流量"
    "$SCRIPT_DIR/traffic.sh" --interface "$INTERFACE" --target "$TARGET" --duration "$DURATION" --profile "$PROFILE" --out-dir "$SAVE_DIR/traffic" >"$SAVE_DIR/traffic.log" 2>&1 &
    TRAFFIC_PID=$!

    while kill -0 "$NETSIM_PID" 2>/dev/null || kill -0 "$METRICS_PID" 2>/dev/null; do
        render_status
        sleep 1
    done
    printf '\n'

    wait "$TRAFFIC_PID"
    wait "$NETSIM_PID"
    wait "$METRICS_PID"
    kill "$NETPREDICTOR_PID" 2>/dev/null || true
    wait "$NETPREDICTOR_PID" 2>/dev/null || true
    NETPREDICTOR_PID=""

    "$SCRIPT_DIR/report.sh" --run-dir "$SAVE_DIR" --label treatment >/dev/null
    log_info "演示完成，摘要如下:"
    cat "$SAVE_DIR/summary.txt"
}

main "$@"

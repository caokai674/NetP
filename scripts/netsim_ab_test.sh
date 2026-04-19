#!/bin/bash
# =============================================================================
# NetPredictor A/B 对照测试框架
# =============================================================================

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
ROOT_DIR="$(cd "$SCRIPT_DIR/.." && pwd)"
source "$ROOT_DIR/scripts/demo/common.sh"

INTERFACE="lo"
SCENARIO="progressive"
DURATION=60
TARGET=""
PROFILE=""
WARMUP=20
STARTUP_MODE="warm"
SAVE_DIR=""
CAPTURE_DSCP="auto"
WEIGHT_FILE="/var/netpredictor/weights.bin"
BACKUP_WEIGHT_FILE=""
WEIGHT_EXISTED=0
ACTIVE_NETPREDICTOR_PID=""

usage() {
    cat <<HELP
用法:
  $0 [接口] [场景] [时长] --target HOST [--profile PROFILE] [--warmup SEC] [--startup-mode warm|cold] [--save-dir DIR] [--capture-dscp auto|on|off]

示例:
  sudo $0 eth0 demo_predictive 70 --target 192.168.1.10 --warmup 20 --startup-mode warm
HELP
}

scenario_to_profile() {
    case "$1" in
        demo_qos) echo "qos" ;;
        demo_defense) echo "defense" ;;
        *) echo "predictive" ;;
    esac
}

parse_args() {
    local positional=()
    while [ $# -gt 0 ]; do
        case "$1" in
            --target) TARGET="$2"; shift 2 ;;
            --profile) PROFILE="$2"; shift 2 ;;
            --warmup) WARMUP="$2"; shift 2 ;;
            --startup-mode) STARTUP_MODE="$2"; shift 2 ;;
            --save-dir) SAVE_DIR="$2"; shift 2 ;;
            --capture-dscp) CAPTURE_DSCP="$2"; shift 2 ;;
            -h|--help) usage; exit 0 ;;
            --*) fail "未知参数: $1" ;;
            *) positional+=("$1"); shift ;;
        esac
    done

    [ ${#positional[@]} -ge 1 ] && INTERFACE="${positional[0]}"
    [ ${#positional[@]} -ge 2 ] && SCENARIO="${positional[1]}"
    [ ${#positional[@]} -ge 3 ] && DURATION="${positional[2]}"

    [ -n "$TARGET" ] || fail "必须指定 --target"
    [[ "$WARMUP" =~ ^[0-9]+$ ]] || fail "--warmup 必须为数字"
    [[ "$DURATION" =~ ^[0-9]+$ ]] || fail "时长必须为数字"

    if [ -z "$PROFILE" ]; then
        PROFILE=$(scenario_to_profile "$SCENARIO")
    fi
    case "$PROFILE" in
        predictive|qos|defense) ;;
        *) fail "未知 profile: $PROFILE" ;;
    esac
    if [ -z "$SAVE_DIR" ]; then
        SAVE_DIR=$(default_save_dir "ab_${SCENARIO}")
    fi
    case "$STARTUP_MODE" in
        warm|cold) ;;
        *) fail "--startup-mode 仅支持 warm|cold" ;;
    esac
    case "$CAPTURE_DSCP" in
        auto|on|off) ;;
        *) fail "--capture-dscp 仅支持 auto|on|off" ;;
    esac
}

cleanup_all() {
    local code=$?
    if [ -n "${ACTIVE_NETPREDICTOR_PID:-}" ] && kill -0 "$ACTIVE_NETPREDICTOR_PID" 2>/dev/null; then
        kill "$ACTIVE_NETPREDICTOR_PID" 2>/dev/null || true
        wait "$ACTIVE_NETPREDICTOR_PID" 2>/dev/null || true
    fi
    cleanup_queue "$INTERFACE" 2>/dev/null || true
    restore_weights
    exit "$code"
}

ensure_no_running_netpredictor() {
    local pids
    pids=$(pgrep -x netpredictor 2>/dev/null || true)
    [ -z "$pids" ] || fail "检测到已有 netpredictor 进程在运行，请先停止后再执行 A/B"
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

run_phase() {
    local label="$1"
    local phase_dir="$SAVE_DIR/$label"
    local phase_run_id
    phase_run_id=$(default_netsim_run_id "ab_${SCENARIO}_${label}")

    set_netsim_run_id "$phase_run_id"
    ensure_dir "$phase_dir"
    ensure_dir "$phase_dir/traffic"

    log_info "[$label] 预检查远端 iperf3"
    "$ROOT_DIR/scripts/demo/traffic.sh" --interface "$INTERFACE" --target "$TARGET" --duration 3 --profile "$PROFILE" --out-dir "$phase_dir/traffic" --precheck-only

    local np_pid=""
    ensure_no_running_netpredictor
    if [ "$label" = "treatment" ]; then
        log_info "[$label] 启动 NetPredictor"
        (
            cd "$ROOT_DIR"
            ./netpredictor "$INTERFACE" --silent >"$phase_dir/netpredictor.log" 2>&1
        ) &
        np_pid=$!
        ACTIVE_NETPREDICTOR_PID="$np_pid"
        sleep 2
        kill -0 "$np_pid" 2>/dev/null || fail "[$label] netpredictor 启动失败"

        if [ "$WARMUP" -gt 0 ]; then
            log_info "[$label] 热身 ${WARMUP}s"
            sleep "$WARMUP"
        fi
    fi

    log_info "[$label] 启动指标采样"
    "$ROOT_DIR/scripts/demo/metrics.sh" --interface "$INTERFACE" --duration "$DURATION" --out-dir "$phase_dir" --capture-dscp "$CAPTURE_DSCP" --label "$label" --scenario "$SCENARIO" &
    local metrics_pid=$!

    log_info "[$label] 启动因果场景"
    "$ROOT_DIR/scripts/netsim_causal.sh" --interface "$INTERFACE" --scenario "$SCENARIO" --duration "$DURATION" --quiet --csv "$phase_dir/netsim.csv" --label "$label" >"$phase_dir/netsim.log" 2>&1 &
    local netsim_pid=$!
    sleep 1

    log_info "[$label] 启动自动流量"
    "$ROOT_DIR/scripts/demo/traffic.sh" --interface "$INTERFACE" --target "$TARGET" --duration "$DURATION" --profile "$PROFILE" --out-dir "$phase_dir/traffic" >"$phase_dir/traffic.log" 2>&1 &
    local traffic_pid=$!

    wait "$traffic_pid"
    wait "$netsim_pid"
    wait "$metrics_pid"

    if [ -n "$np_pid" ]; then
        kill "$np_pid" 2>/dev/null || true
        wait "$np_pid" 2>/dev/null || true
        ACTIVE_NETPREDICTOR_PID=""
    fi

    "$ROOT_DIR/scripts/demo/report.sh" --run-dir "$phase_dir" --label "$label" >/dev/null
    log_info "[$label] 摘要:"
    cat "$phase_dir/summary.txt"
}

compare_results() {
    python3 - "$SAVE_DIR/baseline/summary.json" "$SAVE_DIR/treatment/summary.json" "$SAVE_DIR" <<'PY'
import json, os, sys
baseline_path, treatment_path, out_dir = sys.argv[1:4]
with open(baseline_path) as f:
    b = json.load(f)
with open(treatment_path) as f:
    t = json.load(f)

def pct_lower_is_better(bv, tv):
    if bv <= 0:
        return 0.0
    return round((bv - tv) * 100.0 / bv, 2)

def pct_higher_is_better(bv, tv):
    if bv <= 0:
        return 0.0 if tv <= 0 else 100.0
    return round((tv - bv) * 100.0 / bv, 2)

compare = {
    "drops_improvement_pct": pct_lower_is_better(b["queue_drops_final"], t["queue_drops_final"]),
    "overlimits_improvement_pct": pct_lower_is_better(b["queue_overlimits_final"], t["queue_overlimits_final"]),
    "real_loss_improvement_pct": pct_lower_is_better(b["bpf_real_loss_final"], t["bpf_real_loss_final"]),
    "rtt_improvement_pct": pct_lower_is_better(b["bpf_rtt_avg_ms_final"], t["bpf_rtt_avg_ms_final"]),
    "throughput_improvement_pct": pct_higher_is_better(b["iperf_receiver_mbps_total"], t["iperf_receiver_mbps_total"]),
    "baseline": b,
    "treatment": t,
}

with open(os.path.join(out_dir, "compare.json"), "w") as f:
    json.dump(compare, f, indent=2, sort_keys=True)

lines = [
    f"scenario: {t['scenario']}",
    f"drop improvement: {compare['drops_improvement_pct']}% ({b['queue_drops_final']} -> {t['queue_drops_final']})",
    f"overlimit improvement: {compare['overlimits_improvement_pct']}% ({b['queue_overlimits_final']} -> {t['queue_overlimits_final']})",
    f"real loss improvement: {compare['real_loss_improvement_pct']}% ({b['bpf_real_loss_final']} -> {t['bpf_real_loss_final']})",
    f"RTT improvement: {compare['rtt_improvement_pct']}% ({b['bpf_rtt_avg_ms_final']} -> {t['bpf_rtt_avg_ms_final']} ms)",
    f"throughput improvement: {compare['throughput_improvement_pct']}% ({b['iperf_receiver_mbps_total']} -> {t['iperf_receiver_mbps_total']} Mbps)",
    f"treatment qos/clone/block: {t['bpf_qos_applied_final']} / {t['bpf_clone_sent_final']} / {t['bpf_clone_blocked_final']}",
    f"treatment gating fast avg: {t['bpf_gating_fast_ratio_avg']}%",
    f"treatment dscp packets: {t['dscp_packets']} ({t['dscp_capture']})",
]
with open(os.path.join(out_dir, "compare.txt"), "w") as f:
    f.write("\n".join(lines) + "\n")
PY

    log_info "A/B 对比完成:"
    cat "$SAVE_DIR/compare.txt"
}

main() {
    parse_args "$@"
    ensure_dir "$SAVE_DIR"
    trap cleanup_all EXIT INT TERM

    log_info "保存目录: $SAVE_DIR"
    log_info "接口: $INTERFACE"
    log_info "场景: $SCENARIO"
    log_info "流量 profile: $PROFILE"
    log_info "时长: $DURATION 秒/组"
    log_info "启动模式: $STARTUP_MODE"

    run_phase baseline
    sleep 3

    prepare_cold_weights
    run_phase treatment
    restore_weights
    sleep 1

    compare_results
}

main "$@"

#!/usr/bin/env bash

set -Eeuo pipefail

ROOT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"

SERVER_IP="${1:-154.9.26.148}"
IFACE="${2:-ens17}"
RUN_ROOT="${3:-$ROOT_DIR/logs/diag_$(date +%Y%m%d_%H%M%S)}"

PRECHECK_SEC=3
IPERF_SEC=20
NETSIM_SEC=45
RUN_DEMO_SEC=70

NETPREDICTOR_PID=""
NETSIM_PID=""
SAMPLER_PID=""

usage() {
    cat <<'EOF'
Usage:
  ./diag.sh [SERVER_IP] [IFACE] [OUTPUT_DIR]

Examples:
  ./diag.sh
  ./diag.sh 154.9.26.148 ens17
  ./diag.sh 154.9.26.148 ens17 ./logs/diag_manual
EOF
}

log() {
    echo "[INFO] $*"
}

warn() {
    echo "[WARN] $*" >&2
}

need_tool() {
    command -v "$1" >/dev/null 2>&1 || {
        echo "[ERROR] Missing dependency: $1" >&2
        exit 1
    }
}

stop_pid() {
    local pid="$1"
    if [ -n "$pid" ] && kill -0 "$pid" 2>/dev/null; then
        kill "$pid" 2>/dev/null || true
        wait "$pid" 2>/dev/null || true
    fi
}

cleanup() {
    stop_pid "${SAMPLER_PID:-}"
    stop_pid "${NETSIM_PID:-}"
    stop_pid "${NETPREDICTOR_PID:-}"
}

capture_state() {
    local name="$1"
    local out="$RUN_ROOT/${name}.txt"
    {
        echo "===== $name ====="
        echo "time: $(date -Is)"
        echo
        echo "[ip route]"
        ip route get "$SERVER_IP" 2>&1 || true
        echo
        echo "[ip link]"
        ip link show dev "$IFACE" 2>&1 || true
        echo
        echo "[qdisc]"
        sudo tc qdisc show dev "$IFACE" 2>&1 || true
        echo
        echo "[qdisc stats]"
        sudo tc -s qdisc show dev "$IFACE" 2>&1 || true
        echo
        echo "[egress filters]"
        sudo tc filter show dev "$IFACE" egress 2>&1 || true
        echo
        echo "[egress filter stats]"
        sudo tc -s filter show dev "$IFACE" egress 2>&1 || true
        echo
        echo "[ifb0 link]"
        ip link show dev ifb0 2>&1 || true
        echo
        echo "[ifb0 qdisc stats]"
        sudo tc -s qdisc show dev ifb0 2>&1 || true
        echo
        echo "[ifb0 class stats]"
        sudo tc -s class show dev ifb0 2>&1 || true
        echo
        echo "[bpftool prog list]"
        if command -v bpftool >/dev/null 2>&1; then
            sudo bpftool prog list 2>&1 || true
        else
            echo "bpftool not installed"
        fi
        echo
        echo "[bpftool map list]"
        if command -v bpftool >/dev/null 2>&1; then
            sudo bpftool map list 2>&1 || true
        else
            echo "bpftool not installed"
        fi
        echo
        echo "[dmesg tail]"
        sudo dmesg | tail -n 80 2>&1 || true
    } > "$out"
}

start_sampler() {
    local name="$1"
    local out="$RUN_ROOT/${name}_sampler.txt"
    (
        for ((i=0; i<120; i++)); do
            {
                echo "===== sample $i ====="
                echo "time: $(date -Is)"
                sudo tc -s qdisc show dev "$IFACE" 2>&1 || true
                echo
                sudo tc -s filter show dev "$IFACE" egress 2>&1 || true
                echo
                sudo tc -s qdisc show dev ifb0 2>&1 || true
                echo
                sudo tc -s class show dev ifb0 2>&1 || true
                echo
            } >> "$out"
            sleep 1
        done
    ) &
    SAMPLER_PID="$!"
}

run_iperf_case() {
    local name="$1"
    shift
    local out="$RUN_ROOT/${name}.log"
    log "Running iperf case: $name"
    (
        set +e
        "$@" > "$out" 2>&1
        echo >> "$out"
        echo "[exit_code] $?" >> "$out"
    )
}

ensure_binary() {
    if [ ! -x "$ROOT_DIR/netpredictor" ]; then
        log "netpredictor not ready, building project"
        (cd "$ROOT_DIR" && make cleanall && make)
    fi
}

record_env() {
    {
        echo "time=$(date -Is)"
        echo "root_dir=$ROOT_DIR"
        echo "server_ip=$SERVER_IP"
        echo "iface=$IFACE"
        echo
        echo "[uname]"
        uname -a || true
        echo
        echo "[route]"
        ip route get "$SERVER_IP" || true
        echo
        echo "[tools]"
        for tool in sudo ip tc iperf3 timeout modprobe python3 bpftool; do
            printf '%s: ' "$tool"
            command -v "$tool" || true
        done
        echo
        echo "[weights]"
        ls -l /var/netpredictor/weights.bin || true
    } > "$RUN_ROOT/env.txt"
}

baseline_case() {
    capture_state "00_before_baseline"
    run_iperf_case "01_baseline_iperf" \
        iperf3 -4 -c "$SERVER_IP" -t "$IPERF_SEC" -P 4 -i 1
    capture_state "01_after_baseline"
}

netpredictor_only_case() {
    log "Starting NetPredictor only case"
    sudo "$ROOT_DIR/netpredictor" "$IFACE" --silent > "$RUN_ROOT/02_netpredictor_only.netpredictor.log" 2>&1 &
    NETPREDICTOR_PID="$!"
    sleep 3
    capture_state "02_netpredictor_only_before_iperf"
    run_iperf_case "02_netpredictor_only_iperf" \
        iperf3 -4 -c "$SERVER_IP" -t "$IPERF_SEC" -P 4 -i 1
    capture_state "02_netpredictor_only_after_iperf"
    stop_pid "$NETPREDICTOR_PID"
    NETPREDICTOR_PID=""
}

netsim_only_case() {
    log "Starting netsim only case"
    sudo "$ROOT_DIR/scripts/netsim_causal.sh" \
        --interface "$IFACE" \
        --scenario demo_predictive \
        --duration "$NETSIM_SEC" \
        --quiet \
        --csv "$RUN_ROOT/03_netsim_only.csv" \
        --label diag > "$RUN_ROOT/03_netsim_only.netsim.log" 2>&1 &
    NETSIM_PID="$!"
    sleep 5
    start_sampler "03_netsim_only"
    capture_state "03_netsim_only_before_iperf"
    run_iperf_case "03_netsim_only_iperf" \
        iperf3 -4 -c "$SERVER_IP" -t "$IPERF_SEC" -P 4 -i 1
    stop_pid "$SAMPLER_PID"
    SAMPLER_PID=""
    wait "$NETSIM_PID" || true
    NETSIM_PID=""
    capture_state "03_netsim_only_after_iperf"
}

run_demo_case() {
    log "Starting combined run_demo case"
    start_sampler "04_run_demo"
    (
        set +e
        timeout 180 sudo "$ROOT_DIR/scripts/demo/run_demo.sh" "$IFACE" \
            --target "$SERVER_IP" \
            --profile predictive \
            --duration "$RUN_DEMO_SEC" \
            --warmup 0 \
            --capture-dscp off \
            --save-dir "$RUN_ROOT/04_run_demo" > "$RUN_ROOT/04_run_demo.wrapper.log" 2>&1
        echo "$?" > "$RUN_ROOT/04_run_demo.exit_code"
    )
    stop_pid "$SAMPLER_PID"
    SAMPLER_PID=""
    capture_state "04_run_demo_after"
}

collect_summary() {
    {
        echo "diagnostic_root=$RUN_ROOT"
        echo
        echo "Key files:"
        echo "  env.txt"
        echo "  01_baseline_iperf.log"
        echo "  02_netpredictor_only_iperf.log"
        echo "  03_netsim_only_iperf.log"
        echo "  04_run_demo.wrapper.log"
        echo
        echo "Quick grep:"
        echo "--- baseline ---"
        grep -E "receiver|sender|bits/sec|error|failed|warning" "$RUN_ROOT/01_baseline_iperf.log" 2>/dev/null || true
        echo
        echo "--- netpredictor only ---"
        grep -E "receiver|sender|bits/sec|error|failed|warning" "$RUN_ROOT/02_netpredictor_only_iperf.log" 2>/dev/null || true
        echo
        echo "--- netsim only ---"
        grep -E "receiver|sender|bits/sec|error|failed|warning" "$RUN_ROOT/03_netsim_only_iperf.log" 2>/dev/null || true
        echo
        echo "--- run_demo wrapper ---"
        grep -E "ERROR|WARN|failed|Traffic|iperf|demo:|tp=" "$RUN_ROOT/04_run_demo.wrapper.log" 2>/dev/null || true
        echo
        if [ -f "$RUN_ROOT/04_run_demo/traffic.log" ]; then
            echo "--- run_demo traffic.log ---"
            sed -n '1,200p' "$RUN_ROOT/04_run_demo/traffic.log"
            echo
        fi
        if [ -f "$RUN_ROOT/04_run_demo/traffic/tcp_bulk.log" ]; then
            echo "--- run_demo traffic/tcp_bulk.log ---"
            sed -n '1,200p' "$RUN_ROOT/04_run_demo/traffic/tcp_bulk.log"
            echo
        fi
        if [ -f "$RUN_ROOT/04_run_demo/netpredictor.log" ]; then
            echo "--- run_demo netpredictor.log ---"
            tail -n 120 "$RUN_ROOT/04_run_demo/netpredictor.log"
            echo
        fi
        if [ -f "$RUN_ROOT/04_run_demo/netsim.log" ]; then
            echo "--- run_demo netsim.log ---"
            sed -n '1,200p' "$RUN_ROOT/04_run_demo/netsim.log"
            echo
        fi
    } > "$RUN_ROOT/summary.txt"
}

main() {
    if [ "${1:-}" = "-h" ] || [ "${1:-}" = "--help" ]; then
        usage
        exit 0
    fi

    need_tool sudo
    need_tool ip
    need_tool tc
    need_tool iperf3
    need_tool timeout
    need_tool python3

    mkdir -p "$RUN_ROOT"
    ensure_binary
    record_env

    trap cleanup EXIT INT TERM

    log "Diagnostic output: $RUN_ROOT"
    log "Server IP: $SERVER_IP"
    log "Interface: $IFACE"

    run_iperf_case "00_precheck_iperf" \
        iperf3 -4 -c "$SERVER_IP" -t "$PRECHECK_SEC" -P 1 -i 1

    baseline_case
    netpredictor_only_case
    netsim_only_case
    run_demo_case
    collect_summary

    log "Done"
    log "Check: $RUN_ROOT/summary.txt"
}

main "$@"

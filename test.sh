#!/usr/bin/env bash

set -euo pipefail

ROOT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"

DURATION_PER_PHASE="${DURATION_PER_PHASE:-120}"
WARMUP_SECONDS=0
STARTUP_MODE="warm"
CAPTURE_DSCP="off"
PREWARM_DURATION="${PREWARM_DURATION:-120}"

usage() {
    cat <<'EOF'
Usage:
  ./test.sh IFACE TARGET_IP [OUTPUT_DIR]

Example:
  ./test.sh eth0 1.2.3.4
  ./test.sh eth0 1.2.3.4 ./logs/final_2h_manual

Environment variables:
  SKIP_BUILD=1     Skip "make cleanall && make"
  SKIP_PREWARM=1   Skip auto prewarm when weights file is missing
EOF
}

require_tool() {
    command -v "$1" >/dev/null 2>&1 || {
        echo "[ERROR] Missing dependency: $1" >&2
        exit 1
    }
}

resolve_target() {
    local input="$1"

    if [[ "$input" =~ ^[0-9]+\.[0-9]+\.[0-9]+\.[0-9]+$ ]]; then
        echo "$input"
        return 0
    fi

    if command -v getent >/dev/null 2>&1; then
        local resolved
        resolved="$(getent ahostsv4 "$input" 2>/dev/null | awk 'NR==1 {print $1}')"
        if [ -n "$resolved" ]; then
            echo "$resolved"
            return 0
        fi
    fi

    if command -v python3 >/dev/null 2>&1; then
        local resolved
        resolved="$(python3 - "$input" <<'PY'
import socket
import sys

host = sys.argv[1]
try:
    print(socket.gethostbyname(host))
except Exception:
    sys.exit(1)
PY
)"
        if [ -n "$resolved" ]; then
            echo "$resolved"
            return 0
        fi
    fi

    echo "[ERROR] Cannot resolve target host: $input" >&2
    exit 1
}

record_env() {
    {
        echo "start_time=$(date -Is)"
        echo "root_dir=$ROOT_DIR"
        echo "iface=$IFACE"
        echo "target_input=$TARGET_INPUT"
        echo "target_resolved=$TARGET"
        echo "duration_per_phase=$DURATION_PER_PHASE"
        echo "prewarm_duration=$PREWARM_DURATION"
        echo "warmup_seconds=$WARMUP_SECONDS"
        echo "startup_mode=$STARTUP_MODE"
        echo "capture_dscp=$CAPTURE_DSCP"
        echo
        echo "[uname]"
        uname -a || true
        echo
        echo "[route]"
        ip route get "$TARGET" || true
        echo
        echo "[weights]"
        ls -l /var/netpredictor/weights.bin || true
        echo
        echo "[tools]"
        for tool in iperf3 tc python3 bpftool tcpdump make; do
            printf '%s: ' "$tool"
            command -v "$tool" || true
        done
        echo
        echo "[git]"
        git rev-parse HEAD || true
    } > "$RUN_ROOT/env.txt"
}

run_prewarm() {
    local save_dir="$RUN_ROOT/00_prewarm"

    echo "[INFO] /var/netpredictor/weights.bin not found"
    echo "[INFO] Running prewarm before formal A/B test"

    sudo "$ROOT_DIR/scripts/demo/run_demo.sh" "$IFACE" \
        --target "$TARGET" \
        --profile predictive \
        --duration "$PREWARM_DURATION" \
        --warmup 0 \
        --capture-dscp off \
        --save-dir "$save_dir"

    if [ ! -f /var/netpredictor/weights.bin ]; then
        echo "[ERROR] Prewarm finished but /var/netpredictor/weights.bin is still missing" >&2
        exit 1
    fi
}

run_phase() {
    local index="$1"
    local scenario="$2"
    local profile="$3"
    local save_dir="$RUN_ROOT/${index}_${scenario}"

    echo "[INFO] Running ${scenario} (${profile})"

    sudo "$ROOT_DIR/scripts/netsim_ab_test.sh" "$IFACE" "$scenario" "$DURATION_PER_PHASE" \
        --target "$TARGET" \
        --profile "$profile" \
        --warmup "$WARMUP_SECONDS" \
        --startup-mode "$STARTUP_MODE" \
        --capture-dscp "$CAPTURE_DSCP" \
        --save-dir "$save_dir"
}

collect_index() {
    {
        echo "final_run_root=$RUN_ROOT"
        echo
        for dir in "$RUN_ROOT"/0*; do
            [ -d "$dir" ] || continue
            echo "===== $(basename "$dir") ====="
            if [ -f "$dir/compare.txt" ]; then
                cat "$dir/compare.txt"
            else
                echo "compare.txt not found"
            fi
            echo
        done
    } > "$RUN_ROOT/final_index.txt"
}

main() {
    if [ "${1:-}" = "-h" ] || [ "${1:-}" = "--help" ]; then
        usage
        exit 0
    fi

    if [ "$#" -lt 2 ] || [ "$#" -gt 3 ]; then
        usage >&2
        exit 1
    fi

    IFACE="$1"
    TARGET_INPUT="$2"
    TARGET="$(resolve_target "$TARGET_INPUT")"
    RUN_ROOT="${3:-$ROOT_DIR/logs/final_2h_$(date +%Y%m%d_%H%M%S)}"

    require_tool sudo
    require_tool ip
    require_tool make

    mkdir -p "$RUN_ROOT"
    cd "$ROOT_DIR"

    record_env

    if [ "${SKIP_BUILD:-0}" != "1" ]; then
        echo "[INFO] Building project"
        make cleanall && make
    else
        echo "[INFO] Build skipped (SKIP_BUILD=1)"
    fi

    if [ ! -f /var/netpredictor/weights.bin ] && [ "$STARTUP_MODE" = "warm" ]; then
        if [ "${SKIP_PREWARM:-0}" = "1" ]; then
            echo "[WARN] /var/netpredictor/weights.bin not found"
            echo "[WARN] Auto prewarm skipped (SKIP_PREWARM=1)"
            echo "[WARN] Current run is not a true warm-start A/B test"
        else
            run_prewarm
        fi
    fi

    run_phase "01" "demo_predictive" "predictive"
    run_phase "02" "demo_qos" "qos"
    run_phase "03" "demo_defense" "defense"

    collect_index

    echo "[INFO] Done"
    echo "[INFO] Result directory: $RUN_ROOT"
    echo "[INFO] Summary index: $RUN_ROOT/final_index.txt"
}

main "$@"

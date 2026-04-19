#!/bin/bash

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
source "$SCRIPT_DIR/common.sh"

INTERFACE=""
TARGET=""
DURATION=60
PROFILE="predictive"
OUT_DIR=""
PRECHECK_ONLY=0
LAST_CLIENT_PID=""

usage() {
    cat <<HELP
用法:
  $0 --interface IFACE --target HOST --duration SEC --profile PROFILE --out-dir DIR [--precheck-only]

PROFILE:
  predictive  单组 TCP bulk（P4）
  qos         TCP bulk + 常驻 UDP
  defense     双组 TCP bulk，压力更高
HELP
}

parse_args() {
    while [ $# -gt 0 ]; do
        case "$1" in
            --interface) INTERFACE="$2"; shift 2 ;;
            --target) TARGET="$2"; shift 2 ;;
            --duration) DURATION="$2"; shift 2 ;;
            --profile) PROFILE="$2"; shift 2 ;;
            --out-dir) OUT_DIR="$2"; shift 2 ;;
            --precheck-only) PRECHECK_ONLY=1; shift ;;
            -h|--help) usage; exit 0 ;;
            *) fail "未知参数: $1" ;;
        esac
    done

    [ -n "$INTERFACE" ] || fail "必须指定 --interface"
    [ -n "$TARGET" ] || fail "必须指定 --target"
    [ -n "$OUT_DIR" ] || fail "必须指定 --out-dir"
    [[ "$DURATION" =~ ^[0-9]+$ ]] || fail "--duration 必须为数字"
}

precheck() {
    ensure_tool iperf3
    ensure_tool ip
    verify_target_route "$INTERFACE" "$TARGET"

    log_info "预检查 iperf3 目标: $TARGET"
    timeout 5 iperf3 -4 -c "$TARGET" -t 1 -P 1 >/dev/null 2>&1 || fail "iperf3 预检查失败，请确认远端服务端可达"
}

run_client() {
    local name="$1"
    shift
    local json_path="$OUT_DIR/${name}.json"
    local log_path="$OUT_DIR/${name}.log"

    log_info "启动流量任务: $name" >&2
    (
        cd "$OUT_DIR"
        iperf3 "$@" -J >"$json_path" 2>"$log_path"
    ) &
    LAST_CLIENT_PID=$!
}

main() {
    parse_args "$@"
    ensure_dir "$OUT_DIR"
    precheck

    if [ "$PRECHECK_ONLY" -eq 1 ]; then
        log_info "预检查通过"
        exit 0
    fi

    local pids=()
    case "$PROFILE" in
        predictive)
            run_client tcp_bulk -4 -c "$TARGET" -t "$DURATION" -P 4
            pids+=("$LAST_CLIENT_PID")
            ;;
        qos)
            run_client tcp_bulk -4 -c "$TARGET" -t "$DURATION" -P 4
            pids+=("$LAST_CLIENT_PID")
            run_client udp_guard -4 -u -c "$TARGET" -t "$DURATION" -b 700K
            pids+=("$LAST_CLIENT_PID")
            ;;
        defense)
            run_client tcp_bulk_a -4 -c "$TARGET" -t "$DURATION" -P 6
            pids+=("$LAST_CLIENT_PID")
            run_client tcp_bulk_b -4 -c "$TARGET" -t "$DURATION" -P 2
            pids+=("$LAST_CLIENT_PID")
            ;;
        *)
            fail "未知 profile: $PROFILE"
            ;;
    esac

    local rc=0
    for pid in "${pids[@]}"; do
        if ! wait "$pid"; then
            rc=1
        fi
    done

    if [ "$rc" -ne 0 ]; then
        fail "至少一个 iperf3 流量任务失败"
    fi

    log_info "流量任务完成"
}

main "$@"

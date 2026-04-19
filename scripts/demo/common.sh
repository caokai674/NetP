#!/bin/bash

set -e

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT_DIR="$(cd "$SCRIPT_DIR/../.." && pwd)"
source "$ROOT_DIR/scripts/netsim/config.sh"
source "$ROOT_DIR/scripts/netsim/queue.sh"

log_info() {
    echo "[INFO] $*"
}

log_warn() {
    echo "[WARN] $*" >&2
}

log_error() {
    echo "[ERROR] $*" >&2
}

fail() {
    log_error "$*"
    exit 1
}

ensure_tool() {
    command -v "$1" >/dev/null 2>&1 || fail "缺少依赖: $1"
}

ensure_dir() {
    mkdir -p "$1"
}

list_netpredictor_processes() {
    {
        ps -C netpredictor -o pid=,ppid=,stat=,args= 2>/dev/null || true
    } | awk '
        NF >= 3 {
            print
        }
    '
}

list_live_netpredictor_processes() {
    list_netpredictor_processes | awk '
        $3 !~ /^Z/ {
            print
        }
    '
}

list_zombie_netpredictor_processes() {
    list_netpredictor_processes | awk '
        $3 ~ /^Z/ {
            print
        }
    '
}

stop_all_netpredictor_processes() {
    local context="$1"
    local live_matches
    local live_pids
    local remaining
    local zombie_matches
    local deadline

    live_matches=$(list_live_netpredictor_processes)
    if [ -n "$live_matches" ]; then
        log_warn "测试开始前停止已有 netpredictor 进程 (${context})"
        printf '%s\n' "$live_matches" >&2

        live_pids=$(printf '%s\n' "$live_matches" | awk '{print $1}' | xargs)
        if [ -n "$live_pids" ]; then
            # shellcheck disable=SC2086
            kill $live_pids 2>/dev/null || true

            deadline=$((SECONDS + 3))
            while [ "$SECONDS" -lt "$deadline" ]; do
                remaining=$(list_live_netpredictor_processes)
                [ -z "$remaining" ] && break
                sleep 1
            done

            remaining=$(list_live_netpredictor_processes)
            if [ -n "$remaining" ]; then
                log_warn "netpredictor 未在超时内退出，发送 SIGKILL"
                live_pids=$(printf '%s\n' "$remaining" | awk '{print $1}' | xargs)
                if [ -n "$live_pids" ]; then
                    # shellcheck disable=SC2086
                    kill -9 $live_pids 2>/dev/null || true
                fi
            fi
        fi
    fi

    zombie_matches=$(list_zombie_netpredictor_processes)
    if [ -n "$zombie_matches" ]; then
        log_warn "检测到 netpredictor 僵尸进程，无法直接 kill，可忽略其运行态影响"
        printf '%s\n' "$zombie_matches" >&2
    fi
}

ensure_no_running_netpredictor() {
    local context="$1"
    local matches

    matches=$(list_live_netpredictor_processes)
    if [ -n "$matches" ]; then
        log_error "检测到已有 netpredictor 进程在运行，请先停止后再执行 ${context}"
        printf '%s\n' "$matches" >&2
        exit 1
    fi
}

timestamp_compact() {
    date +%Y%m%d_%H%M%S
}

default_save_dir() {
    local prefix="$1"
    echo "$ROOT_DIR/logs/${prefix}_$(timestamp_compact)"
}

default_netsim_run_id() {
    local prefix="$1"
    echo "${prefix}_$(timestamp_compact)_$$"
}

route_iface_for_target() {
    local target="$1"
    ip route get "$target" 2>/dev/null | awk '{for (i=1; i<=NF; i++) if ($i=="dev") {print $(i+1); exit}}'
}

verify_target_route() {
    local iface="$1"
    local target="$2"
    local route_iface
    route_iface=$(route_iface_for_target "$target")

    if [ -z "$route_iface" ]; then
        fail "无法解析到目标 $target 的路由"
    fi
    if [ "$route_iface" != "$iface" ]; then
        fail "目标 $target 的路由接口是 $route_iface，与指定接口 $iface 不一致"
    fi
}

python_available() {
    command -v python3 >/dev/null 2>&1
}

read_bpf_stats_json() {
    if ! command -v bpftool >/dev/null 2>&1; then
        return 1
    fi
    if ! python_available; then
        return 1
    fi

    bpftool -j map dump name stats_map 2>/dev/null | python3 -c '
import json
import sys

try:
    data = json.load(sys.stdin)
except Exception:
    sys.exit(1)

values = {}
for item in data:
    key = item.get("key")
    if isinstance(key, list):
        key = key[0] if key else None
    value = item.get("value")
    if isinstance(value, list):
        value = value[0] if value else 0
    if key is None:
        continue
    values[int(key)] = int(value)

for key in sorted(values):
    print(f"{key}={values[key]}")
'
}

write_json_file() {
    local path="$1"
    local payload="$2"
    printf '%s\n' "$payload" > "$path"
}

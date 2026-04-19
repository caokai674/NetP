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

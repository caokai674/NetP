#!/bin/bash

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
source "$SCRIPT_DIR/common.sh"

INTERFACE=""
DURATION=60
OUT_DIR=""
CAPTURE_DSCP="auto"
LABEL="run"
SCENARIO=""
TCPDUMP_SNAPLEN=128

usage() {
    cat <<HELP
用法:
  $0 --interface IFACE --duration SEC --out-dir DIR [--capture-dscp auto|on|off] [--label NAME] [--scenario NAME]
HELP
}

parse_args() {
    while [ $# -gt 0 ]; do
        case "$1" in
            --interface) INTERFACE="$2"; shift 2 ;;
            --duration) DURATION="$2"; shift 2 ;;
            --out-dir) OUT_DIR="$2"; shift 2 ;;
            --capture-dscp) CAPTURE_DSCP="$2"; shift 2 ;;
            --label) LABEL="$2"; shift 2 ;;
            --scenario) SCENARIO="$2"; shift 2 ;;
            -h|--help) usage; exit 0 ;;
            *) fail "未知参数: $1" ;;
        esac
    done

    [ -n "$INTERFACE" ] || fail "必须指定 --interface"
    [ -n "$OUT_DIR" ] || fail "必须指定 --out-dir"
    [[ "$DURATION" =~ ^[0-9]+$ ]] || fail "--duration 必须为数字"
    case "$CAPTURE_DSCP" in
        auto|on|off) ;;
        *) fail "--capture-dscp 仅支持 auto|on|off" ;;
    esac
}

start_dscp_capture() {
    if [ "$CAPTURE_DSCP" = "off" ]; then
        return 1
    fi
    if ! command -v tcpdump >/dev/null 2>&1; then
        [ "$CAPTURE_DSCP" = "on" ] && fail "已要求抓取 DSCP，但 tcpdump 不可用"
        return 1
    fi

    local capture_file="$OUT_DIR/dscp_capture.pcap"
    local timeout_sec=$((DURATION + 5))
    timeout "$timeout_sec" tcpdump -i "$INTERFACE" -s "$TCPDUMP_SNAPLEN" -w "$capture_file" \
        'ip[1] & 0xfc = 0xb8 or ip[1] & 0xfc = 0xe0' >/dev/null 2>&1 &
    echo $!
    return 0
}

load_bpf_metrics() {
    BPF_AVAILABLE=0
    declare -gA STATS_MAP=()

    local raw
    if ! raw=$(read_bpf_stats_json 2>/dev/null); then
        return
    fi

    while IFS='=' read -r key value; do
        [ -z "$key" ] && continue
        STATS_MAP["$key"]="$value"
    done <<< "$raw"
    BPF_AVAILABLE=1
}

get_stat() {
    local idx="$1"
    if [ -n "${STATS_MAP[$idx]:-}" ]; then
        echo "${STATS_MAP[$idx]}"
    else
        echo 0
    fi
}

main() {
    parse_args "$@"
    ensure_dir "$OUT_DIR"
    ensure_tool python3

    local csv_file="$OUT_DIR/metrics.csv"
    local latest_file="$OUT_DIR/latest.env"
    local meta_file="$OUT_DIR/metrics_meta.json"
    cat > "$csv_file" <<CSV
label,timestamp,elapsed,scenario,backlog_bytes,backlog_pkts,drops,overlimits,high_pkts,high_drops,low_pkts,low_drops,predicted,high_risk,qos_applied,real_loss,clone_sent,clone_blocked,gating_fast,gating_slow,gating_fast_ratio,rtt_avg_ms,throughput_avg_mbps
CSV

    local dscp_pid=""
    local bpf_available_any=0
    if dscp_pid=$(start_dscp_capture); then
        log_info "DSCP 抓包已启动"
    fi

    local start now elapsed stats_line
    start=$(date +%s)
    while true; do
        now=$(date +%s)
        elapsed=$((now - start))
        [ "$elapsed" -ge "$DURATION" ] && break

        stats_line=$(get_queue_stats "$INTERFACE" 2>/dev/null || echo "0:0:0:0:0:0:0:0")
        local backlog_bytes backlog_pkts drops overlimits high_pkts high_drops low_pkts low_drops
        IFS=':' read -r backlog_bytes backlog_pkts drops overlimits high_pkts high_drops low_pkts low_drops <<< "$stats_line"

        load_bpf_metrics
        if [ "${BPF_AVAILABLE:-0}" -eq 1 ]; then
            bpf_available_any=1
        fi
        local predicted high_risk qos_applied real_loss clone_sent clone_blocked gating_fast gating_slow rtt_sum rtt_count tp_sum tp_count
        predicted=$(get_stat 3)
        high_risk=$(get_stat 4)
        qos_applied=$(get_stat 5)
        real_loss=$(get_stat 6)
        clone_sent=$(get_stat 7)
        clone_blocked=$(get_stat 8)
        gating_fast=$(get_stat 20)
        gating_slow=$(get_stat 21)
        if [ "$gating_fast" -eq 0 ] && [ "$gating_slow" -eq 0 ]; then
            gating_fast=$(get_stat 12)
            gating_slow=$(get_stat 13)
        fi
        rtt_sum=$(get_stat 30)
        rtt_count=$(get_stat 31)
        tp_sum=$(get_stat 32)
        tp_count=$(get_stat 33)

        local gating_ratio="0.00" rtt_avg="0.000" tp_avg="0.000"
        if [ $((gating_fast + gating_slow)) -gt 0 ]; then
            gating_ratio=$(python3 - <<PY
fast=$gating_fast
slow=$gating_slow
print(f"{(fast*100.0)/(fast+slow):.2f}")
PY
)
        fi
        if [ "$rtt_count" -gt 0 ]; then
            rtt_avg=$(python3 - <<PY
sum_us=$rtt_sum
count=$rtt_count
print(f"{sum_us/count/1000.0:.3f}")
PY
)
        fi
        if [ "$tp_count" -gt 0 ]; then
            tp_avg=$(python3 - <<PY
sum_kbps=$tp_sum
count=$tp_count
print(f"{sum_kbps/count/1000.0:.3f}")
PY
)
        fi

        printf '%s,%s,%s,%s,%s,%s,%s,%s,%s,%s,%s,%s,%s,%s,%s,%s,%s,%s,%s,%s,%s,%s,%s\n' \
            "$LABEL" "$now" "$elapsed" "$SCENARIO" "$backlog_bytes" "$backlog_pkts" "$drops" "$overlimits" \
            "$high_pkts" "$high_drops" "$low_pkts" "$low_drops" "$predicted" "$high_risk" "$qos_applied" \
            "$real_loss" "$clone_sent" "$clone_blocked" "$gating_fast" "$gating_slow" "$gating_ratio" "$rtt_avg" "$tp_avg" >> "$csv_file"

        cat > "$latest_file" <<ENV
ELAPSED=$elapsed
SCENARIO=$SCENARIO
BACKLOG_PKTS=$backlog_pkts
DROPS=$drops
OVERLIMITS=$overlimits
QOS_APPLIED=$qos_applied
CLONE_SENT=$clone_sent
CLONE_BLOCKED=$clone_blocked
GATING_FAST_RATIO=$gating_ratio
RTT_AVG_MS=$rtt_avg
THROUGHPUT_AVG_MBPS=$tp_avg
ENV

        sleep 1
    done

    local dscp_packets=0 dscp_capture_status="skipped"
    if [ -n "$dscp_pid" ]; then
        wait "$dscp_pid" || true
        if [ -f "$OUT_DIR/dscp_capture.pcap" ]; then
            dscp_packets=$(tcpdump -r "$OUT_DIR/dscp_capture.pcap" 2>/dev/null | wc -l | tr -d ' ')
            dscp_capture_status="captured"
        fi
    fi

    cat > "$meta_file" <<JSON
{
  "label": "${LABEL}",
  "scenario": "${SCENARIO}",
  "bpf_metrics": $([ "$bpf_available_any" -eq 1 ] && echo 'true' || echo 'false'),
  "dscp_capture": "${dscp_capture_status}",
  "dscp_packets": ${dscp_packets}
}
JSON
}

main "$@"

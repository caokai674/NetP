#!/bin/bash

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
source "$SCRIPT_DIR/common.sh"

RUN_DIR=""
LABEL=""

usage() {
    cat <<HELP
用法:
  $0 --run-dir DIR [--label NAME]
HELP
}

parse_args() {
    while [ $# -gt 0 ]; do
        case "$1" in
            --run-dir) RUN_DIR="$2"; shift 2 ;;
            --label) LABEL="$2"; shift 2 ;;
            -h|--help) usage; exit 0 ;;
            *) fail "未知参数: $1" ;;
        esac
    done
    [ -n "$RUN_DIR" ] || fail "必须指定 --run-dir"
    [ -d "$RUN_DIR" ] || fail "目录不存在: $RUN_DIR"
}

main() {
    parse_args "$@"
    ensure_tool python3

    python3 - "$RUN_DIR" "$LABEL" <<'PY'
import csv, glob, json, os, sys
run_dir = sys.argv[1]
label = sys.argv[2] or os.path.basename(run_dir)
metrics_path = os.path.join(run_dir, "metrics.csv")
meta_path = os.path.join(run_dir, "metrics_meta.json")
summary_json = os.path.join(run_dir, "summary.json")
summary_txt = os.path.join(run_dir, "summary.txt")
summary_csv = os.path.join(run_dir, "summary.csv")

rows = []
if os.path.exists(metrics_path):
    with open(metrics_path, newline="") as fp:
        rows = list(csv.DictReader(fp))

meta = {}
if os.path.exists(meta_path):
    with open(meta_path) as fp:
        meta = json.load(fp)

last = rows[-1] if rows else {}

def metric_value(key, default=0.0):
    try:
        return float(last.get(key, default))
    except Exception:
        return float(default)

queue_backlog_peak_bytes = max((int(float(r.get("backlog_bytes", 0))) for r in rows), default=0)
queue_backlog_peak_pkts = max((int(float(r.get("backlog_pkts", 0))) for r in rows), default=0)
gating_ratio_avg = round(sum(float(r.get("gating_fast_ratio", 0) or 0) for r in rows) / len(rows), 2) if rows else 0.0

iperf_sender_mbps = 0.0
iperf_receiver_mbps = 0.0
iperf_retransmits = 0
for path in glob.glob(os.path.join(run_dir, "traffic", "*.json")):
    try:
        with open(path) as fp:
            data = json.load(fp)
    except Exception:
        continue
    end = data.get("end", {})
    sum_sent = end.get("sum_sent", {})
    sum_received = end.get("sum_received", {})
    sum_udp = end.get("sum", {})
    if sum_sent:
        iperf_sender_mbps += float(sum_sent.get("bits_per_second", 0.0)) / 1_000_000.0
        iperf_retransmits += int(sum_sent.get("retransmits", 0) or 0)
    if sum_received:
        iperf_receiver_mbps += float(sum_received.get("bits_per_second", 0.0)) / 1_000_000.0
    elif sum_udp:
        iperf_receiver_mbps += float(sum_udp.get("bits_per_second", 0.0)) / 1_000_000.0

summary = {
    "label": label,
    "scenario": last.get("scenario", meta.get("scenario", "")),
    "samples": len(rows),
    "queue_drops_final": int(metric_value("drops")),
    "queue_overlimits_final": int(metric_value("overlimits")),
    "queue_backlog_peak_bytes": queue_backlog_peak_bytes,
    "queue_backlog_peak_pkts": queue_backlog_peak_pkts,
    "queue_high_pkts_final": int(metric_value("high_pkts")),
    "queue_high_drops_final": int(metric_value("high_drops")),
    "queue_low_pkts_final": int(metric_value("low_pkts")),
    "queue_low_drops_final": int(metric_value("low_drops")),
    "bpf_predicted_final": int(metric_value("predicted")),
    "bpf_high_risk_final": int(metric_value("high_risk")),
    "bpf_qos_applied_final": int(metric_value("qos_applied")),
    "bpf_real_loss_final": int(metric_value("real_loss")),
    "bpf_clone_sent_final": int(metric_value("clone_sent")),
    "bpf_clone_blocked_final": int(metric_value("clone_blocked")),
    "bpf_gating_fast_ratio_avg": gating_ratio_avg,
    "bpf_rtt_avg_ms_final": round(metric_value("rtt_avg_ms"), 3),
    "bpf_throughput_avg_mbps_final": round(metric_value("throughput_avg_mbps"), 3),
    "iperf_sender_mbps_total": round(iperf_sender_mbps, 3),
    "iperf_receiver_mbps_total": round(iperf_receiver_mbps, 3),
    "iperf_retransmits_total": iperf_retransmits,
    "dscp_capture": meta.get("dscp_capture", "skipped"),
    "dscp_packets": int(meta.get("dscp_packets", 0)),
    "bpf_metrics_available": bool(meta.get("bpf_metrics", False)),
}

with open(summary_json, "w") as fp:
    json.dump(summary, fp, indent=2, sort_keys=True)

with open(summary_csv, "w", newline="") as fp:
    writer = csv.writer(fp)
    writer.writerow(summary.keys())
    writer.writerow(summary.values())

lines = [
    f"label: {summary['label']}",
    f"scenario: {summary['scenario']}",
    f"queue drops: {summary['queue_drops_final']}",
    f"queue overlimits: {summary['queue_overlimits_final']}",
    f"backlog peak: {summary['queue_backlog_peak_pkts']} pkts / {summary['queue_backlog_peak_bytes']} bytes",
    f"BPF qos/clone/block: {summary['bpf_qos_applied_final']} / {summary['bpf_clone_sent_final']} / {summary['bpf_clone_blocked_final']}",
    f"BPF loss/rtt/tp: {summary['bpf_real_loss_final']} / {summary['bpf_rtt_avg_ms_final']} ms / {summary['bpf_throughput_avg_mbps_final']} Mbps",
    f"gating fast ratio avg: {summary['bpf_gating_fast_ratio_avg']}%",
    f"iperf sender/receiver/retrans: {summary['iperf_sender_mbps_total']} / {summary['iperf_receiver_mbps_total']} Mbps / {summary['iperf_retransmits_total']}",
    f"dscp capture: {summary['dscp_capture']} ({summary['dscp_packets']} pkts)",
]
with open(summary_txt, "w") as fp:
    fp.write("\n".join(lines) + "\n")
PY

    log_info "摘要已生成: $RUN_DIR/summary.txt"
}

main "$@"

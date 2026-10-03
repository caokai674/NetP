#!/usr/bin/env python3
"""Run reproducible Baseline/Mechanical-only/Full NetP dataplane runs.

The harness deliberately keeps one JSON file per run and copies the NetP CSV
telemetry into that run directory.  It does not collapse measurements before
writing them, so a failed or anomalous run remains auditable.
"""

from __future__ import annotations

import argparse
import csv
import hashlib
import json
import math
import os
import shutil
import signal
import socket
import statistics
import subprocess
import threading
import time
from pathlib import Path

PERF_EVENTS = ("cycles", "instructions", "context-switches", "cache-misses")
CONFIGS = ("baseline", "mechanical", "full")


def run(cmd, *, cwd=None, capture=False, check=True, stdout=None, stderr=None):
    kwargs = {"cwd": cwd, "text": True, "check": check}
    if capture:
        kwargs.update(stdout=subprocess.PIPE, stderr=subprocess.PIPE)
    else:
        if stdout is not None:
            kwargs["stdout"] = stdout
        if stderr is not None:
            kwargs["stderr"] = stderr
    return subprocess.run(cmd, **kwargs)


def percentile(values, q):
    if not values:
        return None
    xs = sorted(values)
    pos = (len(xs) - 1) * q
    lo, hi = math.floor(pos), math.ceil(pos)
    if lo == hi:
        return xs[lo]
    return xs[lo] + (xs[hi] - xs[lo]) * (pos - lo)


def cpu_snapshot():
    values = [int(x) for x in Path("/proc/stat").read_text().splitlines()[0].split()[1:]]
    total = sum(values)
    idle = values[3] + (values[4] if len(values) > 4 else 0)
    return total - idle, total


def proc_ticks(pid):
    try:
        text = Path(f"/proc/{pid}/stat").read_text()
        fields = text[text.rfind(")") + 2 :].split()
        return int(fields[11]) + int(fields[12])
    except (OSError, ValueError, IndexError):
        return 0


def iface_snapshot(interface):
    root = Path(f"/sys/class/net/{interface}/statistics")
    names = ("tx_packets", "rx_packets", "tx_bytes", "rx_bytes", "tx_dropped", "rx_dropped")
    return {name: int((root / name).read_text()) for name in names}


def parse_perf(path):
    if not path.exists():
        raise RuntimeError(f"perf output missing: {path}")
    raw = path.read_text(errors="replace")
    lowered = raw.lower()
    if any(marker in lowered for marker in ("<not supported>", "<not counted>", "<not available>")):
        raise RuntimeError("perf reported an unavailable counter")
    values = {}
    for line in raw.splitlines():
        fields = line.strip().split(";")
        if len(fields) < 3:
            continue
        try:
            values[fields[2].strip()] = float(fields[0].strip().replace(",", ""))
        except ValueError:
            continue
    missing = [event for event in PERF_EVENTS if event not in values or not math.isfinite(values[event])]
    if missing:
        raise RuntimeError("perf counters missing: " + ", ".join(missing))
    return values


def parse_iperf(path):
    data = json.loads(path.read_text())
    end = data.get("end", {})
    received = end.get("sum_received") or end.get("sum") or {}
    sent = end.get("sum_sent") or {}
    return {
        "throughput_mbps": float(received.get("bits_per_second", 0.0)) / 1_000_000.0,
        "retransmits": int(sent.get("retransmits", 0) or 0),
    }


class RttSampler:
    def __init__(self, target, path):
        self.target = target
        self.path = path
        self.stop_event = threading.Event()
        self.samples = []
        self.thread = threading.Thread(target=self._loop, daemon=True)

    def start(self):
        self.thread.start()

    def stop(self):
        self.stop_event.set()
        self.thread.join(timeout=2)
        self.path.write_text("".join(f"{sample:.6f}\n" for sample in self.samples))

    def _loop(self):
        while not self.stop_event.is_set():
            try:
                result = run(["ss", "-tin", "dst", self.target], capture=True, check=False)
                for field in result.stdout.split():
                    if field.startswith("rtt:"):
                        self.samples.append(float(field.split(":", 1)[1].split("/", 1)[0]))
            except (OSError, ValueError):
                pass
            self.stop_event.wait(0.1)


def stop_process(process):
    if process is None or process.poll() is not None:
        return
    for action in (signal.SIGINT, signal.SIGTERM):
        try:
            process.send_signal(action)
            process.wait(timeout=3)
            return
        except subprocess.TimeoutExpired:
            pass
    process.kill()
    process.wait(timeout=3)


def sha256(path):
    digest = hashlib.sha256()
    with path.open("rb") as stream:
        for chunk in iter(lambda: stream.read(1024 * 1024), b""):
            digest.update(chunk)
    return digest.hexdigest()


def latest_csv(path):
    files = sorted(path.glob("*.csv"), key=lambda item: item.stat().st_mtime_ns)
    if not files:
        return None, []
    csv_path = files[-1]
    with csv_path.open(newline="") as stream:
        rows = list(csv.DictReader(stream))
    return csv_path, rows


def environment(interface, target, args):
    output = {
        "timestamp": time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime()),
        "hostname": socket.gethostname(),
        "kernel": run(["uname", "-srmo"], capture=True).stdout.strip(),
        "interface": interface,
        "target": target,
        "duration_s": args.duration,
        "warmup_s": args.warmup,
        "runs_per_config": args.runs,
        "parallel": args.parallel,
        "netp_commit": run(["git", "rev-parse", "HEAD"], capture=True, check=False).stdout.strip(),
        "cpu_affinity": args.affinity or "inherited",
    }
    cpuinfo = Path("/proc/cpuinfo").read_text(errors="replace")
    for line in cpuinfo.splitlines():
        if line.startswith("model name"):
            output["cpu_model"] = line.split(":", 1)[1].strip()
            break
    output["link"] = run(["ip", "-details", "link", "show", "dev", interface], capture=True, check=False).stdout
    if shutil.which("ethtool"):
        output["offloads"] = run(["ethtool", "-k", interface], capture=True, check=False).stdout
    governors = []
    for path in Path("/sys/devices/system/cpu").glob("cpu*/cpufreq/scaling_governor"):
        try:
            governors.append(path.read_text().strip())
        except OSError:
            pass
    output["cpu_governors"] = sorted(set(governors))
    return output


class Benchmark:
    def __init__(self, args):
        self.args = args
        self.root = Path(__file__).resolve().parents[1]
        self.save_dir = Path(args.save_dir or self.root / "logs" / f"netp_v2_{time.strftime('%Y%m%d_%H%M%S')}").resolve()
        self.weight_path = Path("/var/netpredictor/weights.bin")
        self.weight_source = Path(args.weights).resolve() if args.weights else self.weight_path
        self.original_weight = self.save_dir / "original_weights.bin"
        self.canonical_weight = self.save_dir / "benchmark_weights.bin"
        self.original_existed = False

    def setup(self):
        if os.geteuid() != 0:
            raise SystemExit("run this benchmark as root")
        for command in ("iperf3", "perf", "ss", "ip", "taskset", "pgrep"):
            if shutil.which(command) is None:
                raise SystemExit(f"missing command: {command}")
        if run(["pgrep", "-x", "netpredictor"], capture=True, check=False).returncode == 0:
            raise SystemExit("stop the existing netpredictor process before benchmarking")
        if not Path(f"/sys/class/net/{self.args.interface}").exists():
            raise SystemExit(f"interface not found: {self.args.interface}")
        if not self.weight_source.is_file():
            raise SystemExit(f"fixed model snapshot not found: {self.weight_source}")
        self.save_dir.mkdir(parents=True, exist_ok=True)
        if self.weight_path.exists():
            self.original_existed = True
            shutil.copy2(self.weight_path, self.original_weight)
        shutil.copy2(self.weight_source, self.canonical_weight)
        self.environment = environment(self.args.interface, self.args.target, self.args)
        (self.save_dir / "environment.json").write_text(json.dumps(self.environment, indent=2) + "\n")
        (self.save_dir / "environment.txt").write_text("\n".join(f"{k}={v}" for k, v in self.environment.items()) + "\n")

    def restore_weights(self):
        self.weight_path.parent.mkdir(parents=True, exist_ok=True)
        shutil.copy2(self.canonical_weight, self.weight_path)

    def cleanup(self):
        if self.original_existed and self.original_weight.exists():
            shutil.copy2(self.original_weight, self.weight_path)
        elif not self.original_existed:
            self.weight_path.unlink(missing_ok=True)

    def command_with_affinity(self, command):
        return (["taskset", "-c", self.args.affinity] + command) if self.args.affinity else command

    def run_one(self, config, run_number):
        run_dir = self.save_dir / "runs" / f"{config}_{run_number:02d}"
        run_dir.mkdir(parents=True, exist_ok=True)
        netp_log_dir = run_dir / "netp"
        netp_log_dir.mkdir()
        self.restore_weights()
        netp = None
        netp_log = None
        if config != "baseline":
            flags = (["--silent", "--ai-disabled", "--no-training"]
                     if config == "mechanical" else
                     ["--silent", "--experiment", "--debug", "--publish-interval", str(self.args.publish_interval)])
            command = self.command_with_affinity([str(self.args.binary), self.args.interface, "--log-dir", str(netp_log_dir)] + flags)
            netp_log = (run_dir / "netpredictor.log").open("w")
            netp = subprocess.Popen(command, cwd=self.root, stdout=netp_log, stderr=subprocess.STDOUT, text=True)
            time.sleep(2)
            if netp.poll() is not None:
                netp_log.close()
                raise RuntimeError(f"{config} NetP failed to start; see {run_dir / 'netpredictor.log'}")
        try:
            if self.args.warmup:
                warmup = run(self.command_with_affinity(["iperf3", "-c", self.args.target, "-t", str(self.args.warmup), "-P", str(self.args.parallel)]), capture=True, check=False)
                if warmup.returncode:
                    raise RuntimeError(f"warmup failed for {config}: {warmup.stderr}")
            cpu0, total0 = cpu_snapshot()
            iface0 = iface_snapshot(self.args.interface)
            ticks0 = proc_ticks(netp.pid) if netp else 0
            start = time.monotonic()
            perf_path = run_dir / "perf.stat"
            iperf_path = run_dir / "iperf.json"
            perf_cmd = ["perf", "stat", "-a", "-x", ";", "-e", ",".join(PERF_EVENTS), "-o", str(perf_path), "--"] + self.command_with_affinity(["iperf3", "-c", self.args.target, "-t", str(self.args.duration), "-P", str(self.args.parallel), "-J"])
            sampler = RttSampler(socket.gethostbyname(self.args.target), run_dir / "rtt_ms.txt")
            sampler.start()
            with iperf_path.open("w") as output:
                perf_proc = subprocess.run(perf_cmd, stdout=output, stderr=subprocess.PIPE, text=True)
            elapsed = max(time.monotonic() - start, 1e-9)
            (run_dir / "perf.stderr").write_text(perf_proc.stderr or "")
            sampler.stop()
            cpu1, total1 = cpu_snapshot()
            iface1 = iface_snapshot(self.args.interface)
            ticks1 = proc_ticks(netp.pid) if netp else 0
            # Stop before reading telemetry so the final CSV row is flushed.
            stop_process(netp)
            counters = parse_perf(perf_path)
            iperf = parse_iperf(iperf_path)
            csv_path, telemetry = latest_csv(netp_log_dir)
            if csv_path:
                shutil.copy2(csv_path, run_dir / "netpredictor.csv")
            clk_tck = os.sysconf(os.sysconf_names["SC_CLK_TCK"])
            result = {
                "config": config,
                "run": run_number,
                "duration_s": self.args.duration,
                "elapsed_s": elapsed,
                "throughput_mbps": iperf["throughput_mbps"],
                "retransmits": iperf["retransmits"],
                "rtt_samples": len(sampler.samples),
                "rtt_p50_ms": percentile(sampler.samples, 0.5),
                "rtt_p95_ms": percentile(sampler.samples, 0.95),
                "rtt_p99_ms": percentile(sampler.samples, 0.99),
                "rtt_max_ms": max(sampler.samples) if sampler.samples else None,
                "tx_packets": iface1["tx_packets"] - iface0["tx_packets"],
                "rx_packets": iface1["rx_packets"] - iface0["rx_packets"],
                "tx_bytes": iface1["tx_bytes"] - iface0["tx_bytes"],
                "tx_dropped": iface1["tx_dropped"] - iface0["tx_dropped"],
                "rx_dropped": iface1["rx_dropped"] - iface0["rx_dropped"],
                "tx_pps": (iface1["tx_packets"] - iface0["tx_packets"]) / elapsed,
                "system_cpu_busy_pct": (cpu1 - cpu0) * 100.0 / (total1 - total0) if total1 > total0 else None,
                "netpredictor_userspace_cpu_pct": ((ticks1 - ticks0) / clk_tck) * 100.0 / elapsed if netp else 0.0,
                "cycles": counters["cycles"],
                "instructions": counters["instructions"],
                "context_switches": counters["context-switches"],
                "cache_misses": counters["cache-misses"],
                "cycles_per_tx_packet": counters["cycles"] / max(1, iface1["tx_packets"] - iface0["tx_packets"]),
                "instructions_per_tx_packet": counters["instructions"] / max(1, iface1["tx_packets"] - iface0["tx_packets"]),
                "telemetry_rows": telemetry,
                "model_snapshot_sha256": sha256(self.canonical_weight),
            }
            (run_dir / "result.json").write_text(json.dumps(result, indent=2, sort_keys=True) + "\n")
            return result
        finally:
            stop_process(netp)
            if netp_log:
                netp_log.close()

    def summarize(self, rows):
        def stats(values):
            values = [v for v in values if isinstance(v, (int, float)) and math.isfinite(v)]
            return {"n": len(values), "median": statistics.median(values), "min": min(values), "max": max(values)} if values else None
        summary = {"environment": self.environment, "configs": {}}
        for config in CONFIGS:
            selected = [row for row in rows if row["config"] == config]
            summary["configs"][config] = {key: stats([row.get(key) for row in selected]) for key in ("throughput_mbps", "rtt_p50_ms", "rtt_p95_ms", "rtt_p99_ms", "system_cpu_busy_pct", "cycles_per_tx_packet", "instructions_per_tx_packet", "tx_pps", "retransmits", "tx_dropped")}
        (self.save_dir / "summary.json").write_text(json.dumps(summary, indent=2, sort_keys=True) + "\n")
        return summary

    def execute(self):
        rows = []
        self.setup()
        try:
            order = list(CONFIGS)
            for run_number in range(1, self.args.runs + 1):
                # Rotate order to reduce thermal and background-load bias.
                rotated = order[run_number % len(order):] + order[:run_number % len(order)]
                for config in rotated:
                    print(f"[netp-v2] {config} run {run_number}/{self.args.runs}", flush=True)
                    row = self.run_one(config, run_number)
                    rows.append(row)
            self.summarize(rows)
            (self.save_dir / "all_runs.json").write_text(json.dumps(rows, indent=2, sort_keys=True) + "\n")
            with (self.save_dir / "all_runs.csv").open("w", newline="") as output:
                fields = sorted({key for row in rows for key, value in row.items() if not isinstance(value, list)})
                writer = csv.DictWriter(output, fieldnames=fields)
                writer.writeheader()
                writer.writerows({key: value for key, value in row.items() if not isinstance(value, list)} for row in rows)
        finally:
            self.cleanup()


def parser():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("--interface", required=True)
    p.add_argument("--target", required=True)
    p.add_argument("--binary", type=Path, default=Path("./netpredictor"))
    p.add_argument("--weights")
    p.add_argument("--duration", type=int, default=30)
    p.add_argument("--warmup", type=int, default=8)
    p.add_argument("--runs", type=int, default=5)
    p.add_argument("--parallel", type=int, default=4)
    p.add_argument("--publish-interval", type=int, default=50)
    p.add_argument("--affinity", help="CPU list passed to taskset, e.g. 2-5")
    p.add_argument("--save-dir")
    return p


def main():
    args = parser().parse_args()
    if args.duration <= 0 or args.runs < 5 or args.parallel <= 0 or args.warmup < 0 or args.publish_interval <= 0:
        raise SystemExit("duration/parallel/publish-interval must be > 0 and runs must be >= 5")
    if not args.binary.is_absolute():
        args.binary = (Path.cwd() / args.binary).resolve()
    Benchmark(args).execute()


if __name__ == "__main__":
    main()

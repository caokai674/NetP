#!/usr/bin/env python3
"""
NetP Git-ref to Git-ref performance A/B benchmark.

Compares two NetP revisions under the same host/interface/iperf3 workload.
The benchmark uses detached git worktrees and alternating AB/BA ordering so the
caller's checkout is never modified and slow thermal/time drift is reduced.

Example:
  sudo python3 tools/perf_ref_ab.py \
    --baseline-ref '92d12c4^' \
    --candidate-ref '92d12c4' \
    --interface eth0 \
    --target 192.168.1.10
"""

from __future__ import annotations

import argparse
import hashlib
import json
import math
import os
import re
import shutil
import signal
import socket
import statistics
import subprocess
import time
import threading
from pathlib import Path

PERF_EVENTS = [
    "cycles",
    "instructions",
    "cache-misses",
    "context-switches",
    "cpu-migrations",
]

METRICS = [
    ("throughput_mbps", "Throughput Mbps", "higher"),
    ("tx_pps", "TX packets/s", "higher"),
    ("system_cpu_busy_pct", "System CPU busy %", "lower"),
    ("netpredictor_userspace_cpu_pct", "NetP userspace CPU %", "lower"),
    ("cycles_per_tx_packet", "System cycles/TX packet", "lower"),
    ("instructions_per_tx_packet", "System instructions/TX packet", "lower"),
    ("rtt_p99_ms", "TCP RTT p99 ms", "lower"),
    ("retransmits", "TCP retransmits", "lower"),
]


def run(cmd, *, cwd=None, capture=False, check=True, stdout=None, stderr=None):
    kwargs = {"cwd": cwd, "text": True, "check": check}
    if capture:
        kwargs["stdout"] = subprocess.PIPE
        kwargs["stderr"] = subprocess.PIPE
    else:
        if stdout is not None:
            kwargs["stdout"] = stdout
        if stderr is not None:
            kwargs["stderr"] = stderr
    return subprocess.run(cmd, **kwargs)


def require_root():
    if os.geteuid() != 0:
        raise SystemExit("run this benchmark as root")


def require_commands(names):
    missing = [name for name in names if shutil.which(name) is None]
    if missing:
        raise SystemExit("missing commands: " + ", ".join(missing))


def git_command(root: Path, *args: str):
    return [
        "git",
        "-c",
        f"safe.directory={root}",
        "-C",
        str(root),
        *args,
    ]


def git_output(root: Path, *args: str) -> str:
    return run(git_command(root, *args), capture=True).stdout.strip()


def resolve_ref(root: Path, ref: str) -> str:
    return git_output(root, "rev-parse", "--verify", f"{ref}^{{commit}}")


def cpu_snapshot():
    parts = Path("/proc/stat").read_text().splitlines()[0].split()[1:]
    vals = [int(x) for x in parts]
    total = sum(vals)
    idle = vals[3] + (vals[4] if len(vals) > 4 else 0)
    return total - idle, total


def proc_ticks(pid: int) -> int:
    try:
        s = Path(f"/proc/{pid}/stat").read_text()
        rest = s[s.rfind(")") + 2 :].split()
        return int(rest[11]) + int(rest[12])
    except Exception:
        return 0


def iface_counter(interface: str, name: str) -> int:
    return int(Path(f"/sys/class/net/{interface}/statistics/{name}").read_text())


def percentile(values, q):
    if not values:
        return None
    xs = sorted(values)
    if len(xs) == 1:
        return xs[0]
    pos = (len(xs) - 1) * q
    lo = math.floor(pos)
    hi = math.ceil(pos)
    if lo == hi:
        return xs[lo]
    return xs[lo] + (xs[hi] - xs[lo]) * (pos - lo)


def parse_perf(path: Path):
    out = {}
    if not path.exists():
        return out
    for raw in path.read_text(errors="replace").splitlines():
        raw = raw.strip()
        if not raw or raw.startswith("#"):
            continue
        parts = raw.split(";")
        if len(parts) < 3:
            continue
        value, _, event = parts[:3]
        try:
            out[event.strip()] = float(value.strip().replace(",", ""))
        except ValueError:
            continue
    return out


def validate_perf(path: Path):
    if not path.exists():
        raise ValueError(f"perf output missing: {path}")
    raw = path.read_text(errors="replace")
    lowered = raw.lower()
    invalid_markers = ("<not supported>", "<not counted>", "<not available>")
    if any(marker in lowered for marker in invalid_markers):
        raise ValueError("perf reported unavailable counters")
    perf = parse_perf(path)
    missing = [
        event for event in PERF_EVENTS
        if event not in perf or not math.isfinite(perf[event])
    ]
    if missing:
        raise ValueError("perf counters missing: " + ", ".join(missing))
    return perf


def perf_iperf_command(target: str, duration: int, parallel: int, perf_path: Path):
    return [
        "perf", "stat", "-a", "-x", ";",
        "-e", ",".join(PERF_EVENTS),
        "-o", str(perf_path),
        "--",
        "iperf3", "-c", target,
        "-t", str(duration),
        "-P", str(parallel),
        "-J",
    ]


def sha256_file(path: Path):
    h = hashlib.sha256()
    with path.open("rb") as f:
        for chunk in iter(lambda: f.read(1024 * 1024), b""):
            h.update(chunk)
    return h.hexdigest()


def parse_training_samples(path: Path):
    if not path.exists():
        return None
    matches = re.findall(
        r"Total training samples:\s*(\d+)",
        path.read_text(errors="replace"),
    )
    return int(matches[-1]) if matches else None


def parse_iperf(path: Path):
    data = json.loads(path.read_text())
    end = data.get("end", {})
    received = end.get("sum_received") or end.get("sum") or {}
    sent = end.get("sum_sent") or {}
    return (
        float(received.get("bits_per_second", 0.0)) / 1_000_000.0,
        int(sent.get("retransmits", 0) or 0),
    )


class RttSampler:
    def __init__(self, target_ip: str, out_path: Path):
        self.target_ip = target_ip
        self.out_path = out_path
        self.stop_event = threading.Event()
        self.thread = threading.Thread(target=self._loop, daemon=True)
        self.samples = []

    def start(self):
        self.thread.start()

    def stop(self):
        self.stop_event.set()
        self.thread.join(timeout=2)
        self.out_path.write_text("".join(f"{x:.6f}\n" for x in self.samples))

    def _loop(self):
        pattern = re.compile(r"rtt:([0-9.]+)/")
        while not self.stop_event.is_set():
            try:
                p = run(
                    ["ss", "-tin", "dst", self.target_ip],
                    capture=True,
                    check=False,
                )
                for m in pattern.finditer(p.stdout):
                    self.samples.append(float(m.group(1)))
            except Exception:
                pass
            self.stop_event.wait(0.1)


def stop_process(proc):
    if proc is None or proc.poll() is not None:
        return
    try:
        proc.send_signal(signal.SIGINT)
        proc.wait(timeout=3)
        return
    except subprocess.TimeoutExpired:
        pass
    try:
        proc.terminate()
        proc.wait(timeout=2)
        return
    except subprocess.TimeoutExpired:
        pass
    proc.kill()
    proc.wait(timeout=2)


def aggregate(rows, key):
    values = [
        float(r[key])
        for r in rows
        if isinstance(r.get(key), (int, float)) and math.isfinite(r[key])
    ]
    if not values:
        return None
    return {
        "n": len(values),
        "median": statistics.median(values),
        "mean": statistics.fmean(values),
        "min": min(values),
        "max": max(values),
        "stdev": statistics.stdev(values) if len(values) > 1 else 0.0,
    }


def delta_pct(base, candidate):
    if base is None or candidate is None or base == 0:
        return None
    return (candidate - base) * 100.0 / base


def fmt(value, digits=3):
    if value is None:
        return "n/a"
    return f"{value:.{digits}f}"


class Benchmark:
    def __init__(self, args):
        self.args = args
        self.root = Path(__file__).resolve().parents[1]
        self.save_dir = Path(args.save_dir or (
            self.root / "logs" / f"perf_ref_ab_{time.strftime('%Y%m%d_%H%M%S')}"
        )).resolve()
        self.runs_dir = self.save_dir / "runs"
        self.weight_file = Path("/var/netpredictor/weights.bin")
        self.original_weight_backup = self.save_dir / "original_weights.bin"
        self.canonical_weight_snapshot = self.save_dir / "benchmark_weights.bin"
        self.original_weight_existed = False
        self.run_weight_snapshot = Path(args.weights).resolve() if args.weights else None
        self.run_weight_sha256 = ""
        self.baseline_sha = ""
        self.candidate_sha = ""
        self.base_wt = self.save_dir / "worktree_baseline"
        self.cand_wt = self.save_dir / "worktree_candidate"
        self.active_np = None
        self.worktrees_created = []

    def setup(self):
        require_root()
        require_commands(["git", "make", "iperf3", "perf", "ss", "ip", "pgrep"])

        self.runs_dir.mkdir(parents=True, exist_ok=True)

        if not Path(f"/sys/class/net/{self.args.interface}").exists():
            raise SystemExit(f"interface not found: {self.args.interface}")

        if self.run_weight_snapshot and not self.run_weight_snapshot.is_file():
            raise SystemExit(f"weight snapshot not found: {self.run_weight_snapshot}")

        if not self.run_weight_snapshot and not self.weight_file.is_file():
            raise SystemExit(
                "a fixed model snapshot is required for reproducible A/B; "
                "provide --weights or create /var/netpredictor/weights.bin"
            )

        existing = run(["pgrep", "-x", "netpredictor"], capture=True, check=False)
        if existing.returncode == 0:
            raise SystemExit(
                "another netpredictor process is running; stop it before benchmarking"
            )

        self.baseline_sha = resolve_ref(self.root, self.args.baseline_ref)
        self.candidate_sha = resolve_ref(self.root, self.args.candidate_ref)
        if self.baseline_sha == self.candidate_sha:
            raise SystemExit("baseline and candidate resolve to the same commit")

        if self.weight_file.exists():
            self.original_weight_existed = True
            shutil.copy2(self.weight_file, self.original_weight_backup)

        snapshot_source = (
            self.run_weight_snapshot
            if self.run_weight_snapshot
            else self.original_weight_backup
        )
        shutil.copy2(snapshot_source, self.canonical_weight_snapshot)
        self.run_weight_sha256 = sha256_file(self.canonical_weight_snapshot)

        self._add_worktree(self.base_wt, self.baseline_sha)
        self._add_worktree(self.cand_wt, self.candidate_sha)
        self._build("baseline", self.base_wt)
        self._build("candidate", self.cand_wt)
        self._record_environment()

        precheck = run(
            ["iperf3", "-c", self.args.target, "-t", "2", "-P", "1"],
            capture=True,
            check=False,
        )
        if precheck.returncode != 0:
            raise SystemExit(
                "iperf3 precheck failed; ensure target runs 'iperf3 -s'\n"
                + precheck.stderr
            )

    def cleanup(self):
        stop_process(self.active_np)
        self.active_np = None
        self._restore_original_weights()
        for wt in reversed(self.worktrees_created):
            run(
                git_command(self.root, "worktree", "remove", "--force", str(wt)),
                check=False,
                capture=True,
            )

    def _add_worktree(self, path: Path, sha: str):
        if path.exists():
            shutil.rmtree(path)
        run(
            git_command(self.root, "worktree", "add", "--detach", str(path), sha),
            capture=True,
        )
        self.worktrees_created.append(path)

    def _build(self, label: str, wt: Path):
        log_path = self.save_dir / f"build_{label}.log"
        print(f"[perf-ab] building {label} {wt}")
        with log_path.open("w") as log:
            p = run(
                ["make", "clean"],
                cwd=wt,
                stdout=log,
                stderr=subprocess.STDOUT,
                check=False,
            )
            if p.returncode == 0:
                p = run(
                    ["make", f"-j{os.cpu_count() or 1}"],
                    cwd=wt,
                    stdout=log,
                    stderr=subprocess.STDOUT,
                    check=False,
                )
        if p.returncode != 0:
            tail = "\n".join(log_path.read_text(errors="replace").splitlines()[-100:])
            raise SystemExit(f"{label} build failed:\n{tail}")

    def _record_environment(self):
        paranoid_path = Path("/proc/sys/kernel/perf_event_paranoid")
        lines = [
            f"timestamp={time.strftime('%Y-%m-%dT%H:%M:%S%z')}",
            f"hostname={socket.gethostname()}",
            f"kernel={run(['uname', '-srmo'], capture=True).stdout.strip()}",
            f"interface={self.args.interface}",
            f"target={self.args.target}",
            f"duration={self.args.duration}",
            f"warmup={self.args.warmup}",
            f"rounds={self.args.rounds}",
            f"parallel={self.args.parallel}",
            f"baseline_ref={self.args.baseline_ref}",
            f"candidate_ref={self.args.candidate_ref}",
            f"baseline_sha={self.baseline_sha}",
            f"candidate_sha={self.candidate_sha}",
            f"cpu_count={os.cpu_count()}",
            f"perf_event_paranoid={paranoid_path.read_text().strip() if paranoid_path.exists() else 'unknown'}",
            f"weights_source={self.run_weight_snapshot if self.run_weight_snapshot else 'existing'}",
            f"weights_sha256={self.run_weight_sha256}",
            "benchmark_semantics=end-to-end adaptive system from identical initial model snapshot",
            "",
            "[cpu]",
        ]
        cpuinfo = Path("/proc/cpuinfo").read_text(errors="replace")
        m = re.search(r"^model name\s*:\s*(.+)$", cpuinfo, re.M)
        lines.append(m.group(1) if m else "unknown")
        lines += ["", "[link]"]
        lines.append(
            run(
                ["ip", "-details", "link", "show", "dev", self.args.interface],
                capture=True,
                check=False,
            ).stdout
        )
        if shutil.which("ethtool"):
            lines += ["", "[offloads]"]
            lines.append(
                run(
                    ["ethtool", "-k", self.args.interface],
                    capture=True,
                    check=False,
                ).stdout
            )
        governors = []
        for p in Path("/sys/devices/system/cpu").glob("cpu*/cpufreq/scaling_governor"):
            try:
                governors.append(p.read_text().strip())
            except OSError:
                pass
        lines += ["", "[cpu_governors]", ",".join(sorted(set(governors))) or "unknown"]
        (self.save_dir / "environment.txt").write_text("\n".join(lines) + "\n")

    def _restore_run_weights(self):
        self.weight_file.parent.mkdir(parents=True, exist_ok=True)
        shutil.copy2(self.canonical_weight_snapshot, self.weight_file)

    def _restore_original_weights(self):
        try:
            if self.original_weight_existed and self.original_weight_backup.exists():
                self.weight_file.parent.mkdir(parents=True, exist_ok=True)
                shutil.copy2(self.original_weight_backup, self.weight_file)
            elif not self.original_weight_existed:
                self.weight_file.unlink(missing_ok=True)
        except OSError:
            pass

    def _start_netpredictor(self, label, wt, log_path):
        log = log_path.open("w")
        self.active_np = subprocess.Popen(
            ["./netpredictor", self.args.interface, "--silent"],
            cwd=wt,
            stdout=log,
            stderr=subprocess.STDOUT,
            text=True,
        )
        time.sleep(2)
        if self.active_np.poll() is not None:
            log.close()
            raise SystemExit(
                f"{label} netpredictor failed to start:\n"
                + log_path.read_text(errors="replace")
            )
        return log

    def run_case(self, label, wt, sha, round_no, order):
        prefix = self.runs_dir / f"r{round_no:02d}_{order}_{label}"
        print(f"[perf-ab] round={round_no} order={order} case={label} sha={sha[:12]}")

        # Warmup is intentionally isolated from the measured process.  It warms
        # caches/network state, then the process is stopped and the canonical
        # model snapshot is restored before the measured process starts.
        if self.args.warmup > 0:
            self._restore_run_weights()
            warmup_log_path = Path(str(prefix) + ".warmup.netpredictor.log")
            warmup_log = self._start_netpredictor(label, wt, warmup_log_path)
            try:
                warmup = run(
                    [
                        "iperf3", "-c", self.args.target,
                        "-t", str(self.args.warmup),
                        "-P", str(self.args.parallel),
                    ],
                    capture=True,
                    check=False,
                )
            finally:
                stop_process(self.active_np)
                self.active_np = None
                warmup_log.close()
            if warmup.returncode != 0:
                raise SystemExit(f"iperf3 warmup failed for {label}: {warmup.stderr}")

        self._restore_run_weights()
        initial_weights_sha256 = sha256_file(self.weight_file)
        if initial_weights_sha256 != self.run_weight_sha256:
            raise SystemExit(
                f"model snapshot restore mismatch for {label}: "
                f"{initial_weights_sha256} != {self.run_weight_sha256}"
            )

        np_log_path = Path(str(prefix) + ".netpredictor.log")
        np_log = self._start_netpredictor(label, wt, np_log_path)

        target_ip = socket.gethostbyname(self.args.target)
        rtt_path = Path(str(prefix) + ".rtt_ms")
        sampler = RttSampler(target_ip, rtt_path)

        busy0, total0 = cpu_snapshot()
        txp0 = iface_counter(self.args.interface, "tx_packets")
        txb0 = iface_counter(self.args.interface, "tx_bytes")
        ticks0 = proc_ticks(self.active_np.pid)
        clk_tck = os.sysconf(os.sysconf_names["SC_CLK_TCK"])

        perf_path = Path(str(prefix) + ".perf.stat")
        iperf_path = Path(str(prefix) + ".iperf.json")
        perf_stderr_path = Path(str(prefix) + ".perf.stderr")

        sampler.start()
        t0_ns = time.monotonic_ns()
        with iperf_path.open("w") as f:
            perf_proc = subprocess.Popen(
                perf_iperf_command(
                    self.args.target,
                    self.args.duration,
                    self.args.parallel,
                    perf_path,
                ),
                stdout=f,
                stderr=subprocess.PIPE,
                text=True,
            )
            _, perf_stderr = perf_proc.communicate()
        t1_ns = time.monotonic_ns()
        perf_stderr_path.write_text(perf_stderr or "")
        sampler.stop()

        ticks1 = proc_ticks(self.active_np.pid)
        txp1 = iface_counter(self.args.interface, "tx_packets")
        txb1 = iface_counter(self.args.interface, "tx_bytes")
        busy1, total1 = cpu_snapshot()

        stop_process(self.active_np)
        self.active_np = None
        np_log.close()

        training_samples_total = parse_training_samples(np_log_path)
        post_run_weights_sha256 = (
            sha256_file(self.weight_file) if self.weight_file.is_file() else None
        )

        if perf_proc.returncode != 0:
            raise SystemExit(
                f"perf/iperf3 failed for {label} with rc={perf_proc.returncode}: "
                f"{perf_stderr.strip()}"
            )

        try:
            perf = validate_perf(perf_path)
        except ValueError as exc:
            raise SystemExit(f"invalid perf counters for {label}: {exc}") from exc

        try:
            throughput_mbps, retransmits = parse_iperf(iperf_path)
        except (json.JSONDecodeError, OSError, TypeError, ValueError) as exc:
            raise SystemExit(f"invalid iperf3 JSON for {label}: {exc}") from exc

        elapsed = max((t1_ns - t0_ns) / 1e9, 1e-9)
        tx_packets = txp1 - txp0
        tx_bytes = txb1 - txb0
        cpu_total_delta = total1 - total0
        cpu_busy_delta = busy1 - busy0
        np_cpu_s = (ticks1 - ticks0) / clk_tck

        result = {
            "label": label,
            "ref": self.args.baseline_ref if label == "baseline" else self.args.candidate_ref,
            "sha": sha,
            "round": round_no,
            "order": order,
            "duration_s": self.args.duration,
            "elapsed_s": elapsed,
            "initial_weights_sha256": initial_weights_sha256,
            "post_run_weights_sha256": post_run_weights_sha256,
            "training_samples_total": training_samples_total,
            "throughput_mbps": throughput_mbps,
            "retransmits": retransmits,
            "tx_packets": tx_packets,
            "tx_bytes": tx_bytes,
            "tx_pps": tx_packets / elapsed,
            "system_cpu_busy_pct": (
                cpu_busy_delta * 100.0 / cpu_total_delta
                if cpu_total_delta > 0 else None
            ),
            "netpredictor_userspace_cpu_pct": np_cpu_s * 100.0 / elapsed,
            "cycles": perf["cycles"],
            "instructions": perf["instructions"],
            "cache_misses": perf["cache-misses"],
            "context_switches": perf["context-switches"],
            "cpu_migrations": perf["cpu-migrations"],
            "cycles_per_tx_packet": (
                perf["cycles"] / tx_packets if tx_packets > 0 else None
            ),
            "instructions_per_tx_packet": (
                perf["instructions"] / tx_packets if tx_packets > 0 else None
            ),
            "rtt_samples": len(sampler.samples),
            "rtt_p50_ms": percentile(sampler.samples, 0.50),
            "rtt_p99_ms": percentile(sampler.samples, 0.99),
            "rtt_max_ms": max(sampler.samples) if sampler.samples else None,
        }
        Path(str(prefix) + ".json").write_text(
            json.dumps(result, indent=2, sort_keys=True) + "\n"
        )
        time.sleep(self.args.cooldown)

    def compare(self):
        rows = [
            json.loads(path.read_text())
            for path in sorted(self.runs_dir.glob("*.json"))
        ]
        baseline = [r for r in rows if r.get("sha") == self.baseline_sha]
        candidate = [r for r in rows if r.get("sha") == self.candidate_sha]

        output = {
            "baseline_sha": self.baseline_sha,
            "candidate_sha": self.candidate_sha,
            "baseline_runs": len(baseline),
            "candidate_runs": len(candidate),
            "metrics": {},
            "paired_round_deltas": {},
        }

        md = [
            "# NetP Git-ref performance A/B",
            "",
            f"- Baseline: {self.baseline_sha}",
            f"- Candidate: {self.candidate_sha}",
            f"- Runs: {len(baseline)} baseline + {len(candidate)} candidate",
            "- Central estimate: median across repeated AB/BA runs",
            "",
            "| Metric | Baseline median | Candidate median | Raw delta | Preferred |",
            "|---|---:|---:|---:|---|",
        ]

        b_by_round = {r["round"]: r for r in baseline}
        c_by_round = {r["round"]: r for r in candidate}

        for key, title, direction in METRICS:
            b = aggregate(baseline, key)
            c = aggregate(candidate, key)
            bmed = b["median"] if b else None
            cmed = c["median"] if c else None
            raw_delta = delta_pct(bmed, cmed)
            paired = []
            for rnd in sorted(set(b_by_round) & set(c_by_round)):
                bv = b_by_round[rnd].get(key)
                cv = c_by_round[rnd].get(key)
                if (
                    isinstance(bv, (int, float))
                    and isinstance(cv, (int, float))
                    and bv != 0
                ):
                    paired.append((cv - bv) * 100.0 / bv)
            paired_med = statistics.median(paired) if paired else None
            output["metrics"][key] = {
                "baseline": b,
                "candidate": c,
                "candidate_vs_baseline_pct": raw_delta,
                "preferred_direction": direction,
            }
            output["paired_round_deltas"][key] = {
                "n": len(paired),
                "median_pct": paired_med,
                "values_pct": paired,
            }
            delta_text = "n/a" if raw_delta is None else f"{raw_delta:+.2f}%"
            md.append(
                f"| {title} | {fmt(bmed)} | {fmt(cmed)} | {delta_text} | {direction} |"
            )

        md += [
            "",
            "## Paired AB/BA deltas",
            "",
            "Positive means the candidate is numerically higher. Paired values reduce slow time/thermal drift.",
            "",
            "| Metric | Median paired delta |",
            "|---|---:|",
        ]
        for key, title, _ in METRICS:
            v = output["paired_round_deltas"][key]["median_pct"]
            md.append(
                f"| {title} | {'n/a' if v is None else f'{v:+.2f}%'} |"
            )

        md += [
            "",
            "## Interpretation constraints",
            "",
            "- System-wide perf counters include iperf3, kernel networking, interrupts and background work. They are same-host A/B evidence, not isolated eBPF instruction counts.",
            "- TC egress can observe GSO/TSO packets. Keep NIC offload settings unchanged; environment.txt records them when ethtool is available.",
            "- TCP RTT p99 is sampled from ss -tin at roughly 10 Hz.",
            "- Every measured process starts from the same immutable model snapshot; online adaptation during the run is part of the system under test.",
            "- Treat an optimization as material when paired deltas have consistent sign and exceed run-to-run spread.",
            "",
        ]

        (self.save_dir / "compare.json").write_text(
            json.dumps(output, indent=2, sort_keys=True) + "\n"
        )
        (self.save_dir / "compare.md").write_text("\n".join(md) + "\n")
        print((self.save_dir / "compare.md").read_text())

    def execute(self):
        try:
            self.setup()
            for rnd in range(1, self.args.rounds + 1):
                if rnd % 2:
                    self.run_case(
                        "baseline", self.base_wt, self.baseline_sha, rnd, "A"
                    )
                    self.run_case(
                        "candidate", self.cand_wt, self.candidate_sha, rnd, "B"
                    )
                else:
                    self.run_case(
                        "candidate", self.cand_wt, self.candidate_sha, rnd, "A"
                    )
                    self.run_case(
                        "baseline", self.base_wt, self.baseline_sha, rnd, "B"
                    )
            self.compare()
            print(f"[perf-ab] results: {self.save_dir}")
        finally:
            self.cleanup()


def parser():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("--baseline-ref", required=True)
    p.add_argument("--candidate-ref", required=True)
    p.add_argument("--interface", required=True)
    p.add_argument("--target", required=True)
    p.add_argument("--duration", type=int, default=30)
    p.add_argument("--warmup", type=int, default=8)
    p.add_argument("--rounds", type=int, default=4)
    p.add_argument("--parallel", type=int, default=4)
    p.add_argument("--cooldown", type=int, default=3)
    p.add_argument("--weights")
    p.add_argument("--save-dir")
    return p


def main():
    args = parser().parse_args()
    for name in ("duration", "warmup", "rounds", "parallel", "cooldown"):
        if getattr(args, name) < 0:
            raise SystemExit(f"--{name.replace('_', '-')} must be >= 0")
    if args.duration == 0 or args.rounds == 0 or args.parallel == 0:
        raise SystemExit("duration, rounds and parallel must be > 0")
    Benchmark(args).execute()


if __name__ == "__main__":
    main()

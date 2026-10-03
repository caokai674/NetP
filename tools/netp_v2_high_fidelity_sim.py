#!/usr/bin/env python3
"""高真合成 dataplane 模拟器。

该程序按离散 packet tick 重放仓库中的因果场景，并实现 NetP v2 的关键
数据面语义：七维 EMA 特征、机械门控、10ms 推理间隔缓存、TinyNN 定点
推理、在线训练和双槽模型发布。输出是逐 tick 的原始 CSV 与逐 run JSON。

它用于在没有真实 NIC、kernel BTF 或 PMU 时验证控制逻辑和实验管线；输出
中的 work_units 是模拟工作量单位，不能解释成真实 CPU cycles。
"""

from __future__ import annotations

import argparse
import csv
import hashlib
import json
import math
import random
import statistics
from dataclasses import dataclass
from pathlib import Path


SCALE = 256
EMA_FAST = 128
EMA_MID = 25
EMA_SLOW = 3
FAST_CACHE_MS = 1
INFERENCE_INTERVAL_MS = 10
SAFE_DEVIATION_PCT = 20
SAFE_VELOCITY_PCT = 15
SMOOTH_UP = 51
SMOOTH_DOWN = 25


@dataclass(frozen=True)
class Phase:
    load_pct: int
    duration_s: int
    description: str
    bandwidth_factor: float = 1.0


SCENARIOS = {
    "demo_predictive": (500, 15, [
        Phase(60, 10, "轻载-建立基线"),
        Phase(85, 10, "重载-接近瓶颈"),
        Phase(105, 15, "预警窗口-轻度过载"),
        Phase(125, 15, "风险升高-开始补偿"),
        Phase(160, 10, "严重过载-触发动作"),
        Phase(95, 10, "恢复-验证回落"),
    ]),
    "burst": (1500, 40, [
        Phase(85, 4, "基础负载"), Phase(300, 4, "突发冲击"),
        Phase(220, 5, "持续过载"), Phase(100, 2, "短暂缓解"),
        Phase(350, 4, "二次突发"), Phase(130, 4, "恢复中"),
        Phase(90, 3, "基础负载"),
    ]),
    "oscillation": (1500, 40, [
        Phase(80, 3, "谷底"), Phase(120, 3, "上升"),
        Phase(160, 4, "峰值-过载"), Phase(110, 3, "下降"),
        Phase(80, 2, "谷底"), Phase(130, 3, "上升"),
        Phase(200, 5, "峰值-严重过载"), Phase(120, 3, "下降"),
        Phase(90, 3, "谷底"),
    ]),
    "bandwidth_drop": (1200, 40, [
        Phase(90, 4, "正常运行", 1.0),
        Phase(140, 4, "带宽下降-临界", 0.70),
        Phase(200, 6, "带宽下降-过载", 0.45),
        Phase(250, 5, "带宽下降-严重", 0.30),
        Phase(150, 4, "部分恢复", 0.60),
        Phase(100, 4, "完全恢复", 1.0),
    ]),
}

CONFIG_SEED_OFFSET = {"baseline": 11, "mechanical": 23, "full": 37}


def clamp(value, low, high):
    return max(low, min(high, value))


def percentile(values, q):
    if not values:
        return None
    ordered = sorted(values)
    pos = (len(ordered) - 1) * q
    lo, hi = math.floor(pos), math.ceil(pos)
    if lo == hi:
        return ordered[lo]
    return ordered[lo] + (ordered[hi] - ordered[lo]) * (pos - lo)


def poisson(rng, mean):
    """Knuth poisson sampler for the small per-tick packet counts used here."""
    if mean <= 0:
        return 0
    if mean > 30:
        return max(0, int(round(rng.gauss(mean, math.sqrt(mean)))))
    limit = math.exp(-mean)
    product = 1.0
    count = 0
    while product > limit:
        count += 1
        product *= rng.random()
    return count - 1


class TinyNN:
    """7->8->1 network with float training and int16 inference."""

    def __init__(self):
        # Deterministic starting snapshot. The positive queue/velocity weights
        # make the synthetic controller respond to the same physical signals
        # that the kernel feature extractor exposes.
        self.w1 = [[0.0 for _ in range(8)] for _ in range(7)]
        self.b1 = [0.0] * 8
        self.w2 = [[0.0] for _ in range(8)]
        self.b2 = [-1.2]
        self.w1[0][0] = 0.9
        self.w1[1][0] = 1.1
        self.w1[2][1] = 0.7
        self.w1[5][1] = 1.5
        self.w1[6][2] = 0.8
        self.w2[0][0] = 1.6
        self.w2[1][0] = 1.2
        self.w2[2][0] = 0.7
        self.learning_rate = 0.01

    @staticmethod
    def sigmoid(value):
        value = clamp(value, -30.0, 30.0)
        return 1.0 / (1.0 + math.exp(-value))

    def forward_float(self, features):
        hidden = []
        for h in range(8):
            total = self.b1[h] + sum(features[i] * self.w1[i][h] for i in range(7))
            hidden.append(max(0.0, total))
        return self.sigmoid(self.b2[0] + sum(hidden[h] * self.w2[h][0] for h in range(8))), hidden

    def infer_quantized(self, features):
        inputs = [clamp(int(round(x * SCALE)), -32768, 32767) for x in features]
        w1 = [[clamp(int(round(value * SCALE)), -32768, 32767) for value in row] for row in self.w1]
        b1 = [clamp(int(round(value * SCALE)), -32768, 32767) for value in self.b1]
        w2 = [[clamp(int(round(row[0] * SCALE)), -32768, 32767)] for row in self.w2]
        b2 = clamp(int(round(self.b2[0] * SCALE)), -32768, 32767)
        hidden = []
        for h in range(8):
            raw = sum(inputs[i] * w1[i][h] for i in range(7))
            value = (raw >> 8) + b1[h]
            hidden.append(max(0, value))
        output = (sum(hidden[h] * w2[h][0] for h in range(8)) >> 8) + b2
        return int(round(self.sigmoid(clamp(output, -2048, 2048) / SCALE) * 100.0))

    def train(self, features, target):
        prediction, hidden = self.forward_float(features)
        error = prediction - target
        output_gradient = error * prediction * (1.0 - prediction)
        old_w2 = [row[0] for row in self.w2]
        for h in range(8):
            self.w2[h][0] -= self.learning_rate * output_gradient * hidden[h]
        self.b2[0] -= self.learning_rate * output_gradient
        for h in range(8):
            hidden_gradient = output_gradient * old_w2[h] * (1.0 if hidden[h] > 0 else 0.0)
            for i in range(7):
                self.w1[i][h] -= self.learning_rate * hidden_gradient * features[i]
            self.b1[h] -= self.learning_rate * hidden_gradient

    def snapshot_hash(self):
        values = []
        for row in self.w1:
            values.extend(row)
        values.extend(self.b1)
        for row in self.w2:
            values.extend(row)
        values.extend(self.b2)
        return hashlib.sha256(
            ",".join(f"{value:.9g}" for value in values).encode()
        ).hexdigest()


class ModelPublisher:
    def __init__(self, interval):
        self.interval = interval
        self.active_slot = 0
        self.generation = 0
        self.attempts = 0
        self.failures = 0
        self.publishes = 0

    def maybe_publish(self, train_count):
        if train_count <= 0 or train_count % self.interval:
            return
        self.attempts += 1
        # The simulator models the lock-protected two-step transaction. There
        # is no injected failure in the normal run; stress mode can inject one.
        self.active_slot ^= 1
        self.generation += 1
        self.publishes += 1


class FlowContext:
    def __init__(self):
        self.initialized = False
        self.fast = 0.0
        self.mid = 0.0
        self.slow = 0.0
        self.ultra_slow = 0.0
        self.last_velocity = 0.0
        self.osc = 0.0
        self.smooth_risk = 0
        self.cached_risk = 0
        self.last_inference_ms = -INFERENCE_INTERVAL_MS
        self.fast_cache_until_ms = 0

    def features(self, rtt_us, queue_delay_ms, capacity_ratio):
        if not self.initialized:
            self.fast = self.mid = self.slow = self.ultra_slow = rtt_us
            self.initialized = True
        self.fast += (rtt_us - self.fast) * EMA_FAST / 256.0
        self.mid += (rtt_us - self.mid) * EMA_MID / 256.0
        self.slow += (rtt_us - self.slow) * EMA_SLOW / 256.0
        self.ultra_slow += (rtt_us - self.ultra_slow) / 1024.0
        velocity = self.mid - self.slow
        acceleration = velocity - self.last_velocity
        self.last_velocity = velocity
        oscillation = (self.fast - self.mid) - (self.mid - self.slow)
        self.osc += (oscillation - self.osc) * 26 / 256.0
        divisor = max(self.slow, 256.0)
        values = [
            (self.fast - self.slow) / divisor,
            velocity / divisor,
            acceleration / divisor,
            capacity_ratio - 1.0,
            (self.slow - self.ultra_slow) / divisor,
            queue_delay_ms / 100.0,
            self.osc / divisor,
        ]
        return [clamp(value, -128.0, 128.0) for value in values], velocity

    def mechanical_fast(self, no_loss):
        slow = max(abs(self.slow), 256.0)
        return (
            no_loss
            and abs(self.fast - self.mid) * 100 < slow * SAFE_DEVIATION_PCT
            and abs(self.last_velocity) * 100 < slow * SAFE_VELOCITY_PCT
            and self.smooth_risk < 60
        )


class Simulator:
    def __init__(self, scenario, duration, seed, publish_interval):
        if scenario not in SCENARIOS:
            raise ValueError(f"unknown scenario: {scenario}")
        self.scenario = scenario
        self.duration = duration
        self.seed = seed
        self.publish_interval = publish_interval
        self.bandwidth_kbit, self.queue_limit, self.phases = SCENARIOS[scenario]
        self.dt_ms = 1
        self.packet_size = 1200

    def phase_at(self, elapsed_s):
        offset = 0
        for index, phase in enumerate(self.phases):
            if elapsed_s < offset + phase.duration_s:
                return index, phase
            offset += phase.duration_s
        return len(self.phases) - 1, self.phases[-1]

    def run(self, config, run_number):
        run_seed = self.seed + run_number * 1009 + CONFIG_SEED_OFFSET[config]
        rng = random.Random(run_seed)
        context = FlowContext()
        network = TinyNN()
        publisher = ModelPublisher(self.publish_interval)
        queue_high = 0.0
        queue_normal_target = 0.0
        queue_normal_background = 0.0
        service_credit = 0.0
        target_cwnd = 1.0
        last_loss = False
        work_units = 0.0
        target_delivered = 0
        target_arrivals = 0
        target_drops = 0
        total_arrivals = 0
        total_drops = 0
        inference_count = 0
        training_count = 0
        gating_fast = 0
        gating_slow = 0
        qos_applied = 0
        predicted_high = 0
        true_loss_ticks = 0
        false_positive = 0
        false_negative = 0
        rtts = []
        events = []
        previous_phase = -1
        phase_start_tick = 0
        phase_detection = {}
        phase_loss_seen = {}
        elapsed_ticks = int(self.duration * 1000)

        for tick in range(elapsed_ticks):
            elapsed_s = tick * self.dt_ms / 1000.0
            phase_index, phase = self.phase_at(elapsed_s)
            if phase_index != previous_phase:
                previous_phase = phase_index
                phase_start_tick = tick
                phase_detection[phase_index] = None
                phase_loss_seen[phase_index] = False
            service_pps = self.bandwidth_kbit * 1000 / 8 / self.packet_size * phase.bandwidth_factor
            service_credit += service_pps * self.dt_ms / 1000.0
            queue_delay_ms = (
                queue_high + queue_normal_target + queue_normal_background
            ) / max(service_pps, 1.0) * 1000.0
            rtt_ms = 20.0 + queue_delay_ms
            rtts.append(rtt_ms)

            total_rate = service_pps * phase.load_pct / 100.0
            target_rate = total_rate * 0.25 * target_cwnd
            background_rate = total_rate * 0.75
            target_in = poisson(rng, target_rate * self.dt_ms / 1000.0)
            background_in = poisson(rng, background_rate * self.dt_ms / 1000.0)
            total_in = target_in + background_in
            total_arrivals += total_in
            target_arrivals += target_in

            features, velocity = context.features(rtt_ms * 1000.0, queue_delay_ms, phase.bandwidth_factor)
            no_loss = not last_loss
            fast_path = config != "baseline" and context.mechanical_fast(no_loss)
            risk = context.cached_risk
            action = "none"
            did_infer = False

            if config == "baseline":
                work_units += total_in * 1.0
            elif fast_path:
                gating_fast += total_in
                work_units += total_in * 1.25
                context.fast_cache_until_ms = tick + FAST_CACHE_MS
            else:
                gating_slow += total_in
                work_units += total_in * 2.5
                if config == "full" and tick - context.last_inference_ms >= INFERENCE_INTERVAL_MS:
                    risk = network.infer_quantized(features)
                    context.cached_risk = risk
                    context.last_inference_ms = tick
                    inference_count += 1
                    did_infer = True
                    work_units += 32.0
                alpha = SMOOTH_UP if risk > context.smooth_risk else SMOOTH_DOWN
                context.smooth_risk = (alpha * risk + (256 - alpha) * context.smooth_risk) // 256
                if config == "full" and context.smooth_risk >= 60:
                    action = "qos"
                    qos_applied += target_in

            high_in = target_in if action == "qos" else 0
            normal_target_in = target_in - high_in
            free = max(
                0.0,
                self.queue_limit - queue_high - queue_normal_target - queue_normal_background,
            )
            if config == "full" and high_in:
                accepted_high = min(float(high_in), free)
                queue_high += accepted_high
                free -= accepted_high
            else:
                accepted_high = 0.0
            normal_total = normal_target_in + background_in
            accepted_normal = min(float(normal_total), free)
            # Share the ordinary queue fairly between target and background
            # packets; high-priority target packets have already been removed.
            accepted_target_normal = min(
                float(normal_target_in),
                accepted_normal * normal_target_in / max(normal_total, 1),
            )
            accepted_background = accepted_normal - accepted_target_normal
            queue_normal_target += accepted_target_normal
            queue_normal_background += accepted_background
            free -= accepted_normal
            dropped_target = (high_in - int(accepted_high)) + (normal_target_in - int(accepted_target_normal))
            dropped_background = background_in - int(accepted_background)
            total_drops += dropped_target + dropped_background
            target_drops += dropped_target
            phase_loss_seen[phase_index] |= dropped_target > 0
            last_loss = dropped_target > 0

            service = int(service_credit)
            service_credit -= service
            from_high = min(service, int(queue_high))
            queue_high -= from_high
            service -= from_high
            normal_queued = queue_normal_target + queue_normal_background
            from_normal = min(service, int(normal_queued))
            target_share = (
                from_normal * queue_normal_target / normal_queued
                if normal_queued > 0 else 0.0
            )
            queue_normal_target = max(0.0, queue_normal_target - target_share)
            queue_normal_background = max(0.0, queue_normal_background - (from_normal - target_share))
            target_delivered += from_high + int(target_share)

            if last_loss:
                target_cwnd = max(0.35, target_cwnd * 0.90)
            else:
                target_cwnd = min(1.0, target_cwnd + 0.0008)

            is_high_prediction = config == "full" and context.smooth_risk >= 60
            if is_high_prediction:
                predicted_high += 1
                if not last_loss:
                    false_positive += 1
            elif last_loss:
                false_negative += 1
            if last_loss:
                true_loss_ticks += 1
            if phase_detection[phase_index] is None and is_high_prediction and not phase_loss_seen[phase_index]:
                phase_detection[phase_index] = tick - phase_start_tick
            if did_infer:
                events.append({
                    "t_ms": tick,
                    "phase": phase_index,
                    "risk": risk,
                    "smooth_risk": context.smooth_risk,
                    "inference": 1,
                    "generation": publisher.generation,
                })

            if config == "full" and last_loss:
                network.train(features, 1.0)
                training_count += 1
                work_units += 8.0
                publisher.maybe_publish(training_count)

            if tick % 10 == 0:
                events.append({
                    "t_ms": tick,
                    "phase": phase_index,
                    "phase_desc": phase.description,
                    "load_pct": phase.load_pct,
                    "bandwidth_factor": phase.bandwidth_factor,
                    "queue_packets": round(queue_high + queue_normal_target + queue_normal_background, 4),
                    "rtt_ms": round(rtt_ms, 4),
                    "arrivals": total_in,
                    "target_drops": dropped_target,
                    "risk": risk,
                    "smooth_risk": context.smooth_risk,
                    "action": action,
                    "inference": int(did_infer),
                    "generation": publisher.generation,
                })

        elapsed = max(self.duration, 0.001)
        throughput_mbps = target_delivered * self.packet_size * 8 / elapsed / 1_000_000.0
        inferred_trigger = inference_count * 100.0 / max(gating_slow, 1)
        detection_values = [
            value for value in phase_detection.values() if value is not None
        ]
        result = {
            "scenario": self.scenario,
            "config": config,
            "run": run_number,
            "seed": run_seed,
            "duration_s": self.duration,
            "throughput_mbps": throughput_mbps,
            "rtt_p50_ms": percentile(rtts, 0.50),
            "rtt_p95_ms": percentile(rtts, 0.95),
            "rtt_p99_ms": percentile(rtts, 0.99),
            "target_arrivals": target_arrivals,
            "target_delivered": target_delivered,
            "target_drops": target_drops,
            "drop_rate_pct": target_drops * 100.0 / max(target_arrivals, 1),
            "total_drops": total_drops,
            "retransmits_estimated": target_drops,
            "inference_count": inference_count,
            "inference_trigger_rate_pct": inferred_trigger,
            "training_count": training_count,
            "training_rate_per_s": training_count / elapsed,
            "publish_attempts": publisher.attempts,
            "publish_failures": publisher.failures,
            "publishes": publisher.publishes,
            "publish_rate_per_s": publisher.publishes / elapsed,
            "active_slot": publisher.active_slot,
            "generation": publisher.generation,
            "gating_fast_packets": gating_fast,
            "gating_slow_packets": gating_slow,
            "gating_fast_pct": gating_fast * 100.0 / max(gating_fast + gating_slow, 1),
            "qos_applied_packets": qos_applied,
            "false_positive_ticks": false_positive,
            "false_negative_ticks": false_negative,
            "true_loss_ticks": true_loss_ticks,
            "detection_latency_median_ms": statistics.median(
                [value * self.dt_ms for value in detection_values]
            ) if detection_values else None,
            "simulated_work_units": work_units,
            "work_units_per_packet": work_units / max(total_arrivals, 1),
            "final_model_sha256": network.snapshot_hash(),
            "raw_event_count": len(events),
        }
        return result, events


def summarize(rows):
    metrics = (
        "throughput_mbps", "rtt_p50_ms", "rtt_p95_ms", "rtt_p99_ms",
        "drop_rate_pct", "retransmits_estimated", "inference_trigger_rate_pct",
        "training_rate_per_s", "publish_rate_per_s", "gating_fast_pct",
        "qos_applied_packets", "detection_latency_median_ms",
        "false_positive_ticks", "false_negative_ticks", "work_units_per_packet",
    )
    output = {}
    for config in ("baseline", "mechanical", "full"):
        selected = [row for row in rows if row["config"] == config]
        config_summary = {}
        for metric in metrics:
            values = [row[metric] for row in selected if row.get(metric) is not None]
            config_summary[metric] = {
                "n": len(values),
                "median": statistics.median(values) if values else None,
                "min": min(values) if values else None,
                "max": max(values) if values else None,
            }
        output[config] = config_summary
    return output


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--scenario", choices=sorted(SCENARIOS), default="demo_predictive")
    parser.add_argument("--duration", type=float, default=30.0)
    parser.add_argument("--runs", type=int, default=5)
    parser.add_argument("--seed", type=int, default=20261002)
    parser.add_argument("--publish-interval", type=int, default=50)
    parser.add_argument("--save-dir", type=Path, default=None)
    args = parser.parse_args()
    if args.duration <= 0 or args.runs < 5 or args.publish_interval <= 0:
        parser.error("duration must be >0, runs must be >=5, publish-interval must be >0")
    save_dir = args.save_dir or Path("logs") / f"netp_v2_sim_{args.scenario}"
    save_dir.mkdir(parents=True, exist_ok=True)
    simulator = Simulator(args.scenario, args.duration, args.seed, args.publish_interval)
    rows = []
    for run_number in range(1, args.runs + 1):
        for config in ("baseline", "mechanical", "full"):
            result, events = simulator.run(config, run_number)
            run_dir = save_dir / "runs" / f"{config}_{run_number:02d}"
            run_dir.mkdir(parents=True, exist_ok=True)
            (run_dir / "result.json").write_text(json.dumps(result, indent=2, sort_keys=True) + "\n")
            if events:
                with (run_dir / "events.csv").open("w", newline="") as output:
                    fields = sorted({key for event in events for key in event})
                    writer = csv.DictWriter(output, fieldnames=fields, extrasaction="ignore")
                    writer.writeheader()
                    writer.writerows(events)
            rows.append(result)
    summary = {
        "kind": "high_fidelity_synthetic_simulation",
        "warning": "simulated_work_units are not hardware cycles and do not replace Linux/eBPF dataplane runs",
        "scenario": args.scenario,
        "duration_s": args.duration,
        "runs": args.runs,
        "seed": args.seed,
        "configs": summarize(rows),
    }
    (save_dir / "all_runs.json").write_text(json.dumps(rows, indent=2, sort_keys=True) + "\n")
    (save_dir / "summary.json").write_text(json.dumps(summary, indent=2, sort_keys=True) + "\n")
    with (save_dir / "all_runs.csv").open("w", newline="") as output:
        fields = sorted({key for row in rows for key in row})
        writer = csv.DictWriter(output, fieldnames=fields)
        writer.writeheader()
        writer.writerows(rows)
    print(json.dumps(summary, indent=2, sort_keys=True))


if __name__ == "__main__":
    main()

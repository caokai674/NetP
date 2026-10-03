# NetP v2 dataplane benchmark report

状态：模板已随验证工具提交，真实 Linux/eBPF dataplane 数据待在目标机器执行后填写。没有原始 run 文件时，不把结果写成性能结论。

## 验证对象

| 项目 | 值 |
|---|---|
| NetP commit | `393937a8e508978b3f4fabb46dcebed967dc5145` |
| 测试时间 | 待填写 |
| 测试主机 / CPU | 待填写 |
| Linux kernel | 待填写 |
| NIC / driver | 待填写 |
| CPU governor | 待填写 |
| IRQ / RPS / RFS affinity | 待填写 |
| 网络拓扑与目标端 | 待填写 |
| NIC offload 设置 | 待填写 |
| 固定模型快照 SHA-256 | 待填写 |

`tools/netp_v2_benchmark.py` 会把这些信息写入 `environment.json`、`environment.txt`，并把每个 run 的 perf、iperf3、RTT、NetP CSV 和 JSON 原始记录写入同一个结果目录。

## CI 与加载验证

在进入 dataplane 测试前必须执行：

```bash
make clean
make -j"$(nproc)"
python3 -m py_compile tools/perf_ref_ab.py tools/test_perf_ref_ab.py tools/netp_v2_benchmark.py
python3 -m unittest -v tools/test_perf_ref_ab.py
g++ -std=c++17 -O2 -Wall -Wextra tools/test_model_publisher.cpp -lbpf -lelf -o /tmp/test_model_publisher
/tmp/test_model_publisher
sudo bpftool prog load src/bpf/core.bpf.o /sys/fs/bpf/netp_ci type classifier
sudo rm -f /sys/fs/bpf/netp_ci
```

CI 结果：待填写（build、eBPF 编译、ModelPublisher、benchmark 单测、verifier load 必须全部 green）。

## A/B 配置与命令

每个配置至少 5 个独立 run；工具以轮次旋转配置顺序，减少温度和后台负载漂移。三组共享 interface、kernel、NIC、CPU affinity、拓扑、iperf3 duration/parallel 和固定模型快照。

```bash
sudo python3 tools/netp_v2_benchmark.py \
  --interface eth0 \
  --target 192.0.2.10 \
  --weights ./known-good-weights.bin \
  --affinity 2-5 \
  --duration 30 \
  --warmup 8 \
  --runs 5 \
  --parallel 4 \
  --save-dir ./logs/netp_v2_<timestamp>
```

配置含义：

* `baseline`：不启动 NetP，使用 reference stack。
* `mechanical`：启动 NetP，使用 `--ai-disabled --no-training`，保留机械门控与 dataplane 处理。
* `full`：启动 NetP，启用 AI、AdaptiveGating 和在线训练；`--publish-interval` 可用于压力实验。

`all_runs.json` 和 `all_runs.csv` 保留每个 run 的原始派生指标；`runs/<config>_<n>/` 下保留 `iperf.json`、`perf.stat`、`perf.stderr`、`rtt_ms.txt`、`result.json` 及 NetP 的 `netpredictor.csv`。不得只保留 summary。

## 指标与统计方法

每个 run 记录 TCP throughput、RTT p50/p95/p99/max、system CPU、NetP userspace CPU、cycles、instructions、context switches、cache misses、packet rate、TX/RX drops、TCP retransmits，以及 NetP 的 inference count/trigger rate、training rate、publish attempts/failures/successes/rate、active slot 和 generation。`summary.json` 对每组给出 median、min、max 和重复次数；异常 run 另列于下表。

| 配置 | n | throughput median | p50 / p95 / p99 median | CPU median | cycles/packet median | instructions/packet median | retransmits median | 异常 run |
|---|---:|---:|---:|---:|---:|---:|---:|---|
| Baseline | 待填写 | 待填写 | 待填写 | 待填写 | 待填写 | 待填写 | 待填写 | 待填写 |
| Mechanical-only | 待填写 | 待填写 | 待填写 | 待填写 | 待填写 | 待填写 | 待填写 | 待填写 |
| Full NetP | 待填写 | 待填写 | 待填写 | 待填写 | 待填写 | 待填写 | 待填写 | 待填写 |

解释 perf 计数器时要注明它们是整机窗口，包含 iperf3、内核网络栈、中断和后台任务；它们不能单独等同于 eBPF 指令数。关闭 TSO/GSO/GRO 的实验必须另组记录，不能与默认 offload 结果混合。

## AI 路径成本

### Fast path

从 Mechanical-only 与 Full NetP 的 `netpredictor.csv` 检查 `gating_fast`、`gating_slow`、`inference_count` 和 `inference_trigger_rate_pct`。稳定流量下，AI 未触发时 Full NetP 的 cycles/packet、instructions/packet 与 Mechanical-only 的差值是 fast path 增量成本。

### 单次 inference

在相同流量下使用 slow-path 包数或 inference count 归一化 cycles/instructions，并结合 BPF map 操作和 146B snapshot copy 的实现检查。若 inference 数接近零，不能报告单次 inference 成本，应补充提高 slow-path 触发率的实验。

### ModelPublisher

从 `publish_attempts`、`publish_failures`、`publishes` 和 `publish_rate_per_s` 统计失败率与发布频率。高并发压力期间若出现 verifier/runtime error、发布失败、generation 不一致、死锁或 stall，该 run 标记为失败并保留原始日志。

## 长时间压力与竞态

至少执行 30–60 分钟；单独保存压力实验目录。提高 packet rate、CPU 并发度和 `--publish-interval`，同时监控 kernel warning、BPF runtime error、publish failure、mixed-generation anomaly、crash、deadlock、memory growth 和 packet stall。PR #3 的验收条件是 `active_slot`、generation、`bpf_spin_lock` 和 per-CPU snapshot 在压力期间保持一致，且没有崩溃或卡死。

## AI 增量收益

成本确认后，再构造正常稳定链路、突发拥塞、随机丢包、RTT 上升、带宽突降和恢复阶段。每个场景都比较 Baseline、Mechanical-only、Full NetP，并记录 congestion detection latency、false positive/negative、recovery time、throughput loss、retransmission 和 tail latency。结论优先写 Full NetP 相对 Mechanical-only 的增量收益。

## 工程结论

1. NetP v2 为 dataplane 增加的真实成本：待填写（按同机 paired run 的 median 和 min-max 报告）。
2. AI 控制收益是否覆盖成本：待填写（只在 Full NetP 相对 Mechanical-only 的收益和成本均有原始数据时回答）。

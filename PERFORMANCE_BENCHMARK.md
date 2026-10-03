# NetP Git-ref 性能 A/B 测试

## v2 三配置 dataplane 验证

要回答 NetP v2 的实际成本和 AI 增量收益，使用 `tools/netp_v2_benchmark.py` 在同一台 Linux 主机上运行 Baseline、Mechanical-only、Full NetP 三组配置。每组默认 5 次，逐 run 保存 JSON、CSV、perf、iperf3 和 RTT 原始数据：

```bash
sudo python3 tools/netp_v2_benchmark.py \
  --interface eth0 --target 192.0.2.10 \
  --weights ./known-good-weights.bin \
  --affinity 2-5 --duration 30 --warmup 8 --runs 5 --parallel 4 \
  --save-dir ./logs/netp_v2_$(date +%Y%m%d_%H%M%S)
```

Baseline 不启动 NetP；Mechanical-only 以 `--ai-disabled --no-training` 启动；Full NetP 启用 AI、AdaptiveGating 和在线训练。固定快照会在每个 NetP run 前恢复，避免前一轮在线学习污染后一轮。完整填写规则见 `report/netp_v2_benchmark.md`。

没有 kernel BTF、PMU 或 CAP_NET_ADMIN 时，可先运行高真合成模拟器检查控制逻辑和原始数据管线。模拟报告见 `report/netp_v2_simulation.md`；其工作量单位不能当作硬件 cycles。

```bash
python3 tools/netp_v2_high_fidelity_sim.py --scenario burst --duration 30 --runs 5 \
  --save-dir logs/netp_v2_sim_burst
```

用于比较两个 NetP Git revision 在**相同初始模型快照**下的端到端运行性能。现有 `scripts/netsim_ab_test.sh` 比较“无 NetP / 有 NetP”的功能效果；本工具比较“旧版 NetP / 新版 NetP”的 CPU、PPS、吞吐和延迟成本，并保留在线学习作为被测系统负载的一部分。

## 前置条件

Debian 12/13：

```bash
sudo apt install iperf3 linux-perf iproute2 python3 git make
```

远端测试机：

```bash
iperf3 -s
```

测试机保持固定 CPU governor、NIC offload、IRQ/RPS/RFS 配置。工具会把当前环境写入 `environment.txt`。

## v2 合并前后对比

PR #1 squash merge 为：

```
92d12c41287605a2884423bf35d5f6f4a8d036fc
```

直接比较该提交与它的父提交：

```bash
sudo python3 tools/perf_ref_ab.py \
  --baseline-ref '92d12c41287605a2884423bf35d5f6f4a8d036fc^' \
  --candidate-ref '92d12c41287605a2884423bf35d5f6f4a8d036fc' \
  --interface eth0 \
  --target 192.168.1.10 \
  --duration 30 \
  --warmup 8 \
  --rounds 4 \
  --parallel 4
```

工具会建立 detached worktree，各版本只构建一次。每轮顺序交替：

```
Round 1: baseline -> candidate
Round 2: candidate -> baseline
Round 3: baseline -> candidate
Round 4: candidate -> baseline
```

这样可以降低温度、后台负载和时间漂移导致的系统误差。

## 权重控制

为保证 A/B 可复现，正式测试要求存在固定模型快照：

- 当前 `/var/netpredictor/weights.bin` 存在：启动时复制到结果目录，形成本次 benchmark 的 immutable canonical snapshot。
- 指定固定权重：

```bash
--weights ./known-good-weights.bin
```

若两者都不存在，benchmark 会直接退出，避免 Xavier 随机初始化把模型状态差异混入结果。

每个 case 的 warmup 使用独立 NetP 进程。warmup 完成后停止该进程、从 immutable canonical snapshot 重新恢复权重，再启动新的正式测量进程，因此 warmup 产生的在线训练状态不会进入正式测试。正式测量期间在线学习继续运行，其 CPU 成本与模型演化属于端到端系统表现；每个 run 会记录初始/结束权重 SHA-256 与训练样本计数，便于识别状态漂移。

测试结束后会恢复原来的权重文件。

## 输出指标

每个 case 保存：

- iperf3 receiver throughput
- TCP retransmits
- interface TX packets / TX PPS / bytes
- system CPU busy
- NetP 用户态进程 CPU
- system-wide cycles / instructions / cache misses
- cycles per TX packet
- instructions per TX packet
- TCP RTT p50 / p99 / max（约 10 Hz 的 `ss -tin` 采样）
- 初始/结束权重 SHA-256、训练样本计数

主要结果：

```
logs/perf_ref_ab_*/compare.json
logs/perf_ref_ab_*/compare.md
logs/perf_ref_ab_*/environment.txt
```

## 解释约束

`perf stat -a -- iperf3 ...` 直接以 iperf3 的生命周期作为 PMU 测量窗口；接口计数、CPU 快照和墙钟时间也围绕同一命令采集。perf 返回非零、counter 为 unavailable/not-counted、或任一必需 counter 缺失时，该 case 会硬失败，不生成看似正常的 comparison。

`perf stat -a` 是整机计数，包含 iperf3、网络栈、中断和后台进程。它适合在同一机器上做严格 A/B，相对变化具有参考价值；它不能直接解释为 eBPF 程序本身的指令数。

TC egress 可能看到 GSO/TSO 聚合包。两组测试必须保持完全相同的 offload 设置。若目标是测“每个线速包”的绝对成本，应额外进行关闭 TSO/GSO/GRO 的独立实验，并记录该配置。

建议至少 4 轮。若 paired delta 的符号频繁反转，说明噪声仍大于优化收益，应延长单轮时长或提高网络负载。

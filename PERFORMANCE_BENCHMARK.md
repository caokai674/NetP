# NetP Git-ref 性能 A/B 测试

用于比较两个 NetP Git revision 的纯性能差异。现有 `scripts/netsim_ab_test.sh` 比较“无 NetP / 有 NetP”的功能效果；本工具比较“旧版 NetP / 新版 NetP”的 CPU、PPS、吞吐和延迟成本。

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

默认行为：

- 当前 `/var/netpredictor/weights.bin` 存在：每个 case 都从同一份快照开始。
- 当前权重文件缺失：每个 case 都从冷启动开始。
- 指定固定权重：

```bash
--weights ./known-good-weights.bin
```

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

主要结果：

```
logs/perf_ref_ab_*/compare.json
logs/perf_ref_ab_*/compare.md
logs/perf_ref_ab_*/environment.txt
```

## 解释约束

`perf stat -a` 是整机计数，包含 iperf3、网络栈、中断和后台进程。它适合在同一机器上做严格 A/B，相对变化具有参考价值；它不能直接解释为 eBPF 程序本身的指令数。

TC egress 可能看到 GSO/TSO 聚合包。两组测试必须保持完全相同的 offload 设置。若目标是测“每个线速包”的绝对成本，应额外进行关闭 TSO/GSO/GRO 的独立实验，并记录该配置。

建议至少 4 轮。若 paired delta 的符号频繁反转，说明噪声仍大于优化收益，应延长单轮时长或提高网络负载。

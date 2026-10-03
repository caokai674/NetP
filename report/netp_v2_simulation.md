# NetP v2 高真合成模拟

`tools/netp_v2_high_fidelity_sim.py` 是没有真实 NIC、kernel BTF 或 PMU 时的用户态验证工具。它按 1 ms tick 重放仓库中的 `demo_predictive`、`burst`、`oscillation` 和 `bandwidth_drop` 场景，维护有限队列、带宽服务率、目标流与背景流、丢包、RTT 和 TCP 简化拥塞窗口。

NetP 路径包含：

- 三线 EMA、超慢线、速度/加速度/震荡特征和 7 维输入；
- 20% 偏差、15% 速度阈值的机械门控；
- 10 ms 推理间隔缓存；
- 7→8→1 TinyNN 的 float 训练和 int16 定点推理；
- 风险平滑、QoS 高优先级队列动作；
- 丢包标签在线训练；
- active slot / generation 交替的双槽模型发布。

执行 5 次重复模拟：

```bash
python3 tools/netp_v2_high_fidelity_sim.py \
  --scenario burst \
  --duration 30 \
  --runs 5 \
  --seed 20261002 \
  --save-dir logs/netp_v2_sim_burst
```

结果目录包含：

- `runs/<config>_<n>/events.csv`：逐 tick 原始事件；
- `runs/<config>_<n>/result.json`：逐 run 原始指标；
- `all_runs.json` / `all_runs.csv`：所有重复 run；
- `summary.json`：各配置 median、min、max。

throughput、drop rate 和 retransmits 是目标 TCP 流的指标；背景流用于填充瓶颈队列。Full NetP 会把目标包标记为 QoS 高优先级，以复刻 DSCP 提权对目标流的相对影响。

模拟结果可用于发现门控、推理触发、训练、发布和控制逻辑问题。`simulated_work_units` 只是相对工作量单位，不能解释为 hardware cycles；模拟不能替代真实 eBPF verifier、NIC、中断、PMU 或 Linux TCP 栈验收。

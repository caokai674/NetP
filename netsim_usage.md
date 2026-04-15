# 网络模拟器使用手册

## 概述

NetPredictor 的网络模拟器采用**因果模式**，不是直接注入固定 `delay/loss` 的效果模拟，而是通过：

- 创建带宽瓶颈
- 让业务流量超过服务率
- 观察队列堆积、RTT 上升、丢包、DSCP 分层效果

核心因果链：

```text
到达率 > 服务率
→ 队列堆积
→ RTT 上升
→ 队列满
→ 丢包
```

当前脚本体系分成三层：

- `scripts/netsim_causal.sh`：底层因果场景执行器
- `scripts/demo/run_demo.sh`：单命令演示入口
- `scripts/netsim_ab_test.sh`：A/B 对照测试入口

---

## 前置要求

### 必需软件

```bash
sudo apt-get install iproute2 iperf3 python3
```

### 推荐软件

```bash
sudo apt-get install tcpdump bpftool
```

### 权限与环境

- 必须使用 `sudo`
- Linux 内核建议 `5.17+`
- 真实网卡演示时，远端主机需已启动：

```bash
iperf3 -s
```

---

## 核心脚本

### 1. `scripts/netsim_causal.sh`

底层因果模拟器，负责：
- 配置 tc/HTB/fq_codel/IFB
- 按场景动态调整有效带宽
- 输出实时状态
- 可选导出每秒队列 CSV

#### 兼容旧语法

```bash
sudo ./scripts/netsim_causal.sh [接口] [激烈程度] [时长] [场景]
```

示例：

```bash
sudo ./scripts/netsim_causal.sh eth0 5 60 markov
```

#### 推荐新语法

```bash
sudo ./scripts/netsim_causal.sh \
  --interface eth0 \
  --scenario demo_predictive \
  --duration 70 \
  --quiet \
  --csv ./logs/netsim_demo.csv \
  --label treatment
```

#### 支持参数

- `--interface IFACE`：指定接口
- `--scenario NAME`：指定场景
- `--duration SEC`：指定时长
- `--intensity N`：马尔可夫强度，仅 `markov` 使用
- `--quiet`：安静模式，适合自动化或后台采样
- `--csv PATH`：导出每秒 queue 指标
- `--label NAME`：写入 CSV 的标签

---

### 2. `scripts/demo/run_demo.sh`

推荐给**答辩、录像、演示**。

它会自动完成：
- 远端 `iperf3` 预检查
- 启动 `netpredictor --silent`
- 热身等待
- 启动因果场景
- 启动自动流量
- 采集 queue / BPF / DSCP / iperf3 指标
- 输出 `summary.txt` / `summary.json`

示例：

```bash
sudo ./scripts/demo/run_demo.sh eth0 \
  --target 192.168.1.10 \
  --profile predictive \
  --warmup 20
```

可选 `profile`：
- `predictive`：突出预警窗口
- `qos`：突出 DSCP 提权与高低优先级差异
- `defense`：突出 clone / block / fuse 等防线行为

---

### 3. `scripts/netsim_ab_test.sh`

推荐给**量化对比、实验记录、复现**。

脚本会分别运行：
- `baseline`：不启动 NetPredictor
- `treatment`：启动 NetPredictor，再跑同样的场景和流量

示例：

```bash
sudo ./scripts/netsim_ab_test.sh eth0 demo_predictive 70 \
  --target 192.168.1.10 \
  --warmup 20 \
  --startup-mode warm
```

常用参数：
- `--target HOST`：远端 `iperf3` 服务端地址
- `--profile PROFILE`：流量 profile；默认按场景推断
- `--warmup SEC`：实验组热身时间
- `--startup-mode warm|cold`：热启动或冷启动
- `--save-dir DIR`：结果目录
- `--capture-dscp auto|on|off`：是否抓取 DSCP 包

---

### 4. `scripts/verify_dscp.sh`

用于独立验证 DSCP 是否真的打到了线上包上。

```bash
sudo ./scripts/verify_dscp.sh eth0 1000
```

---

## 场景说明

### 综合场景

- `markov`：马尔可夫随机综合测试
- `progressive`：渐进式拥塞
- `burst`：突发冲击
- `oscillation`：周期波动
- `bandwidth_drop`：带宽下降
- `incast`：微突发

### 演示场景

- `demo_predictive`：突出“丢包前已经进入高风险”
- `demo_qos`：突出高低优先级队列差异
- `demo_defense`：突出 clone 触发和三层防线拦截

---

## 推荐用法

### 1. 日常综合验证

```bash
sudo ./scripts/netsim_causal.sh eth0 5 60 markov
```

适合：
- 综合回归
- 随机场景压力测试
- 检查系统是否整体工作正常

### 2. 预警能力展示

```bash
sudo ./scripts/demo/run_demo.sh eth0 \
  --target 192.168.1.10 \
  --profile predictive
```

适合：
- 答辩
- 录像
- 展示高风险/QoS 在严重丢包前已出现

### 3. QoS 提权展示

```bash
sudo ./scripts/demo/run_demo.sh eth0 \
  --target 192.168.1.10 \
  --profile qos
```

适合：
- 展示 DSCP 高低优先级差异
- 配合 `verify_dscp.sh` 做证据链

### 4. 三层防线展示

```bash
sudo ./scripts/demo/run_demo.sh eth0 \
  --target 192.168.1.10 \
  --profile defense
```

适合：
- 展示 clone / block / fuse
- 极端场景下的安全约束演示

### 5. A/B 对照实验

```bash
sudo ./scripts/netsim_ab_test.sh eth0 demo_predictive 70 \
  --target 192.168.1.10 \
  --warmup 20 \
  --startup-mode warm
```

适合：
- 出对照结果
- 保存工件
- 做多轮重复测试

---

## 输出与结果文件

### `netsim_causal.sh`

启用 `--csv` 后，会额外生成每秒 queue 数据：
- `timestamp`
- `scenario`
- `phase_desc`
- `load_percent`
- `effective_bw_kbit`
- `backlog_bytes`
- `backlog_pkts`
- `drops`
- `overlimits`
- `high_pkts/high_drops`
- `low_pkts/low_drops`

### `run_demo.sh` / `netsim_ab_test.sh`

会生成：
- `metrics.csv`：每秒采样的 queue + BPF 指标
- `netsim.csv`：场景阶段与队列统计
- `traffic/*.json`：iperf3 原始结果
- `summary.txt` / `summary.json`：单轮摘要
- `compare.txt` / `compare.json`：A/B 对比摘要（仅 A/B）

### 典型摘要指标

- queue 层：`drops`、`overlimits`、`backlog peak`
- BPF 层：`predicted`、`high_risk`、`qos_applied`、`real_loss`
- 动作层：`clone_sent`、`clone_blocked`
- 效率层：`gating_fast_ratio`
- 业务层：`rtt_avg_ms`、`throughput_avg_mbps`
- DSCP 证据：抓包到的 `EF/CS7` 包数

---

## 完整流程示例

### 示例 1：手动启动 + 底层模拟

```bash
# 终端 1
sudo ./netpredictor eth0

# 终端 2
sudo ./scripts/netsim_causal.sh eth0 5 60 markov
```

### 示例 2：单命令演示

```bash
sudo ./scripts/demo/run_demo.sh eth0 \
  --target 192.168.1.10 \
  --profile predictive \
  --warmup 20 \
  --save-dir ./logs/demo_predictive_run1
```

### 示例 3：A/B 对照

```bash
sudo ./scripts/netsim_ab_test.sh eth0 demo_predictive 70 \
  --target 192.168.1.10 \
  --warmup 20 \
  --startup-mode warm \
  --save-dir ./logs/ab_predictive_run1
```

---

## 故障排查

### 1. `请使用 sudo 运行此脚本`
- 原因：权限不足
- 解决：使用 `sudo`

### 2. `未知场景`
- 原因：场景名拼写错误
- 解决：运行：

```bash
sudo ./scripts/netsim_causal.sh --help
```

### 3. 没有流量、没有拥塞
- 原因：`netsim_causal.sh` 只负责限速，不自动造流量
- 解决：
  - 使用 `run_demo.sh`
  - 或者自己启动 `iperf3` / 真实业务流量

### 4. `iperf3 预检查失败`
- 原因：远端 `iperf3 -s` 未启动，或目标不可达
- 解决：
  - 确认远端服务端已启动
  - 确认目标地址正确
  - 确认防火墙和路由可达

### 5. 指定接口与目标路由不一致
- 原因：目标流量实际走了别的网卡
- 解决：
  - 更换目标地址
  - 或改用正确接口重新运行

### 6. 没有 BPF 指标或没有 DSCP 抓包
- 原因：缺少 `bpftool` 或 `tcpdump`
- 解决：安装工具；脚本会自动降级，但摘要会缺少对应证据

---

## 调试命令

```bash
# 查看 qdisc
sudo tc qdisc show dev eth0
sudo tc -s qdisc show dev eth0

# 查看 filter
sudo tc filter show dev eth0 egress

# 查看 BPF 程序与 map
sudo bpftool prog list
sudo bpftool map list

# 查看内核日志
sudo dmesg | tail -n 50
```

---

## 帮助信息

```bash
sudo ./scripts/netsim_causal.sh --help
sudo ./scripts/demo/run_demo.sh --help
sudo ./scripts/netsim_ab_test.sh --help
sudo ./scripts/verify_dscp.sh --help
```

---

## 相关文档

- `use.md`：主程序使用手册
- `AGENTS.md`：项目概述和架构说明
- `README.md`：流程图和整体逻辑

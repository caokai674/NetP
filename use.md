# NetPredictor 使用手册

## 基本语法

```bash
sudo ./netpredictor [网卡名] [选项]
```

默认网卡为 `eth0`。

## 命令行参数

### 输出模式

| 选项 | 说明 |
|------|------|
| `-s`, `--silent` | 静默模式，仅输出启动/退出信息 |
| `-m`, `--minimal` | 单行状态模式，适合远程终端 |
| 无参数 | 标准仪表盘模式 |
| `-d`, `--detailed` | 详细模式，显示更多性能指标 |
| `--debug` | 调试模式，附带混淆矩阵和调试信息 |
| `--experiment` | 实验模式，便于采集趋势和 CSV 数据 |
| `-h`, `--help` | 显示帮助信息 |

## 基础示例

```bash
# 标准模式
sudo ./netpredictor eth0

# 调试模式
sudo ./netpredictor eth0 --debug

# 静默模式（适合脚本编排）
sudo ./netpredictor eth0 --silent

# 实验模式（适合采集日志）
sudo ./netpredictor eth0 --experiment

# 单行模式
sudo ./netpredictor eth0 --minimal
```

## 推荐测试流程

### 1. 编译

```bash
make cleanall && make
```

### 2. 启动 NetPredictor

```bash
# 观察仪表盘
sudo ./netpredictor eth0

# 或后台静默运行（推荐给自动化脚本）
sudo ./netpredictor eth0 --silent > /tmp/netpredictor.log 2>&1 &
```

### 3. 运行网络测试

#### 3.1 综合场景测试

```bash
# Markov 随机场景
sudo ./scripts/netsim_causal.sh eth0 5 60 markov

# 长参数写法
sudo ./scripts/netsim_causal.sh \
  --interface eth0 \
  --scenario markov \
  --intensity 5 \
  --duration 60
```

#### 3.2 演示脚本（推荐答辩/录像）

要求远端已启动 `iperf3 -s`。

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

#### 3.3 A/B 对照测试

```bash
sudo ./scripts/netsim_ab_test.sh eth0 demo_predictive 70 \
  --target 192.168.1.10 \
  --warmup 20 \
  --startup-mode warm
```

#### 3.4 DSCP 验证

```bash
sudo ./scripts/verify_dscp.sh eth0 1000
```

### 4. 停止程序

```bash
sudo pkill netpredictor
```

## 网络模拟脚本

### `scripts/netsim_causal.sh`

兼容旧调用：

```bash
sudo ./scripts/netsim_causal.sh [接口] [激烈程度] [时长] [场景]
```

也支持长参数：

```bash
sudo ./scripts/netsim_causal.sh \
  --interface eth0 \
  --scenario demo_predictive \
  --duration 70 \
  --quiet \
  --csv /tmp/netsim.csv \
  --label treatment
```

#### 支持场景

- `markov`：马尔可夫随机综合测试
- `progressive`：渐进式拥塞
- `burst`：突发冲击
- `oscillation`：周期波动
- `bandwidth_drop`：带宽下降
- `incast`：微突发
- `demo_predictive`：演示预警窗口
- `demo_qos`：演示 QoS 提权
- `demo_defense`：演示三层防线

#### 常用参数

- `--interface IFACE`：指定接口
- `--scenario NAME`：指定场景
- `--duration SEC`：指定时长
- `--intensity N`：马尔可夫强度
- `--quiet`：安静模式，适合自动化脚本
- `--csv PATH`：每秒导出队列统计
- `--label NAME`：写入 CSV 的标签

### `scripts/demo/run_demo.sh`

单命令演示入口，会自动完成：
- `iperf3` 目标预检查
- 启动 `netpredictor --silent`
- 热身等待
- 启动因果场景
- 启动自动流量
- 采集 queue / BPF / DSCP / iperf3 摘要
- 在保存目录生成 `summary.txt`、`summary.json`、`metrics.csv`

示例：

```bash
sudo ./scripts/demo/run_demo.sh eth0 \
  --target 192.168.1.10 \
  --profile qos \
  --warmup 20 \
  --save-dir ./logs/demo_qos_run1
```

### `scripts/netsim_ab_test.sh`

A/B 脚本会分别执行：
- `baseline`：不启动 NetPredictor
- `treatment`：启动 NetPredictor，再运行同样的场景和流量

输出目录内会生成：
- `baseline/summary.txt`
- `treatment/summary.txt`
- `compare.txt`
- `compare.json`

可选参数：
- `--target HOST`：远端 `iperf3` 服务端地址
- `--profile PROFILE`：流量 profile，默认按场景推断
- `--warmup SEC`：实验组热身时间
- `--startup-mode warm|cold`：热启动或冷启动
- `--save-dir DIR`：结果目录
- `--capture-dscp auto|on|off`：是否抓取 DSCP 包

## 程序行为说明

### 权重管理

- 权重文件路径：`/var/netpredictor/weights.bin`
- 如果启动时存在权重文件：直接加载并跳过热身
- 如果不存在：使用 Xavier 初始化并进入热身期
- A/B 脚本在 `cold` 模式下会临时移走权重文件，跑完后恢复

### 热身模式

- 目标样本数：`1000`
- 热身期间仍会学习，但系统尚未达到稳定状态
- 自动化脚本默认通过 `--warmup 20` 预留稳定时间

### 实验与日志

主程序会在仓库根目录下生成 `./logs/netpredictor_*.csv`，包含：
- 包计数、流计数
- `predicted` / `high_risk` / `qos_applied`
- `real_loss` / `clones_sent` / `clones_blocked`
- 平均 RTT / 平均吞吐
- 门控 fast/slow 指标
- 调试模式下的 TP / FP / TN / FN

演示/A/B 脚本会额外生成：
- `metrics.csv`：每秒采样的 queue + BPF 指标
- `netsim.csv`：场景阶段和队列统计
- `traffic/*.json`：iperf3 原始结果
- `summary.txt` / `compare.txt`：摘要报告

## 系统要求

### 必需条件

- Linux 5.17+
- 需要 `sudo`
- 需要 `tc` / HTB / fq_codel
- 需要 `iperf3`

### 推荐工具

- `bpftool`：导出 BPF 统计
- `tcpdump`：抓取 DSCP 标记包
- `python3`：生成摘要报告

### 快速检查

```bash
uname -r
ip link show
which iperf3
which tc
which python3
which bpftool
which tcpdump
```

## 故障排查

### 常见问题

**1. `Permission denied` / `请使用 sudo 运行此脚本`**
- 原因：权限不足
- 解决：使用 `sudo`

**2. `Cannot find device`**
- 原因：接口名错误
- 解决：使用 `ip link show` 查看接口名

**3. `iperf3 预检查失败`**
- 原因：远端服务端未启动，或路由不通
- 解决：确认远端执行了 `iperf3 -s`，并检查目标地址和路由

**4. 指定接口与目标路由不一致**
- 原因：目标 IP 实际走了其他网卡
- 解决：更换目标地址，或改用正确接口重新运行

**5. 无 BPF 指标或无 DSCP 抓包**
- 原因：缺少 `bpftool` 或 `tcpdump`
- 解决：安装工具；脚本也会在缺失时自动降级

### 调试命令

```bash
# 查看 tc 队列
sudo tc qdisc show dev eth0
sudo tc -s qdisc show dev eth0

# 查看过滤器
sudo tc filter show dev eth0 egress

# 查看 BPF 程序与 Map
sudo bpftool prog list
sudo bpftool map list

# 查看最近内核日志
sudo dmesg | tail -n 50
```

## 推荐场景

### 日常综合验证

```bash
sudo ./scripts/netsim_causal.sh eth0 5 60 markov
```

### 预警能力展示

```bash
sudo ./scripts/demo/run_demo.sh eth0 \
  --target 192.168.1.10 \
  --profile predictive
```

### QoS 提权展示

```bash
sudo ./scripts/demo/run_demo.sh eth0 \
  --target 192.168.1.10 \
  --profile qos
```

### 三层防线展示

```bash
sudo ./scripts/demo/run_demo.sh eth0 \
  --target 192.168.1.10 \
  --profile defense
```

### 对照实验

```bash
sudo ./scripts/netsim_ab_test.sh eth0 demo_predictive 70 \
  --target 192.168.1.10 \
  --warmup 20 \
  --startup-mode warm
```

## 相关文档

- `CLAUDE.md`：项目概述和架构说明
- `README.md`：完整逻辑流程图
- `DSCP_UPGRADE.md`：DSCP 优先级队列说明
- `netsim_usage.md`：网络模拟器使用说明
- `src/cpp/main.cpp`：用户态主程序源码
- `src/bpf/core.bpf.c`：内核态 eBPF 程序源码

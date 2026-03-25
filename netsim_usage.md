# 网络模拟器使用手册

## 概述

NetPredictor 网络模拟器采用**因果模式**（Causal Mode），与传统的效果模拟不同：

**传统模式（效果模拟）**
```bash
tc netem delay 100ms loss 5%
```
- 直接注入延迟和丢包
- 延迟和丢包是"脚本指定"的

**因果模式（本模拟器）**
```bash
tc htb rate 2mbit + 产生超额流量
```
- 创建带宽瓶颈 + 产生超额流量
- 队列堆积 → RTT上升 → 队列满 → 丢包
- 延迟和丢包是"自然产生"的

## 核心脚本

### netsim_causal.sh - 因果网络模拟器

主要的网络模拟脚本，通过控制带宽限制和流量负载来模拟真实的网络拥塞场景。

## 基本语法

```bash
sudo ./scripts/netsim_causal.sh [接口] [激烈程度] [时长] [场景]
```

### 参数说明

| 参数 | 说明 | 默认值 | 示例 |
|------|------|--------|------|
| 接口 | 网络接口名称 | `lo` | `eth0`, `wlp6s0`, `ens33` |
| 激烈程度 | 马尔可夫强度 (1-10) | `5` | `7` (更激烈), `3` (较温和) |
| 时长 | 测试持续时间（秒） | `6000` | `60`, `120`, `300` |
| 场景 | 测试场景类型 | `markov` | 见下方场景列表 |

## 测试场景

### 1. markov - 马尔可夫随机场景（推荐）

状态机驱动的随机因果模拟，最接近真实网络环境。

**特点**：
- 使用马尔可夫链在多个网络状态间随机转换
- 状态包括：空闲、轻载、中载、重载、拥塞、恢复
- 激烈程度参数控制状态转换频率和拥塞强度

**使用示例**：
```bash
# 中等强度（推荐用于日常测试）
sudo ./scripts/netsim_causal.sh eth0 5 60 markov

# 高强度（压力测试）
sudo ./scripts/netsim_causal.sh eth0 8 120 markov

# 低强度（温和测试）
sudo ./scripts/netsim_causal.sh eth0 3 60 markov
```

### 2. progressive - 渐进式拥塞

逐步增加网络负载，有明显的预警窗口。

**特点**：
- 负载从低到高逐步增加
- 适合测试预测系统的提前预警能力
- 有明显的拥塞前兆期

**使用示例**：
```bash
sudo ./scripts/netsim_causal.sh eth0 5 60 progressive
```

### 3. burst - 突发冲击

快速的负载突增，测试快速响应能力。

**特点**：
- 突然的流量冲击
- 测试系统对突发事件的反应速度
- 适合验证快速路径和应急机制

**使用示例**：
```bash
sudo ./scripts/netsim_causal.sh eth0 5 60 burst
```

### 4. oscillation - 周期性波动

负载周期性变化，产生锯齿形 RTT。

**特点**：
- 负载在高低之间周期性切换
- 测试系统对周期性变化的适应能力
- 验证门控机制的稳定性

**使用示例**：
```bash
sudo ./scripts/netsim_causal.sh eth0 5 60 oscillation
```

### 5. bandwidth_drop - 带宽下降

模拟路由切换或链路质量下降。

**特点**：
- 可用带宽突然下降
- 模拟 WiFi 信号减弱、4G/5G 切换等场景
- 测试系统对带宽变化的适应能力

**使用示例**：
```bash
sudo ./scripts/netsim_causal.sh eth0 5 60 bandwidth_drop
```

### 6. incast - 微突发

模拟数据中心场景的微突发流量。

**特点**：
- 短时间内的高频小突发
- 模拟多对一通信模式
- 适合测试细粒度的拥塞控制

**使用示例**：
```bash
sudo ./scripts/netsim_causal.sh eth0 5 60 incast
```

## 完整使用流程

### 步骤 1：编译 NetPredictor

```bash
cd /opt/net
make cleanall && make
```

### 步骤 2：启动 NetPredictor

```bash
# 方式 1：前台运行（推荐用于观察）
sudo ./netpredictor eth0

# 方式 2：后台运行（推荐用于长时间测试）
sudo ./netpredictor eth0 --experiment > results.log &

# 方式 3：调试模式（查看详细信息）
sudo ./netpredictor eth0 --debug
```

### 步骤 3：在另一个终端启动网络模拟器

```bash
# 打开新终端
# 运行 60 秒的马尔可夫随机场景测试
sudo ./scripts/netsim_causal.sh eth0 5 60 markov
```

### 步骤 4：观察结果

网络模拟器会实时显示：
- 当前网络状态
- 队列统计（积压、丢包）
- 带宽利用率
- DSCP 优先级队列统计
- 因果链分析

### 步骤 5：停止测试

```bash
# 网络模拟器会在指定时长后自动停止
# 或按 Ctrl+C 提前停止

# 停止 NetPredictor（如果在后台运行）
sudo pkill netpredictor
```

## 高级用法

### 本地回环测试

使用 `lo` 接口进行本地测试（需要先启动 iperf3 服务端）：

```bash
# 终端 1：启动 iperf3 服务端
iperf3 -s

# 终端 2：启动 NetPredictor
sudo ./netpredictor lo

# 终端 3：运行网络模拟器
sudo ./scripts/netsim_causal.sh lo 5 60 markov
```

### 远程测试

测试真实网络接口（需要远端运行 iperf3 服务端）：

```bash
# 在远程服务器上启动 iperf3 服务端
# 远程服务器: iperf3 -s

# 本地运行（指定目标 IP）
TRAFFIC_TARGET=192.168.1.100 sudo ./scripts/netsim_causal.sh eth0 5 60 markov
```

### 自定义激烈程度

激烈程度参数（1-10）控制马尔可夫场景的行为：

```bash
# 温和测试（适合初步验证）
sudo ./scripts/netsim_causal.sh eth0 3 60 markov

# 中等强度（推荐用于常规测试）
sudo ./scripts/netsim_causal.sh eth0 5 60 markov

# 高强度（压力测试）
sudo ./scripts/netsim_causal.sh eth0 7 60 markov

# 极限强度（极端场景）
sudo ./scripts/netsim_causal.sh eth0 10 60 markov
```

### 长时间稳定性测试

```bash
# 运行 1 小时测试
sudo ./scripts/netsim_causal.sh eth0 5 3600 markov

# 运行 6000 秒（约 1.67 小时）
sudo ./scripts/netsim_causal.sh eth0 5 6000 markov
```

## 输出信息解读

### 实时状态显示

```
╔══════════════════════════════════════════════════════════════════════╗
║                    NetPredictor 因果网络模拟器                        ║
╠══════════════════════════════════════════════════════════════════════╣
║ 场景: markov (马尔可夫随机)          激烈程度: 5/10                   ║
║ 当前状态: CONGESTED (拥塞)           状态进度: ████████░░ 80%         ║
║ 负载: 150%                          瓶颈带宽: 2000 kbit/s            ║
╠══════════════════════════════════════════════════════════════════════╣
║                         队列统计 (上行)                               ║
╠══════════════════════════════════════════════════════════════════════╣
║ 积压: 15234 字节 (12 包)            丢包: 45 包                       ║
║ 超限: 123 次                        队列延迟: ~61 ms                  ║
║ 发送速率: 3000 kbps                 利用率: 150%                      ║
╠══════════════════════════════════════════════════════════════════════╣
║                    DSCP 优先级队列统计                                ║
╠══════════════════════════════════════════════════════════════════════╣
║ 高优先级 (EF/CS7):     1234 包  丢弃:      5                          ║
║ 低优先级 (BE):         5678 包  丢弃:     40                          ║
║ QoS 生效率:         18%                                              ║
╚══════════════════════════════════════════════════════════════════════╝

因果链: 到达率(3000kbps) > 服务率(2000kbps)
        → 队列堆积 → RTT上升 → 丢包!
```

### 关键指标说明

| 指标 | 说明 | 正常范围 |
|------|------|----------|
| 负载 | 流量到达率 / 带宽限制 | < 100% 正常，> 100% 拥塞 |
| 积压 | 队列中等待的数据量 | 越小越好 |
| 丢包 | 队列满导致的丢包数 | 0 为最佳 |
| 队列延迟 | 数据在队列中的等待时间 | < 10ms 正常 |
| QoS 生效率 | 高优先级流量占比 | > 0% 说明 NetPredictor 在工作 |

### 因果链分析

模拟器会实时显示因果链，帮助理解拥塞产生的过程：

```
因果链: 到达率(3000kbps) > 服务率(2000kbps)
        → 队列堆积 → RTT上升 → 丢包!
```

**解读**：
- 到达率 > 服务率：流量超过带宽限制
- 队列堆积：数据包在队列中积压
- RTT上升：排队延迟增加
- 丢包：队列满后新数据包被丢弃

## 其他测试脚本

### netsim_ab_test.sh - A/B 对照测试

对比启用和未启用 NetPredictor 的效果。

```bash
sudo ./scripts/netsim_ab_test.sh eth0 progressive 60
```

### verify_dscp.sh - DSCP 验证测试

验证 DSCP 优先级队列是否正常工作。

```bash
sudo ./scripts/verify_dscp.sh eth0 1000
```

## 前置要求

### 必需软件

```bash
# 安装 iperf3（流量生成工具）
sudo apt-get install iperf3

# 安装 tc（流量控制工具，通常已预装）
sudo apt-get install iproute2
```

### 权限要求

- 必须使用 `sudo` 运行
- 需要 root 权限来配置 TC 队列规则

### 系统要求

- Linux 内核 5.17+
- 支持 TC (Traffic Control)
- 支持 HTB (Hierarchical Token Bucket) 队列规则

## 故障排查

### 常见问题

**1. "请使用 sudo 运行此脚本"**
- 原因：缺少 root 权限
- 解决：使用 `sudo` 运行脚本

**2. "未知场景: xxx"**
- 原因：场景名称拼写错误
- 解决：使用 `--help` 查看可用场景列表

**3. 没有流量/没有拥塞**
- 原因：脚本只控制带宽限制，不产生流量
- 解决：需要自行产生网络活动（浏览网页、下载文件等）

**4. "Cannot find device"**
- 原因：网络接口名称错误
- 解决：使用 `ip link show` 查看可用接口

### 调试技巧

```bash
# 查看 TC 队列配置
sudo tc qdisc show dev eth0

# 查看 TC 过滤器
sudo tc filter show dev eth0

# 查看实时流量统计
sudo tc -s qdisc show dev eth0

# 手动清理 TC 配置（如果脚本异常退出）
sudo tc qdisc del dev eth0 root 2>/dev/null
sudo tc qdisc del dev eth0 ingress 2>/dev/null
```

## 最佳实践

### 测试建议

1. **从温和场景开始**：先用低激烈程度（3-5）测试，确保系统正常工作
2. **逐步增加强度**：验证系统在不同负载下的表现
3. **使用 markov 场景**：最接近真实网络环境，推荐用于综合测试
4. **记录实验数据**：使用 `--experiment` 模式记录详细日志
5. **多次重复测试**：确保结果的可重复性

### 性能验证

```bash
# 完整的性能验证流程
# 1. 启动 NetPredictor（实验模式）
sudo ./netpredictor eth0 --experiment > test_results.log &

# 2. 等待热身完成（约 30 秒）
sleep 30

# 3. 运行 2 分钟的马尔可夫测试
sudo ./scripts/netsim_causal.sh eth0 5 120 markov

# 4. 停止 NetPredictor
sudo pkill netpredictor

# 5. 分析结果
cat test_results.log | grep "丢包率"
```

### 论文实验建议

如果用于科研论文或创新大赛：

1. **使用固定参数**：确保实验可重复
2. **记录完整日志**：保存所有输出用于后续分析
3. **多次重复**：每个场景至少测试 3-5 次
4. **对照实验**：使用 `netsim_ab_test.sh` 进行 A/B 对比
5. **记录环境信息**：内核版本、网卡型号、系统配置等

## 技术原理

### 因果模拟原理

传统网络模拟器直接注入延迟和丢包，但这不符合真实网络的因果关系。本模拟器通过控制带宽瓶颈，让拥塞自然产生：

```
带宽限制 (μ) + 流量负载 (λ)
    ↓
λ > μ 时队列开始积压
    ↓
队列深度增加 → RTT 上升
    ↓
队列满 → 丢包
```

### 马尔可夫状态机

马尔可夫场景使用状态机模拟真实网络的状态转换：

```
空闲 ⇄ 轻载 ⇄ 中载 ⇄ 重载 ⇄ 拥塞
                ↓
              恢复
```

每个状态有不同的：
- 负载强度
- 带宽限制
- 持续时间
- 转换概率

### DSCP 优先级队列

模拟器支持 DSCP 感知的优先级队列：

- **高优先级**：EF (Expedited Forwarding), CS7
- **低优先级**：BE (Best Effort)

NetPredictor 可以通过设置 DSCP 标记来提升关键数据包的优先级，减少丢包。

## 相关文档

- `use.md` - NetPredictor 主程序使用手册
- `CLAUDE.md` - 项目概述和架构说明
- `DSCP_UPGRADE.md` - DSCP 优先级队列详细说明
- `README.md` - 完整逻辑流程图

## 帮助信息

查看脚本内置帮助：

```bash
sudo ./scripts/netsim_causal.sh --help
```

## 总结

网络模拟器是 NetPredictor 系统的重要测试工具，通过因果模式真实地模拟网络拥塞场景。推荐使用 `markov` 场景进行综合测试，它能够模拟真实网络环境中的各种状态转换和负载变化。

**快速开始命令**：
```bash
# 编译
make

# 启动 NetPredictor
sudo ./netpredictor eth0 &

# 运行测试
sudo ./scripts/netsim_causal.sh eth0 5 60 markov
```

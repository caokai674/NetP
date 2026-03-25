# NetPredictor 使用手册

## 基本语法

```bash
sudo ./netpredictor [网卡名] [选项]
```

## 命令行参数

### 网卡名称
- 默认：`eth0`
- 可指定任意网络接口名称（如 `ens33`、`wlan0` 等）

### 输出模式选项

| 选项 | 说明 |
|------|------|
| `-s, --silent` | 静默模式（仅显示启动/关闭信息） |
| `-m, --minimal` | 最小模式（单行状态显示） |
| 无选项（默认） | 标准模式（优化的仪表盘） |
| `-d, --detailed` | 详细模式（标准 + 性能指标） |
| `--debug` | 调试模式（详细 + 混淆矩阵） |
| `--experiment` | 实验模式（核心指标 + 趋势） |
| `-h, --help` | 显示帮助信息 |

## 使用示例

### 基础运行

```bash
# 使用默认网卡 eth0，标准模式
sudo ./netpredictor eth0

# 指定其他网卡
sudo ./netpredictor ens33

# 显示帮助信息
sudo ./netpredictor --help
```

### 不同输出模式

```bash
# 调试模式（显示混淆矩阵和详细信息）
sudo ./netpredictor eth0 --debug

# 静默模式（适合后台运行）
sudo ./netpredictor eth0 --silent

# 实验模式（用于数据采集和论文实验）
sudo ./netpredictor eth0 --experiment

# 最小模式（单行状态，节省屏幕空间）
sudo ./netpredictor eth0 -m

# 详细模式（包含性能指标）
sudo ./netpredictor eth0 --detailed
```

## 完整测试流程

### 1. 编译程序

```bash
# 清理并重新编译
make cleanall && make

# 或仅编译
make
```

### 2. 启动 NetPredictor

```bash
# 前台运行（标准模式）
sudo ./netpredictor eth0

# 后台运行（静默模式）
sudo ./netpredictor eth0 --silent &
```

### 3. 网络模拟测试

```bash
# 基础拥塞测试（60秒）
sudo ./scripts/netsim_causal.sh eth0 60 congestion

# Markov 链随机场景测试
sudo ./scripts/netsim_causal.sh eth0 60 markov

# A/B 对照测试
sudo ./scripts/netsim_ab_test.sh eth0 progressive 60

# DSCP 优先级验证测试
sudo ./scripts/verify_dscp.sh eth0 1000
```

### 4. 停止程序

```bash
# 前台运行时按 Ctrl+C 优雅退出
# 后台运行时使用 kill
sudo pkill netpredictor
```

## 程序特性

### 自动权重管理

- **权重文件路径**：`/tmp/netpredictor_weights.bin`
- **启动行为**：
  - 如果找到权重文件：加载权重，跳过热身模式
  - 如果没有权重文件：使用 Xavier 初始化，进入热身模式
- **自动保存**：程序运行过程中会定期保存权重

### 热身模式

- **目标**：收集 100 个训练样本
- **状态**：热身期间系统仅学习，不执行主动干预
- **完成后**：自动切换到正常工作模式

### 实时监控

不同输出模式提供不同级别的监控信息：

**标准模式**
- 类似 htop 的实时仪表盘
- 显示丢包率、预测准确率、门控效率
- 显示三层防线状态

**详细模式**
- 标准模式的所有信息
- 额外显示性能指标（推理延迟、内存占用等）

**调试模式**
- 详细模式的所有信息
- 混淆矩阵（TP/FP/TN/FN）
- 神经网络权重统计
- 门控能量计数器状态

**实验模式**
- 核心指标的时间序列
- 适合数据采集和论文实验
- 输出格式便于后处理

### 优雅退出

- 按 `Ctrl+C` 触发优雅退出
- 退出时显示统计信息：
  - 总训练样本数
  - 运行时长
  - 最终权重保存状态

## 系统要求

### 必需条件

- **操作系统**：Linux（推荐 Debian 12 或 Ubuntu 22.04+）
- **内核版本**：5.17 或更高（需要 eBPF 支持）
- **权限**：必须使用 `sudo` 运行
- **依赖库**：
  - libbpf
  - libelf
  - zlib

### 验证环境

```bash
# 检查内核版本
uname -r

# 检查 eBPF 支持
ls /sys/fs/bpf/

# 检查 TC 支持
tc qdisc show

# 检查依赖库
ldconfig -p | grep -E 'libbpf|libelf'
```

## 故障排查

### 常见问题

**1. "Failed to open BPF object file"**
- 原因：eBPF 对象文件不存在
- 解决：运行 `make` 重新编译

**2. "Failed to load BPF object"**
- 原因：内核版本过低或缺少 eBPF 支持
- 解决：升级内核到 5.17+

**3. "Permission denied"**
- 原因：未使用 sudo 运行
- 解决：使用 `sudo ./netpredictor eth0`

**4. "Cannot find device"**
- 原因：网卡名称错误
- 解决：使用 `ip link show` 查看可用网卡

**5. 程序无输出**
- 原因：可能使用了 `--silent` 模式
- 解决：移除 `--silent` 参数或查看日志

### 调试技巧

```bash
# 使用调试模式查看详细信息
sudo ./netpredictor eth0 --debug

# 查看 eBPF 程序是否加载
sudo bpftool prog list

# 查看 BPF Map 状态
sudo bpftool map list

# 查看 TC 过滤器
sudo tc filter show dev eth0 egress

# 查看系统日志
sudo dmesg | tail -n 50
```

## 性能调优

### 推荐配置

**生产环境**
```bash
# 标准模式，平衡性能和可观测性
sudo ./netpredictor eth0
```

**高性能场景**
```bash
# 最小模式，减少输出开销
sudo ./netpredictor eth0 --minimal
```

**实验研究**
```bash
# 实验模式，便于数据采集
sudo ./netpredictor eth0 --experiment > experiment.log
```

### 资源占用

- **CPU**：< 1% （大部分时间处于空闲状态）
- **内存**：< 10 MB （用户态）
- **内核内存**：< 1 KB （eBPF 程序和 Map）
- **网络延迟影响**：< 1 μs （快速路径）

## 高级用法

### 多网卡部署

```bash
# 为每个网卡启动独立实例
sudo ./netpredictor eth0 --silent &
sudo ./netpredictor eth1 --silent &
```

### 与监控系统集成

```bash
# 实验模式输出可直接导入监控系统
sudo ./netpredictor eth0 --experiment | tee /var/log/netpredictor.log
```

### 自动化测试脚本

```bash
#!/bin/bash
# 自动化测试示例

# 启动 NetPredictor
sudo ./netpredictor eth0 --experiment > results.log &
PID=$!

# 等待热身完成
sleep 30

# 运行测试场景
sudo ./scripts/netsim_causal.sh eth0 120 congestion

# 停止程序
sudo kill -INT $PID
wait $PID

# 分析结果
python3 tools/analyze_results.py results.log
```

## 相关文档

- `CLAUDE.md` - 项目概述和架构说明
- `README.md` - 完整逻辑流程图
- `DSCP_UPGRADE.md` - DSCP 优先级队列详细说明
- `src/cpp/main.cpp` - 用户态程序源码
- `src/bpf/core.bpf.c` - 内核态 eBPF 程序源码

## 技术支持

如遇到问题，请提供以下信息：
1. 内核版本（`uname -r`）
2. 运行命令和参数
3. 完整错误信息
4. 系统日志（`dmesg`）

# NetPredictor V-Max+ 采样学习模块问题分析

> 分析日期: 2025-12-25
> 分析范围: 采样学习算法全链路

---

## 问题一：内核态速率限制存在多核竞争条件

### 问题位置
`src/bpf/core.bpf.c:1225-1240`

### 问题描述
速率限制计数器重置逻辑在多核环境下存在 TOCTOU (Time-Of-Check-To-Time-Of-Use) 竞争窗口：

```c
// 多个 CPU 可能同时进入这个分支
if (now - r_ctx->report_reset_ts > REPORT_RATE_RESET_NS) {
    r_ctx->report_count = 0;        // CPU0 和 CPU1 可能同时执行
    r_ctx->report_reset_ts = now;   // 时间戳被多次更新
}
```

### 影响分析
| 维度 | 评估 |
|------|------|
| **严重程度** | 低 |
| **发生概率** | < 0.1% (基于代码注释估算) |
| **后果** | 单周期内多上报几条样本，RingBuffer 压力略增 |

### 代码作者的设计意图
注释明确说明这是**有意为之的性能优先设计**：
> "自旋锁会显著降低高 PPS 场景下的吞吐量"
> "这只是采样器，短暂超限的后果仅仅是多几条日志"
> "统计意义上，误差 < 0.1%，完全可以接受"

### 建议
- **当前状态**：可接受，不需要立即修复
- **可选优化**：如果未来需要严格限流，可使用 Per-CPU 计数器 + 周期汇总

---

## 问题二：能量计数器参数硬编码，缺乏自适应调整

### 问题位置
`src/cpp/main.cpp:179-181`

### 问题描述
门控误判检测的能量计数器参数为编译期常量：

```cpp
constexpr int MISS_THRESHOLD = 5;                      // 触发训练的能量阈值
constexpr int ENERGY_MAX = 10;                         // 能量上限
constexpr uint64_t DECAY_INTERVAL_NS = 1'000'000'000;  // 1秒衰减一次
```

### 影响分析
| 场景 | 问题 |
|------|------|
| **高丢包率网络** (如无线网络) | `MISS_THRESHOLD=5` 可能过高，导致真实盲区被误判为噪声 |
| **极稳定网络** (如数据中心) | `MISS_THRESHOLD=5` 可能过低，随机 AQM 丢包污染模型 |
| **突发性拥塞** | `DECAY_INTERVAL=1s` 可能太慢，无法及时响应 |

### 根因分析
这些参数缺乏与网络实际丢包率的反馈闭环。算法假设"连续 5 次误判 = 系统性盲区"，但未考虑：
1. 网络基线丢包率的差异
2. 丢包事件的时间分布特征
3. 门控规则本身的误判率统计

### 建议改进方案

**方案 A：动态阈值调整 (推荐)**
```cpp
// 根据历史误判率动态调整阈值
class AdaptiveEnergyThreshold {
    float miss_rate_ema = 0.0f;  // 误判率 EMA
    int compute_threshold() {
        // 高误判率 → 降低阈值，更快触发学习
        // 低误判率 → 提高阈值，过滤更多噪声
        return (int)(5.0f + (1.0f - miss_rate_ema) * 5.0f);
    }
};
```

**方案 B：配置文件外置**
将参数移至运行时配置，允许用户根据网络环境调整。

---

## 问题三：ReplayBuffer 容量固定，高丢包场景可能不足

### 问题位置
`src/cpp/main.cpp:491-492`

### 问题描述
经验回放缓冲区容量为编译期常量：

```cpp
static constexpr size_t CAPACITY = 256;   // 主缓冲区
static constexpr size_t POS_SLOTS = 64;   // 丢包样本专用槽位
```

### 影响分析

**场景模拟：5% 持续丢包率**
- 假设采样率产生 100 样本/秒
- 丢包样本约 5 个/秒
- `POS_SLOTS=64` 仅能存储约 12.8 秒的丢包历史

**问题**：
1. **多样性不足**：12 秒窗口可能无法覆盖不同类型的拥塞模式
2. **环形覆盖**：早期丢包样本被快速覆盖，无法学习长期模式
3. **重要性采样偏差**：30% 采样概率下，同一样本可能被重复训练

### 根因分析
DQN 原论文使用 100 万容量的回放缓冲区，而本项目仅 256+64。这是嵌入式场景的合理权衡，但可能影响：
- 样本多样性
- 对稀有事件的记忆能力
- 训练稳定性

### 建议改进方案

**方案 A：动态容量 (根据可用内存)**
```cpp
class DynamicReplayBuffer {
    size_t capacity;
    DynamicReplayBuffer() {
        // 根据系统可用内存动态设置容量
        size_t available_mb = get_available_memory_mb();
        capacity = std::min(available_mb * 1024 / sizeof(ReplaySample),
                           (size_t)16384);  // 上限 16K
    }
};
```

**方案 B：优先级经验回放 (PER)**
使用 TD-Error 作为优先级，替代简单的 30% 固定概率：
```cpp
// 样本优先级 = |prediction - target| + ε
float priority = std::abs(nn_engine->forward(features) - target) + 0.01f;
```

---

## 问题四：UDP 训练置信度阈值硬编码

### 问题位置
`src/cpp/main.cpp:848`

### 问题描述
UDP 软标签训练的置信度阈值为固定值：

```cpp
// 只有置信度足够高时才训练 (阈值: 30%)
if (confidence > 30) {
    do_train = true;
    // ...
}
```

### 影响分析

| 场景 | 问题 |
|------|------|
| **TCP/ICMP 路径差异大** | 置信度持续低于 30%，UDP 训练样本归零 |
| **单通道探测** (ICMP 被防火墙阻断) | 置信度固定 50%，总是训练 |
| **高抖动网络** | TCP/ICMP 差异波动大，训练样本不稳定 |

### 根因分析
置信度计算公式 (`src/cpp/main.cpp:307-331`) 基于 TCP 和 ICMP RTT 的差异：
```cpp
float ratio = diff / baseline;
int conf = (int)(100.0f * (1.0f - ratio));
```

问题是 30% 阈值没有考虑：
1. 探测目标的路径特性
2. 历史置信度分布
3. 当前网络状况

### 建议改进方案

**方案 A：自适应阈值**
```cpp
// 维护置信度历史分布，使用分位数作为阈值
class AdaptiveConfidenceThreshold {
    std::deque<int> confidence_history;
    int get_threshold() {
        // 取历史 25 分位数，确保至少有 75% 的样本能通过
        std::sort(history.begin(), history.end());
        return history[history.size() / 4];
    }
};
```

**方案 B：梯度加权替代硬阈值**
不使用硬阈值过滤，而是用置信度直接缩放梯度：
```cpp
// 当前实现: if (confidence > 30) train()
// 改进: 所有样本都训练，但梯度按置信度缩放
float gradient_scale = confidence / 100.0f;
nn_engine->train_with_scale(input, target, gradient_scale);
```

---

## 问题五：权重同步存在瞬时状态不一致风险

### 问题位置
`src/cpp/main.cpp:908-919`

### 问题描述
权重从用户态同步到内核态使用非原子的 `bpf_map_update_elem`：

```cpp
// 导出权重并更新
struct model_weights w_kernel;
nn_engine->export_weights(&w_kernel);
bpf_map_update_elem(weight_map_fd, &key, &w_kernel, BPF_ANY);
```

### 底层实现分析
`bpf_map_update_elem` 内部是 `memcpy`，对于 `model_weights` 结构体：

```c
// src/common.h:438-447
struct model_weights {
    short w1[INPUT_DIM][HIDDEN_DIM];   // 5×8 = 40 个 int16 = 80 字节
    short b1[HIDDEN_DIM];              // 8 个 int16 = 16 字节
    short w2[HIDDEN_DIM][OUTPUT_DIM];  // 8×1 = 8 个 int16 = 16 字节
    short b2[OUTPUT_DIM];              // 1 个 int16 = 2 字节
};
// 总计约 114 字节，memcpy 非原子
```

### 影响分析

**竞争窗口**：
- memcpy 114 字节约需 50-100ns
- 高 PPS 场景下，内核推理频率约 1M 次/秒
- 碰撞概率 ≈ 100ns / 1μs = 0.01%

**最坏情况**：
- 内核读取到"半新半旧"的权重
- 单次推理输出可能异常
- 不会导致系统崩溃（权重仍在有效范围内）

### 代码作者的说明
`src/cpp/main.cpp:904-907` 注释：
> "更新间隔 50 次训练，时间窗口 < 100ns，碰撞概率 < 0.001%"
> "最坏情况仅单次推理异常，不影响系统稳定性"

### 建议改进方案

**方案 A：双缓冲 (Double Buffering)**
```c
// 使用两个 Map 槽位交替写入
struct model_weights {
    short w1[INPUT_DIM][HIDDEN_DIM];
    // ...
    int active_slot;  // 0 或 1
};

// 用户态写入非活跃槽位，然后原子切换 active_slot
// 内核态只读取 active_slot 指向的权重
```

**方案 B：RCU (Read-Copy-Update) 风格**
使用 BPF 的 `bpf_spin_lock` 保护写入（需要 Linux 5.1+）。

**当前建议**：保持现状，问题影响可忽略。

---

## 问题六：用户态和内核态采样率双重过滤可能导致正样本稀释

### 问题位置
- 内核态: `src/bpf/core.bpf.c:1282-1290` (快速路径采样 0.1%/1%)
- 用户态: `src/cpp/main.cpp:765-771` (快速路径再过滤 99%)

### 问题描述
采样存在两级过滤：

```c
// 内核态 (core.bpf.c:1282-1290)
if (is_fast_path_flag) {
    threshold = 1;   // 0.1% 采样
} else {
    threshold = 10;  // 1% 采样
}
```

```cpp
// 用户态 (main.cpp:765-771)
if (s->is_fast_path) {
    if (s->ground_truth != 1) {
        if (rand() % 100 >= 1) return 0;  // 再过滤 99%
    }
}
```

### 实际采样率计算
| 样本类型 | 内核采样 | 用户态采样 | 最终采样率 |
|----------|----------|------------|------------|
| 快速路径 + 正常 | 0.1% | 1% | **0.001%** |
| 快速路径 + 丢包 | 100% | (能量计数器) | ~20% |
| 慢速路径 + 正常 | 1% | 100% | 1% |

### 影响分析
快速路径正常样本的最终采样率仅 0.001%（万分之一），可能导致：
1. **基准线偏移**：模型逐渐"忘记"正常状态的特征分布
2. **假阳性上升**：缺乏负样本校准，阈值可能逐渐降低

### 根因分析
两级过滤的设计意图是：
- 内核态：减少 RingBuffer 压力
- 用户态：进一步减少无效训练

但叠加效应可能过于激进。

### 建议改进方案
**统一采样逻辑到内核态**，避免双重过滤：

```c
// 内核态完成所有采样决策
if (is_fast_path_flag && ground_truth == 0) {
    threshold = 5;   // 0.5% 采样 (比当前 0.001% 高 500 倍)
}
```

---

## 总结

| 问题 | 严重程度 | 修复优先级 | 建议行动 |
|------|----------|------------|----------|
| 速率限制竞争条件 | 低 | P3 | 保持现状，文档说明 |
| 能量计数器硬编码 | 中 | P2 | 添加自适应调整机制 |
| ReplayBuffer 容量固定 | 中 | P2 | 评估动态容量或 PER |
| UDP 置信度阈值硬编码 | 中 | P2 | 改为梯度加权 |
| 权重同步非原子 | 低 | P3 | 保持现状，概率极低 |
| 双重采样过滤 | 中 | P1 | 统一到内核态 |

---

## 附录：问题定位速查表

| 问题 | 文件 | 行号 | 关键函数/变量 |
|------|------|------|---------------|
| 竞争条件 | core.bpf.c | 1225-1240 | `report_count`, `report_reset_ts` |
| 能量计数器 | main.cpp | 179-181, 744-758 | `MISS_THRESHOLD`, `miss_energy` |
| ReplayBuffer | main.cpp | 489-541 | `CAPACITY`, `POS_SLOTS` |
| UDP 阈值 | main.cpp | 848 | `confidence > 30` |
| 权重同步 | main.cpp | 908-919 | `bpf_map_update_elem` |
| 双重过滤 | core.bpf.c + main.cpp | 1282-1290, 765-771 | `is_fast_path_flag` |

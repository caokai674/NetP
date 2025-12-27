# NetPredictor 采样训练策略问题分析

本文档记录了当前采样训练策略中发现的问题，按严重程度排序。

---

## 问题一：全局速率限制的优先级反转（严重）

### 代码位置
`core.bpf.c:1202-1215`

### 问题描述
速率限制检查在采样优先级判断之前执行，导致高优先级样本可能被低优先级样本"挤掉"。

```c
// 当前实现：先检查速率限制
if (r_ctx->report_count >= MAX_REPORT_RATE_PER_SEC) {
    rate_limit_ok = 0;  // 所有样本都被拒绝，包括丢包样本
}

// 之后才进行优先级判断
if (ground_truth == 1) {
    threshold = 1000;  // 100% 采样，但已经被速率限制拦截
}
```

### 影响分析
- 高 PPS 场景下（如 100Kpps），简单负样本会快速消耗配额
- 当配额耗尽时，后续的丢包样本也会被丢弃
- 丢包事件通常发生在网络拥塞时，此时 PPS 往往更高，问题更严重
- 模型可能错过关键的丢包训练样本，导致预测能力下降

### 建议修复方向
为不同优先级的样本预留独立配额，或采用优先级队列机制。

---

## 问题二：自适应门控误判率计算分母错误（严重）

### 代码位置
`AdaptiveGating.h:476-479`

### 问题描述
误判率计算使用了错误的分母。

```cpp
double current_miss_rate() const {
    if (window_slow_path_count_ == 0) return 0;
    // 错误：分母应该是快速路径次数，不是慢速路径次数
    return static_cast<double>(window_miss_count_) / window_slow_path_count_;
}
```

### 影响分析
- `window_miss_count_` 是门控误判次数（快速路径上发生的丢包）
- `window_slow_path_count_` 是慢速路径次数
- 但门控误判发生在快速路径，不是慢速路径
- 正确的分母应该是：`total_packets - slow_path_count`（即快速路径次数）
- 这导致误判率计算完全错误，自适应调整基于错误的数据运行

### 建议修复方向
修改分母为快速路径次数。

---

## 问题三：经验回放采样概率计算有误（中等）

### 代码位置
`main.cpp:605-630`

### 问题描述
动态重要性采样的概率计算逻辑存在问题。

```cpp
constexpr float TARGET_RATIO = 0.35f;  // 目标：丢包样本占 35%
float boost_factor = std::min(TARGET_RATIO / pos_ratio, MAX_BOOST);
sample_prob = std::min((int)(pos_ratio * boost_factor * 100.0f), 50);
```

### 影响分析
数学推导：
- `boost_factor = TARGET_RATIO / pos_ratio`
- `sample_prob = pos_ratio * boost_factor * 100 = pos_ratio * (TARGET_RATIO / pos_ratio) * 100 = TARGET_RATIO * 100 = 35`

无论实际丢包率如何，采样概率都趋近于 35%，失去了"动态"的意义。

### 建议修复方向
重新设计采样概率计算公式，使其真正根据当前类别分布动态调整。

---

## 问题四：UDP 软标签时间滞后（中等）

### 代码位置
`main.cpp:868-907` 和 `common.h:295`

### 问题描述
ProbeManager 探测间隔为 500ms，导致 UDP 样本的标签可能严重滞后。

```cpp
#define PROBE_INTERVAL_MS      500   // 500ms 探测一次
target = (float)g_probe->get_congestion_index();  // 使用可能过时的拥塞指数
```

### 影响分析
- 网络拥塞可能在毫秒级发生变化
- 500ms 的探测间隔意味着 UDP 样本的标签可能滞后 0-500ms
- 在快速变化的网络环境中，标签与特征不匹配

具体场景：
```
T=0ms:    网络正常，探测 RTT=10ms，拥塞指数=0
T=100ms:  网络突然拥塞，实际 RTT 飙升到 200ms
T=100-500ms: UDP 样本使用过时的拥塞指数=0 作为标签（错误）
T=500ms:  新探测完成，拥塞指数更新为 80
```

### 建议修复方向
缩短探测间隔，或为 UDP 样本添加时间戳校验机制。

---

## 问题五：冷启动期间丢失关键训练样本（中等）

### 代码位置
`AdaptiveGating.h:119-121,712-716`

### 问题描述
静默期内所有门控误判样本都被丢弃。

```cpp
constexpr uint64_t SILENT_DURATION_NS = 2'000'000'000ULL;   // 静默期：2秒

bool process_gating_miss(...) {
    if (phase_ == StartupPhase::SILENT) {
        return false;  // 静默期丢弃所有门控误判
    }
}
```

### 影响分析
- 静默期 2 秒内，所有门控误判样本都被丢弃
- 如果网络在启动时就处于拥塞状态，这 2 秒内的丢包样本全部丢失
- 观察期使用保守阈值 8（默认 5），进一步提高了训练门槛
- 可能错过最佳学习窗口

### 建议修复方向
静默期仍然收集样本但不训练，待稳定后再批量训练。

---

## 问题六：经验回放与当前样本的学习率不一致（中等）

### 代码位置
`main.cpp:910-939`

### 问题描述
历史样本的总学习贡献超过当前样本。

```cpp
nn_engine->train(input, target);  // 当前样本：学习率 0.01
// ...
nn_engine->learning_rate *= 0.5f;  // 历史样本：学习率 0.005
for (const auto& sample : batch) {
    nn_engine->train(sample.features, sample.target);  // 训练 4 次
}
```

### 影响分析
- 当前样本训练 1 次（学习率 0.01），贡献 = 0.01
- 历史样本训练 4 次（学习率 0.005），贡献 = 0.02
- 历史样本的总贡献超过当前样本
- 模型可能过度拟合历史数据，对新出现的网络模式反应迟钝
- `train_count` 只增加 1，但实际训练了 5 次，权重同步频率计算不准确

### 建议修复方向
调整学习率比例，或修改 train_count 计数逻辑。

---

## 问题七：热身期采样率与速率限制的冲突（中等）

### 代码位置
`common.h:207-209` 和 `core.bpf.c:1212`

### 问题描述
热身期高采样率与全局速率限制产生冲突。

```c
#define WARMUP_SAMPLE_RATE     50     // 热身期采样率 50%
#define MAX_REPORT_RATE_PER_SEC 10000 // 每秒最多 10000 样本
```

### 影响分析
假设网络流量为 50Kpps：
- 热身期采样率 50% → 期望上报 25000 样本/秒
- 速率限制 10000 样本/秒 → 实际只能上报 10000 样本/秒
- 丢弃率：60%
- 被丢弃的样本是随机的，不区分优先级
- 丢包样本（最重要）可能被大量丢弃
- 热身期的样本分布严重偏斜

### 建议修复方向
降低热身期采样率，或提高速率限制，或实现优先级采样。

---

## 问题八：UDP 训练的 input[4] 语义混乱（低）

### 代码位置
`main.cpp:876-895`

### 问题描述
UDP 和 TCP 样本在经验回放缓冲区中混合，但 input[4] 语义不同。

```cpp
// UDP 训练时置零
train_input[4] = 0.0f;
replay_buffer.add(train_input, target);

// TCP 训练时保留原值（Pacing Rate 对数）
replay_buffer.add(input, target);
```

### 影响分析
- UDP 样本存入缓冲区时 `input[4]=0`
- TCP 样本存入时 `input[4]` 是 Pacing Rate 的对数
- 当从缓冲区采样时，UDP 和 TCP 样本混合训练
- 模型需要同时处理两种语义，增加了学习难度

### 建议修复方向
分离 TCP 和 UDP 的经验回放缓冲区，或统一 input[4] 的语义。

---

## 问题九：聚类分析器时间戳顺序问题（低）

### 代码位置
`AdaptiveGating.h:306-316`

### 问题描述
环形缓冲区遍历时可能访问到未初始化或顺序错乱的数据。

```cpp
for (int i = 0; i < total_intervals; i++) {
    int curr_idx = (head_ - 1 - i + CLUSTERING_WINDOW_SIZE) % CLUSTERING_WINDOW_SIZE;
    int prev_idx = (curr_idx - 1 + CLUSTERING_WINDOW_SIZE) % CLUSTERING_WINDOW_SIZE;

    if (timestamps_[curr_idx] > timestamps_[prev_idx]) {
        // prev_idx 可能指向未初始化的 0 值
    }
}
```

### 影响分析
- 当缓冲区未满时，`prev_idx` 可能指向未初始化的 0 值
- 当缓冲区刚好回绕时，时间顺序可能错乱
- 导致聚类比计算不准确

### 建议修复方向
添加边界检查，确保只遍历有效数据。

---

## 问题十：权重同步的原子性问题（低）

### 代码位置
`core.bpf.c:107-117` 和 `main.cpp:944-949`

### 问题描述
权重同步使用 memcpy，不是原子操作。

```cpp
// 用户态写入（非原子）
bpf_map_update_elem(weight_map_fd, &key, &w_kernel, BPF_ANY);

// 内核态读取并使用
struct model_weights *w = bpf_map_lookup_elem(&weight_map, &zero);
```

### 影响分析
- `model_weights` 结构体大小：114 字节
- `bpf_map_update_elem` 底层是 memcpy，不是原子操作
- 在高 PPS 下，内核态推理可能读到"半新半旧"的权重
- 碰撞概率估算：约 0.2%（在 100Kpps 下）

### 建议修复方向
采用双缓冲方案：将 max_entries 设为 2，用户态先写入非活跃槽位，再原子切换索引。

---

## 问题汇总

| 编号 | 严重程度 | 问题描述 | 影响 |
|------|----------|----------|------|
| 1 | 严重 | 全局速率限制不区分优先级 | 丢包样本可能被丢弃 |
| 2 | 严重 | 误判率计算分母错误 | 自适应调整完全失效 |
| 3 | 中等 | 经验回放采样概率计算有误 | 重要性采样失效 |
| 4 | 中等 | UDP 软标签时间滞后 500ms | 标签与特征不匹配 |
| 5 | 中等 | 冷启动期丢失关键样本 | 错过最佳学习窗口 |
| 6 | 中等 | 经验回放学习率不一致 | 过拟合历史数据 |
| 7 | 中等 | 热身期采样率与速率限制冲突 | 样本分布偏斜 |
| 8 | 低 | UDP input[4] 语义混乱 | 增加学习难度 |
| 9 | 低 | 聚类分析器时间戳顺序问题 | 聚类比计算不准确 |
| 10 | 低 | 权重同步非原子 | 偶发推理异常 |

---

## 优先修复建议

1. **首先修复问题 2**：误判率计算错误会导致整个自适应机制失效
2. **其次修复问题 1**：速率限制优先级反转会导致关键样本丢失
3. **然后修复问题 3-7**：这些问题会影响训练质量但不会导致系统完全失效
4. **最后处理问题 8-10**：这些是优化项，影响相对较小

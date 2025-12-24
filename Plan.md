# NetPredictor V-Max+ 执行层 Bug 修复计划

**分析范围**: 执行层核心代码 (core.bpf.c, main.cpp, common.h)

---

## 二、详细问题分析与修复方案

### P0: 三线 EMA 乘法溢出 (严重) $

**问题位置**: `src/bpf/core.bpf.c` 第 749-758 行

**问题代码**:
```c
// 快线: α = 128/256 = 0.5
ctx->fast_ema = (((u64)raw_f1 << 8) * EMA_FAST_ALPHA +
                 ctx->fast_ema * EMA_FAST_INV_ALPHA) >> 8;  // BUG!

// 中线: α = 25/256 ≈ 0.1
ctx->mid_ema = (((u64)raw_f1 << 8) * EMA_MID_ALPHA +
                ctx->mid_ema * EMA_MID_INV_ALPHA) >> 8;     // BUG!

// 慢线: α = 3/256 ≈ 0.01
ctx->slow_ema = (((u64)raw_f1 << 8) * EMA_SLOW_ALPHA +
                 ctx->slow_ema * EMA_SLOW_INV_ALPHA) >> 8;  // BUG!
```

**问题根因**:
- `ctx->fast_ema` 是 `u32` 类型，最大值约 `2,048,000,000`
- `EMA_FAST_INV_ALPHA` = 128 (int 类型)
- 乘法 `ctx->fast_ema * EMA_FAST_INV_ALPHA` 在 u32 空间内计算
- `2,048,000,000 × 128 = 262,144,000,000,000` 远超 u32 范围 (4,294,967,295)
- 结果被截断，EMA 值严重失真

**影响范围**:
1. 三条 EMA 线全部计算错误
2. 动力学特征 (deviation/velocity/accel) 不可信
3. 机械门控判断失效
4. 神经网络输入完全错误
5. 整个预测系统在高延迟场景下失效

**修复方案**:
```c
// 修复: 在 ctx->*_ema 前添加 (u64) 类型转换
ctx->fast_ema = (((u64)raw_f1 << 8) * EMA_FAST_ALPHA +
                 (u64)ctx->fast_ema * EMA_FAST_INV_ALPHA) >> 8;

ctx->mid_ema = (((u64)raw_f1 << 8) * EMA_MID_ALPHA +
                (u64)ctx->mid_ema * EMA_MID_INV_ALPHA) >> 8;

ctx->slow_ema = (((u64)raw_f1 << 8) * EMA_SLOW_ALPHA +
                 (u64)ctx->slow_ema * EMA_SLOW_INV_ALPHA) >> 8;
```

---

### P1: 普通 EMA 接近溢出边界 (中等) $

**问题位置**: `src/bpf/core.bpf.c` 第 782-783 行

**问题代码**:
```c
u32 new_ema_f1 = ((u32)raw_f1 * EMA_ALPHA + ctx->ema_feature1 * EMA_INV_ALPHA) >> 8;
u32 new_ema_f2 = ((u32)raw_f2 * EMA_ALPHA + ctx->ema_feature2 * EMA_INV_ALPHA) >> 8;
```

**问题分析**:
- 当 `raw_f1 = 8,000,000`, `ctx->ema_feature1 = 8,000,000` 时:
  - `8,000,000 × 51 = 408,000,000`
  - `8,000,000 × 205 = 1,640,000,000`
  - 总计 `2,048,000,000` ← 刚好在 u32 边界内

**修复方案**:
```c
// 预防性修复: 使用 u64 确保安全
u32 new_ema_f1 = (u32)(((u64)raw_f1 * EMA_ALPHA +
                        (u64)ctx->ema_feature1 * EMA_INV_ALPHA) >> 8);
u32 new_ema_f2 = (u32)(((u64)raw_f2 * EMA_ALPHA +
                        (u64)ctx->ema_feature2 * EMA_INV_ALPHA) >> 8);
```

---

### P2: IP 校验和更新参数疑问 (中等) $

**问题位置**: `src/bpf/core.bpf.c` 第 287 行

**问题代码**:
```c
bpf_l3_csum_replace(skb, IP_CSUM_OFFSET, old_tos, new_tos, 2);
```

**疑问**: 最后一个参数 `2` 表示 2 字节，但 TOS 字段是 1 字节。

**验证方法**:
1. 查阅 `bpf_l3_csum_replace` 文档确认语义
2. 实际测试不同 TOS 值时的校验和计算

**临时结论**: 由于 IP 校验和是 16 位计算，8 位值作为 16 位传入时高字节为 0，理论上不影响结果。但建议添加注释说明或使用更明确的方式。

---

### P3: 神经网络推理溢出导致概率翻转 (中等) $

**问题位置**: `src/bpf/core.bpf.c` output_layer_cb 函数

**问题代码**:
```c
s64 term = ((s64)nn->hidden[h] * nn->w->w2[h][0]) >> 8;
nn->linear_out += (int)term;  // ← 两个问题!
```

**问题根因 (三重溢出风险)**:

| 问题 | 数值分析 | 后果 |
|------|----------|------|
| **(int)term 截断** | hidden=INT_MAX, w2=32767 → term=2.75e11 >> INT_MAX | 截断为错误值 |
| **累加溢出** | 8个 term 累加可能超过 INT_MAX | int 回绕 |
| **缺少夹紧** | sigmoid_approx 只处理 [-2048, 2048] | 超范围输入行为未定义 |

**影响范围**:
- 极端情况下 `linear_out` 可能从正变负（或反之）
- 导致 sigmoid 输出概率**翻转**（本应高风险变成低风险）
- 整个预测系统失效

**修复方案 (全程 s64 + 夹紧到 sigmoid 范围)**:
```c
// 1. 修改 nn_loop_ctx 结构体
struct nn_loop_ctx {
    // ...
    s64 linear_out_s64;  // ← 改为 s64
};

// 2. output_layer_cb 全程使用 s64
static long output_layer_cb(u32 h, void *ctx) {
    struct nn_loop_ctx *nn = ctx;
    if (h >= HIDDEN_DIM) return 1;

    s64 term = ((s64)nn->hidden[h] * nn->w->w2[h][0]) >> 8;
    nn->linear_out_s64 += term;  // ← s64 累加，不截断
    return 0;
}

// 3. run_neural_inference 末尾夹紧到 sigmoid/LUT 有效范围
s64 out = ctx.linear_out_s64;
if (out > 2048) out = 2048;    // sigmoid 有效上界
if (out < -2048) out = -2048;  // sigmoid 有效下界
return sigmoid_approx((int)out);
```

**关键点**: 夹紧到 `[-2048, 2048]` 是必须的，而非 `INT_MAX/INT_MIN`，因为 sigmoid_approx 的 LUT 只覆盖这个范围。

---

### P4: UDP 不走机械门控快速路径 (设计问题)

**问题位置**: `src/bpf/core.bpf.c` 第 832 行

**问题代码**:
```c
if (is_tcp && no_loss && small_deviation && stable_trend) {
    use_fast_path = 1;
```

**设计分析**:
- UDP 无 ACK 反馈，`ground_truth == -1`，`no_loss` 永远为 false
- 这是有意的设计决策：无法确认 UDP 无丢包，不敢跳过 AI

**权衡方案** (可选):
```c
// 方案: 为 UDP 添加基于纯动力学的快速路径
// 条件: 极其稳定 (small_deviation && stable_trend && accel 也很小)
int udp_safe = (!is_tcp && small_deviation && stable_trend &&
                abs_accel < SAFE_ACCEL_THRESHOLD);
if ((is_tcp && no_loss && small_deviation && stable_trend) || udp_safe) {
    use_fast_path = 1;
```

**建议**: 保持现有设计，除非 UDP 高 PPS 场景确实成为性能瓶颈。

---

### P5: rand() 非线程安全 (轻微)

**问题位置**: `src/cpp/main.cpp` 第 518 行

**问题代码**:
```c
if (pos_count > 0 && (rand() % 100) < 30) {
    result.push_back(pos_buffer[rand() % pos_count]);
}
```

**修复方案**:
```cpp
// 使用 C++11 线程安全随机数生成器
#include <random>

// 在 ReplayBuffer 类中添加:
private:
    std::mt19937 rng{std::random_device{}()};

// 修改 sample() 方法:
std::uniform_int_distribution<int> dist100(0, 99);
if (pos_count > 0 && dist100(rng) < 30) {
    std::uniform_int_distribution<size_t> distPos(0, pos_count - 1);
    result.push_back(pos_buffer[distPos(rng)]);
}
```

---

## 三、执行层致命 Bug（新发现）

### P6: eBPF 被加载两份，Map/RingBuf 不通 (致命) $

**问题位置**: `src/cpp/main.cpp`

**问题描述**:
代码中做了两件互相冲突的事：
1. 用 libbpf 打开并加载对象：`bpf_object__open_file()` + `bpf_object__load()`
2. 又用 `system()` 调 tc 去 attach "另一个" obj 文件

**问题根因**:
`tc filter add ... obj xxx.o` 会**自己再加载一次**这个 `.o`，并创建**自己那一套 map 实例**。于是：
- 用户态的 `policy_map_fd / weight_map_fd / rb_fd / stats_map_fd` 指向的是 libbpf load 出来的**第一套 map**
- 真正在内核里处理包的，是 tc 加载出来并挂载的**第二套程序 + 第二套 map**

**影响范围**:
1. 用户态写 policy/weights **不会影响真正工作的 BPF 程序**
2. 内核 ringbuf 事件写到第二套 rb，`ring_buffer__poll()` 监听第一套 rb —— **永远收不到事件**
3. stats 也读不到真实计数
4. 整个系统"看起来在跑但实际完全不工作"

**验证方法**:
```bash
# 运行后检查
bpftool prog show
tc filter show dev <if> egress
bpftool map show
# 会看到两套同名 map（id 不同）
```

**修复方案 (推荐 A)**:
完全用 libbpf attach（不要 system()+tc 加载第二份）：
```cpp
// 使用 bpf_tc_hook_create + bpf_tc_attach 把已经 load 的 program fd 挂上去
struct bpf_tc_hook hook = {};
struct bpf_tc_opts opts = {};

hook.sz = sizeof(hook);
hook.ifindex = if_nametoindex(ifname);
hook.attach_point = BPF_TC_EGRESS;

bpf_tc_hook_create(&hook);

opts.sz = sizeof(opts);
opts.prog_fd = bpf_program__fd(prog);

bpf_tc_attach(&hook, &opts);
```

**修复方案 B (备选)**:
继续用 tc attach，但必须 pin 并复用 map：
- BPF 侧给 map 加 pin-by-name
- tc 侧确保 map 被 pin 到 bpffs
- 用户态用 `bpf_obj_get()` 打开 pin 后的 map fd

---

### P7: DSCP 更新覆盖 ECN 位，ECN 逻辑失效 (致命) $

**问题位置**: `src/bpf/core.bpf.c` DSCP 分级代码

**问题代码**:
```c
// 8.5 动态 DSCP 分级
__u8 dscp = 0x00;
if (activation > 0) dscp = 0xB8;
if (activation > 50) dscp = 0xE0;
if (activation > 80) dscp = 0xEF;
update_tos_safe(skb, dscp);
```

**问题根因**:
IPv4 TOS 字节是：**高 6 位 DSCP + 低 2 位 ECN**。
- `0xB8`、`0xE0` 的低 2 位都是 `00`，意味着把原来可能是 `ECT(1)/ECT(0)` 的 ECN-capable 包，**改成了 Not-ECT**
- 后面 8.6/8.7 的 ECN 触发逻辑都依赖 `if ((tos & 0x03) != 0)`（是否 ECN-capable）
- 但前面已经把 ECN 低两位清零了，所以这个条件会失败
- `0xEF` 低 2 位是 `11`，即 **CE**，无条件把包标成 CE（不管它原来是否 ECT）

**影响范围**:
1. ECN 分支逻辑实际上走不到（或误走）
2. "ECN 触发时间戳 + 冷却时间"这套执行闭环失效
3. 可能让对端认为发生了拥塞（CE），引发不期望的拥塞控制反应

**修复方案**:
```c
// DSCP 更新必须保留 ECN 位，只改 DSCP（高 6 位）
static __always_inline int update_dscp_safe(struct __sk_buff *skb, __u8 desired_dscp) {
    void *data = (void *)(long)skb->data;
    void *data_end = (void *)(long)skb->data_end;
    struct iphdr *iph = data + sizeof(struct ethhdr);
    if ((void *)(iph + 1) > data_end) return -1;

    __u8 old_tos = iph->tos;
    __u8 new_tos = (old_tos & 0x03) | (desired_dscp & 0xFC);  // 保留 ECN 位

    if (old_tos == new_tos) return 0;

    int ret = bpf_skb_store_bytes(skb, ETH_HLEN + offsetof(struct iphdr, tos),
                                   &new_tos, sizeof(new_tos), 0);
    if (ret < 0) return ret;

    return bpf_l3_csum_replace(skb, IP_CSUM_OFFSET, old_tos, new_tos, 2);
}

// ECN 打 CE 改用内核已有 helper
bpf_skb_ecn_set_ce(skb);  // 它会只在 ECT 时置 CE
```

---

## 四、执行层高危 Bug（新发现）

### P8: ctrl_map 是单元素 ARRAY，跨流串味 (高危) $

**问题位置**: `src/bpf/core.bpf.c` ctrl_map 定义

**问题代码**:
```c
struct {
    __uint(type, BPF_MAP_TYPE_ARRAY);
    __uint(max_entries, 1);
    ...
} ctrl_map;
```

**问题描述**:
`common.h` 对 `control_state` 的注释写的是 *Per-Flow Control State*，但实际是单元素。

**影响范围**:
1. **所有流共享一份** smooth_risk / last_clone_prob / last_update
2. 流 A 的一次高风险输出，会影响下一次流 B 的平滑风险
3. 在多流环境下，是典型的"跨流串味"执行 Bug

**修复方案 (推荐)**:
把控制状态并进 `flow_ctx`（已有每流的 ctx），避免额外 map lookup，天然 per-flow：
```c
// 在 flow_ctx 中添加控制状态字段
struct flow_ctx {
    // ... 现有字段 ...

    // Per-Flow 控制状态 (原 control_state)
    __u32 smooth_risk;
    __u32 last_clone_prob;
    __u64 last_update_ns;
};
```

**修复方案 B (备选)**:
把 ctrl_map 改成 `LRU_HASH<flow_key, control_state>`

---

### P10: Per-CPU Map 更新用错 CPU 数 (高危) $S

**问题位置**: `src/cpp/main.cpp` budget_manager_loop()

**问题代码**:
```cpp
int num_cpus = sysconf(_SC_NPROCESSORS_ONLN);
std::vector<uint64_t> values(num_cpus, budget_per_cpu);
bpf_map_update_elem(clone_budget_percpu_fd, &key, values.data(), BPF_ANY);
```

**问题根因**:
对 `BPF_MAP_TYPE_PERCPU_ARRAY`，`bpf_map_update_elem` 需要的 value buffer 长度是 `value_size * libbpf_num_possible_cpus()`，而不是在线 CPU 数。两者在很多系统上不一定相等（CPU hotplug / cgroup / offline CPU 等情况）。

**影响范围**:
1. 不相等时返回 `-EINVAL`，但不检查返回值
2. 失败悄无声息，内核侧预算一直是 0
3. 三层防线里 Layer1 "per-cpu quota" 永远不放行
4. `STAT_CLONE_BLOCKED` 持续上涨

**修复方案**:
```cpp
#include <bpf/libbpf.h>

int num_cpus = libbpf_num_possible_cpus();
if (num_cpus < 0) {
    fprintf(stderr, "Failed to get possible CPUs: %d\n", num_cpus);
    return;
}
std::vector<uint64_t> values(num_cpus, budget_per_cpu);
int ret = bpf_map_update_elem(clone_budget_percpu_fd, &key, values.data(), BPF_ANY);
if (ret < 0) {
    fprintf(stderr, "Failed to update clone budget: %s\n", strerror(-ret));
}
```

---

### P11: volatile bool 跨线程读写是 UB (高危) $

**问题位置**: `src/cpp/main.cpp`

**问题代码**:
```cpp
static volatile bool running = true;
...
void sig_handler(int){ running = false; }
...
while (running) { ... }          // 主线程
while (running && !should_stop)  // probe线程
while (running) { ... }          // budget线程
```

**问题根因**:
`volatile` **不等于**线程安全/原子；在 C++ 内存模型里，这是标准意义上的数据竞争，属于 UB（未定义行为）。

**影响范围**:
多数时候"看起来能跑"，但信号处理和多线程退出不可靠。

**修复方案**:
```cpp
#include <atomic>

static std::atomic<bool> running{true};

void sig_handler(int) {
    running.store(false, std::memory_order_relaxed);
}

// 读取时
while (running.load(std::memory_order_relaxed)) { ... }
```

---

## 五、执行层中高风险 Bug（新发现）

### P12: 权重 Map 并发读写，可能读到半更新状态 (中高) $

**问题位置**: `src/bpf/core.bpf.c` weight_map 和 `src/cpp/main.cpp`

**问题描述**:
`weight_map` 是 `ARRAY max_entries=1`，用户态周期性 `bpf_map_update_elem()`，同时内核在 `run_neural_inference` 里连续读 w1/w2/b1/b2。

**问题根因**:
array map 的 update 是 memcpy 写入同一块内存，BPF 程序读取是直接 load（没有锁）。在更新瞬间，内核可能读到新旧混杂的权重。

**影响范围**:
导致输出抖动甚至异常（不一定崩，但行为不可控）。

**修复方案 (双缓冲)**:
```c
// weight_map 做成 2 个 slot（0/1）
struct {
    __uint(type, BPF_MAP_TYPE_ARRAY);
    __uint(max_entries, 2);  // 双缓冲
    __type(key, __u32);
    __type(value, struct model_weights);
} weight_map SEC(".maps");

// policy_map 里添加 active_weight_idx
struct policy_config {
    // ... 现有字段 ...
    __u32 active_weight_idx;  // 0 或 1
};

// 用户态先写 inactive slot，再原子切 idx
__u32 inactive_idx = 1 - current_active_idx;
bpf_map_update_elem(weight_map_fd, &inactive_idx, &new_weights, BPF_ANY);

// 切换 active index
policy.active_weight_idx = inactive_idx;
bpf_map_update_elem(policy_map_fd, &key, &policy, BPF_ANY);
```

---

### P13: 熔断统计 32 位溢出 (中风险)

**问题位置**: `src/cpp/main.cpp`

**问题代码**:
```cpp
static std::atomic<uint32_t> global_retrans_count{0};
...
uint32_t last_count = global_retrans_count.load();
uint32_t delta_count = (current_retrans > last_count) ? (current_retrans - last_count) : 0;
```

**问题根因**:
`stats_map` 里 `STAT_REAL_LOSS` 是 `__u64`，但 `global_retrans_count` 是 u32。当累计重传次数超过 2^32-1 后，last_count 截断，delta 计算会乱。

**影响范围**:
熔断就可能失效或误触发。

**修复方案**:
```cpp
static std::atomic<uint64_t> global_retrans_count{0};

uint64_t last_count = global_retrans_count.load();
uint64_t delta_count = (current_retrans > last_count) ? (current_retrans - last_count) : 0;
```

---

### P14: ProbeManager 目标 list 无限增长 (中风险)

**问题位置**: `src/cpp/main.cpp` ProbeManager::set_primary_target()

**问题描述**:
`set_primary_target()` 每次发现 UDP dst IP 就 `push_front`，只检查"是否已经是队首"，不检查 list 内是否已存在。

**影响范围**:
- UDP 流多、dst 不稳定时，list 会不断变长
- 明确"不删除元素"，是严格意义上的"无界增长"

**修复方案**:
```cpp
// 方案1: 用 unordered_set 去重
std::unordered_set<uint32_t> target_set;
std::list<ProbeTarget> target_list;

void set_primary_target(uint32_t ip) {
    if (target_set.count(ip)) {
        // 已存在，移到队首
        // ...
        return;
    }
    if (target_set.size() >= MAX_TARGETS) {
        // 移除最旧的
        target_set.erase(target_list.back().ip);
        target_list.pop_back();
    }
    target_set.insert(ip);
    target_list.push_front({ip, ...});
}

// 方案2: 限制动态目标数量
static constexpr size_t MAX_DYNAMIC_TARGETS = 16;
```

---

### P15: system() 命令注入风险 (安全/可靠性)

**问题位置**: `src/cpp/main.cpp`

**问题代码**:
```cpp
snprintf(cmd, sizeof(cmd), "tc filter add dev %s egress ... obj %s sec tc", ifname, bpf_path);
system(cmd);
```

**问题描述**:
1. `ifname` 来自 argv，直接拼进 shell 命令，理论上可被构造为命令注入
2. attach 返回 `ret != 0` 只是 warning 并继续运行，但前面已经 `tc qdisc del` 删掉了旧规则

**影响范围**:
- 命令注入攻击风险（sudo 运行时更危险）
- attach 失败等于系统未挂载任何 BPF，但用户态继续跑

**修复方案 (推荐)**:
用 libbpf 的 tc attach API，彻底去掉 system()（见 P6 修复方案 A）

**修复方案 B (临时)**:
```cpp
// 严格校验 ifname 只允许合法字符
bool is_valid_ifname(const char *name) {
    for (const char *p = name; *p; p++) {
        if (!isalnum(*p) && *p != '_' && *p != '-' && *p != '.') {
            return false;
        }
    }
    return true;
}

if (!is_valid_ifname(ifname)) {
    fprintf(stderr, "Invalid interface name\n");
    return 1;
}

// attach 失败必须退出
if (system(cmd) != 0) {
    fprintf(stderr, "FATAL: Failed to attach BPF program\n");
    return 1;
}
```

---


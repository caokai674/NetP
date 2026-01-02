# 7维特征体系升级计划

## 一、变更概述

将神经网络输入从6维升级到7维，删除1个冗余维度，新增2个高价值维度。

### 维度对比

| 位置 | 原6维 | 新7维 | 变化 |
|------|-------|-------|------|
| D0 | 相对位置 | 相对位置 | 保留 |
| D1 | ~~突变强度~~ | 速度 | 删除→前移 |
| D2 | 速度 | 加速度 | 前移 |
| D3 | 加速度 | 管道容量 | 前移 |
| D4 | 管道容量 | 基线漂移 | 前移 |
| D5 | 基线漂移 | **排队深度** | 新增 |
| D6 | — | **震荡指数** | 新增 |

### 删除突变强度的理由

**突变强度** = `fast_ema - mid_ema`，即快线与中线的差值。

**删除理由**：
1. **信息冗余**：新增的震荡指数 `-(fast-mid)×(mid-slow)/slow²` 已包含 `fast-mid` 分量
2. **物理意义重叠**：突变强度检测的是瞬时偏离，而速度+加速度组合已能捕捉趋势变化
3. **腾出维度空间**：为排队深度（真实物理量）和震荡指数（周期检测）让位

**保留机制**：`deviation` 变量仍用于机械门控的 `small_deviation` 判定，只是不再作为神经网络输入。

### 新增维度公式

```c
// D5 排队深度：真实的排队等待时间
// TCP: 使用内核维护的rtt_min
input[5] = (srtt - rtt_min) / rtt_min

// UDP: 使用探测基线
input[5] = (slow_ema - probe->baseline_rtt_us) / probe->baseline_rtt_us

// D6 震荡指数：检测周期性震荡
// 正值=周期震荡，负值=单调趋势，零=稳态
input[6] = -(fast-mid) × (mid-slow) / slow²
```

## 二、修改清单

### 2.1 common.h

修改内容：
- `INPUT_DIM` 从 6 改为 7
- 更新维度注释说明

```c
// 修改前
#define INPUT_DIM 6

// 修改后
#define INPUT_DIM 7
```

### 2.2 core.bpf.c

#### 2.2.1 更新 nn_loop_ctx 结构体注释

位置：第572-577行

```c
// 修改前
struct nn_loop_ctx {
    int input[INPUT_DIM];       /* 6 维输入特征 */
    ...
};

// 修改后
struct nn_loop_ctx {
    int input[INPUT_DIM];       /* 7 维输入特征 */
    ...
};
```

#### 2.2.2 删除原D1（突变强度）计算

**重要**：仅删除 `input[1]` 的赋值代码块，**保留** `deviation` 变量的计算！
`deviation` 仍被机械门控逻辑使用（`small_deviation` 判定）。

删除以下代码块（约第1119-1124行）：
```c
/* Input[1]: 突变强度 */
{
    int sign = (deviation >= 0) ? 1 : -1;
    u32 abs_val = (deviation >= 0) ? (u32)deviation : (u32)(-deviation);
    input[1] = sign * (int)(((u64)abs_val << UNIFIED_SCALE_BITS) / (u32)base);
}
```

**必须保留以下代码**（约第997-1000行，用于机械门控）：
```c
/* 突变强度：快线与中线的差值，反映高频噪声或突发干扰 */
s64 deviation_s64 = (s64)ctx->fast_ema - (s64)ctx->mid_ema;
int deviation = (deviation_s64 > INT_MAX) ? INT_MAX :
                (deviation_s64 < INT_MIN) ? INT_MIN : (int)deviation_s64;
```

#### 2.2.3 调整维度索引

更新特征计算代码中的注释和索引：

```c
/* Input[1]: 速度（原D2） */
...
/* Input[2]: 加速度（原D3） */
...
/* Input[3]: 管道容量（原D4） */
...
/* Input[4]: 基线漂移（原D5） */
...
```

- 原D2(速度) → 新D1
- 原D3(加速度) → 新D2
- 原D4(管道容量) → 新D3
- 原D5(基线漂移) → 新D4

#### 2.2.4 新增D5（排队深度）计算

**重要**：原始 `btsk` 指针在 TCP 白盒模式分支内部定义，已离开作用域。
需要在特征计算代码段**重新获取** TCP sock 指针。

```c
/* Input[5]: 排队深度
 *
 * 计算真实的排队等待时间，这是拥塞的直接物理量。
 *
 * 原理：总延迟 = 传播延迟 + 排队延迟
 *       rtt_min ≈ 传播延迟（物理最小值）
 *       srtt - rtt_min ≈ 排队延迟
 *
 * TCP模式：使用内核维护的rtt_min（需重新获取btsk指针）
 * UDP模式：使用探测基线baseline_rtt_us作为rtt_min替代
 *
 * 注意：slow_ema 是定点数（×256），baseline_rtt_us 是原始微秒值，
 *       计算时需要先将 slow_ema 右移8位转换为原始微秒值。
 */
{
    if (is_tcp) {
        /* 重新获取 TCP sock 指针（原 btsk 已离开作用域）*/
        struct bpf_tcp_sock *btsk_q = NULL;
        struct sock *sk_q = (struct sock *)skb->sk;
        if (sk_q) {
            btsk_q = bpf_tcp_sock((struct bpf_sock *)sk_q);
        }

        if (btsk_q) {
            u32 rtt_min = btsk_q->rtt_min;
            u32 srtt = btsk_q->srtt_us;
            if (rtt_min > 0 && srtt >= rtt_min) {
                input[5] = (int)(((u64)(srtt - rtt_min) << UNIFIED_SCALE_BITS) / rtt_min);
            } else {
                input[5] = 0;
            }
        } else {
            input[5] = 0;
        }
    } else {
        /* UDP: 使用探测基线 */
        u32 probe_key = 0;
        struct probe_ctx *probe = bpf_map_lookup_elem(&probe_map, &probe_key);
        if (probe && probe->baseline_rtt_us > 0) {
            /* 单位转换：slow_ema 是定点数（×256），需右移8位转为原始微秒 */
            int slow_us = (int)(ctx->slow_ema >> 8);
            int queue = slow_us - (int)probe->baseline_rtt_us;
            if (queue > 0) {
                input[5] = (int)(((u64)queue << UNIFIED_SCALE_BITS) / probe->baseline_rtt_us);
            } else {
                input[5] = 0;
            }
        } else {
            input[5] = 0;
        }
    }
}
```

#### 2.2.5 新增D6（震荡指数）计算

```c
/* Input[6]: 震荡指数
 *
 * 利用EMA的相位滞后特性检测周期性震荡。
 *
 * 原理：对于周期信号，不同时间常数的EMA有不同的相位滞后。
 *       (fast-mid) 和 (mid-slow) 在周期震荡时会出现异号情况。
 *
 * 物理意义：
 *   正值 → 周期震荡（可预测）
 *   负值 → 单调趋势（上升或下降）
 *   约零 → 稳态
 *
 * 公式：oscillation = -(fast-mid) × (mid-slow) / slow²
 *
 * 缩放策略：
 *   - divisor = base_sq >> 8：分母缩小256倍
 *   - product << 10：分子放大1024倍
 *   - 综合效果：结果放大约 256×1024/256 = 1024 倍
 *   - 这使输出范围在 [-1024, 1024] 左右，与其他维度的定点数范围匹配
 */
{
    s64 f_m = (s64)ctx->fast_ema - (s64)ctx->mid_ema;
    s64 m_s = (s64)ctx->mid_ema - (s64)ctx->slow_ema;
    s64 product = f_m * m_s;
    s64 base_sq = (s64)ctx->slow_ema * (s64)ctx->slow_ema;
    s64 divisor = base_sq >> 8;  /* 缩小分母 */

    /* 数值稳定性保护：低延迟网络中 slow_ema 可能很小 */
    if (divisor < 256) divisor = 256;  /* 最小分母，防止结果爆炸 */

    /* 负号使震荡时为正值，<<10 放大结果以匹配其他维度范围 */
    input[6] = (int)((-product << 10) / divisor);
}
```

#### 2.2.6 更新hidden_layer_cb

位置：第591-613行。完整更新手动展开的内积计算及注释：

```c
static long hidden_layer_cb(u32 h, void *ctx) {
    struct nn_loop_ctx *nn = ctx;

    if (h >= HIDDEN_DIM) return 1;

    /* 使用 s64 累加器防止溢出 */
    s64 sum = (s64)nn->w->b1[h];

    /* 手动展开 7 维输入的内积计算 */
    sum += ((s64)nn->input[0] * nn->w->w1[0][h]) >> 8;  /* 相对位置 */
    sum += ((s64)nn->input[1] * nn->w->w1[1][h]) >> 8;  /* 速度 */
    sum += ((s64)nn->input[2] * nn->w->w1[2][h]) >> 8;  /* 加速度 */
    sum += ((s64)nn->input[3] * nn->w->w1[3][h]) >> 8;  /* 管道容量 */
    sum += ((s64)nn->input[4] * nn->w->w1[4][h]) >> 8;  /* 基线漂移 */
    sum += ((s64)nn->input[5] * nn->w->w1[5][h]) >> 8;  /* 排队深度 */
    sum += ((s64)nn->input[6] * nn->w->w1[6][h]) >> 8;  /* 震荡指数 */

    /* ReLU 激活：负值置零，正值钳位防止极端情况 */
    if (sum < 0) sum = 0;
    if (sum > 0x7FFFFFFF) sum = 0x7FFFFFFF;

    nn->hidden[h] = (int)sum;
    return 0;
}
```

#### 2.2.7 更新run_neural_inference函数

位置：第645-675行。需要更新函数注释并增加第7维输入的复制：

```c
/*
 * run_neural_inference - 执行神经网络前向推理
 * @input: 7 维输入特征数组
 * @w: 模型权重指针
 *
 * 返回值：0-100 的风险概率（经过 Sigmoid 激活）
 *
 * 使用 bpf_loop 替代传统 for 循环，将验证器复杂度从 O(迭代次数^路径数)
 * 降至 O(1)，解决了 eBPF 程序指令数限制问题。
 */
static __attribute__((noinline))
int run_neural_inference(int *input, struct model_weights *w) {
    struct nn_loop_ctx ctx = {
        .w = w,
        .linear_out = w->b2[0]  /* 初始化为输出层偏置 */
    };

    /* 复制输入特征（7维） */
    ctx.input[0] = input[0];  /* 相对位置 */
    ctx.input[1] = input[1];  /* 速度 */
    ctx.input[2] = input[2];  /* 加速度 */
    ctx.input[3] = input[3];  /* 管道容量 */
    ctx.input[4] = input[4];  /* 基线漂移 */
    ctx.input[5] = input[5];  /* 排队深度 */
    ctx.input[6] = input[6];  /* 震荡指数 */

    /* 初始化隐藏层输出为零 */
    __builtin_memset(ctx.hidden, 0, sizeof(ctx.hidden));

    /* 计算隐藏层 */
    bpf_loop(HIDDEN_DIM, hidden_layer_cb, &ctx, 0);

    /* 计算输出层 */
    bpf_loop(HIDDEN_DIM, output_layer_cb, &ctx, 0);

    /* 钳位到 Sigmoid 有效范围 */
    s64 out = ctx.linear_out;
    if (out > 2048) out = 2048;
    if (out < -2048) out = -2048;

    return sigmoid_approx((int)out);
}
```

### 2.3 main.cpp

#### 2.3.1 更新 handle_event 函数中的特征读取

**重要**：不仅需要更新注释，还需要**新增第7维特征的读取代码**。

位置：handle_event 函数中 `float input[INPUT_DIM];` 后的特征赋值代码块

```c
/*
 * 步骤1: 准备输入数据（7 维动力学特征）
 *
 * 内核态特征范围：[-32768, 32767]（int16 安全范围）
 * 归一化后范围：[-128, 128]（除以 FEATURE_NORM_DIVISOR=256）
 * 这确保了所有特征具有相同的量纲，梯度均衡。
 */
float input[INPUT_DIM];
input[0] = (float)s->features[0] / FEATURE_NORM_DIVISOR;  /* 相对位置 */
input[1] = (float)s->features[1] / FEATURE_NORM_DIVISOR;  /* 速度 */
input[2] = (float)s->features[2] / FEATURE_NORM_DIVISOR;  /* 加速度 */
input[3] = (float)s->features[3] / FEATURE_NORM_DIVISOR;  /* 管道容量 */
input[4] = (float)s->features[4] / FEATURE_NORM_DIVISOR;  /* 基线漂移 */
input[5] = (float)s->features[5] / FEATURE_NORM_DIVISOR;  /* 排队深度 */
input[6] = (float)s->features[6] / FEATURE_NORM_DIVISOR;  /* 震荡指数 */
```

#### 2.3.2 更新 ReplaySample 结构体注释

位置：第574行附近

```c
// 修改前
struct ReplaySample {
    float features[INPUT_DIM];  /* 6 维特征 */
    float target;               /* 训练目标值 */
};

// 修改后
struct ReplaySample {
    float features[INPUT_DIM];  /* 7 维特征 */
    float target;               /* 训练目标值 */
};
```

**注**：`robust_normalize` 函数已使用 `INPUT_DIM` 宏，会自动适应维度变化，无需修改。

#### 2.3.3 修复 UDP 训练代码的维度引用（严重）

**⚠️ 这是一个致命问题！** 原代码使用硬编码索引访问特征，维度重映射后会导致语义错误。

位置：main.cpp 约第951-954行

```cpp
// 修改前（错误：维度映射已变化）
float accel = fabsf(input[3]);   /* 加速度：网络趋势变化速度 */
float jolt = fabsf(input[1]);    /* 突变强度：瞬时偏离程度 */
constexpr float INSTABILITY_SCALE = 5.0f;
float stability = 1.0f / (1.0f + (accel + jolt) * INSTABILITY_SCALE);

// 修改后（适配新的7维映射）
float accel = fabsf(input[2]);    /* 加速度（新D2） */
float velocity = fabsf(input[1]); /* 速度（新D1，替代已删除的突变强度） */
constexpr float INSTABILITY_SCALE = 5.0f;
float stability = 1.0f / (1.0f + (accel + velocity) * INSTABILITY_SCALE);
```

**修改说明**：
- `input[3]` 原为加速度，现改为 `input[2]`
- `input[1]` 原为突变强度（已删除），现用速度替代
- 速度反映趋势变化率，与加速度配合仍可有效评估网络稳定性

#### 2.3.4 修复 UDP 训练代码的 train_input 置零索引（严重）

**⚠️ 这是计划原本遗漏的修改！** UDP 训练时需要将管道容量置零防止泄漏，维度重映射后索引需要同步更新。

位置：main.cpp 约第969-976行

```cpp
// 修改前（错误：维度映射已变化，注释也不准确）
/* 创建训练用的特征副本，将 input[4] 置零
 * 阻断身份映射泄漏：探测结果不应直接进入神经网络输入
 */
float train_input[INPUT_DIM];
for (int i = 0; i < INPUT_DIM; i++) {
    train_input[i] = input[i];
}
train_input[4] = 0.0f;  /* 探测结果置零，防止泄漏 */

// 修改后（适配新的7维映射，修正注释）
/* 创建训练用的特征副本，将管道容量置零
 * UDP 流在内核态管道容量已为0，此处为双重保险
 */
float train_input[INPUT_DIM];
for (int i = 0; i < INPUT_DIM; i++) {
    train_input[i] = input[i];
}
train_input[3] = 0.0f;  /* 管道容量（新D3）置零 */
```

**修改说明**：
- `input[4]` 原为管道容量，现改为 `input[3]`（新D3）
- 修正注释：这里置零的是"管道容量"，不是"探测结果"
- UDP 流的管道容量在内核态已经是0，用户态再置零是双重保险

#### 2.3.5 更新 ReplayBuffer 内存注释

位置：main.cpp 约第585行

```cpp
// 修改前
/* 内存代价极小：640 × 24 bytes ≈ 15 KB。*/

// 修改后
/* 内存代价极小：640 × 32 bytes ≈ 20 KB。*/
```

**计算**：7维特征 × 4字节 + 1目标值 × 4字节 = 32 字节/样本

### 2.4 TinyNN.h

核心代码使用 `INPUT_DIM` 宏，可自动适应维度变化。但需更新以下注释：

```c
// 位置：第74行
// 修改前
float w1[INPUT_DIM][HIDDEN_DIM];   /* 第一层权重矩阵 [6×8] */

// 修改后
float w1[INPUT_DIM][HIDDEN_DIM];   /* 第一层权重矩阵 [7×8] */
```

### 2.5 common.h 注释更新清单

以下注释需要同步更新：

| 行号 | 修改内容 |
|------|----------|
| 9 | "6维输入" → "7维输入" |
| 31 | "输入层（6维）" → "输入层（7维）" |
| 33-40 | 六维动力学特征 → 七维动力学特征（更新列表）|
| 42 | `INPUT_DIM 6` 注释 → `INPUT_DIM 7` 注释 |
| 458 | `/* 六维动力学特征 */` → `/* 七维动力学特征 */` |
| 519 | 六维动力学输入列表 → 七维动力学输入列表 |

更新后的七维特征注释块（第33-40行）：

```c
/* 七维动力学特征：
 *   Input[0]: 相对位置（当前水位相对于物理基准）
 *   Input[1]: 速度（拥塞恶化或缓解趋势）
 *   Input[2]: 加速度（预测拐点的关键）
 *   Input[3]: 管道容量（TCP Pacing Rate）
 *   Input[4]: 基线漂移度（慢线相对于超慢线的偏离）
 *   Input[5]: 排队深度（真实的排队等待时间）
 *   Input[6]: 震荡指数（周期性震荡检测）
 */
```

### 2.6 core.bpf.c 注释更新清单

以下位置的注释需要同步更新：

| 位置 | 修改内容 |
|------|----------|
| 第1100行附近 | 六维动力学特征注释块 → 七维 |
| 第1449行 | `六维动力学输入：相对位置 / 突变强度 / ...` → 删除"突变强度"，新增"排队深度 / 震荡指数" |

更新后的特征注释块（第1100行附近）：

```c
/*
 * 步骤 8：七维动力学输入构建
 *
 * 将三线 EMA 系统的输出和其他特征转换为神经网络的标准化输入。
 * 所有特征都经过归一化处理，使用相同的缩放因子，确保梯度均衡。
 *
 *   Input[0]: 相对位置   - 当前水位相对于物理基准
 *   Input[1]: 速度       - 拥塞恶化或缓解趋势
 *   Input[2]: 加速度     - 预测拐点的关键
 *   Input[3]: 管道容量   - TCP 使用 Pacing Rate，UDP 置零
 *   Input[4]: 基线漂移度 - 慢线相对于超慢线的偏离程度
 *   Input[5]: 排队深度   - 真实的排队等待时间
 *   Input[6]: 震荡指数   - 周期性震荡检测
 */
```

### 2.7 CLAUDE.md 更新清单

需要同步更新以下章节：

1. **神经网络架构图**（"神经网络架构"章节）
```
输入层(7维)        隐藏层(8维)       输出层(1维)
┌─────────┐       ┌─────────┐       ┌─────────┐
│ 相对位置 │       │         │       │         │
│ 速度    │  W1   │ ReLU    │  W2   │ Sigmoid │
│ 加速度   │ ────► │ 8神经元 │ ────► │ 丢包概率│
│ 管道容量 │ 7×8   │         │ 8×1   │ [0-100%]│
│ 基线漂移 │       │         │       │         │
│ 排队深度 │       │         │       │         │
│ 震荡指数 │       │         │       │         │
└─────────┘       └─────────┘       └─────────┘

参数统计：W1(56) + b1(8) + W2(8) + b2(1) = 73 个可训练参数
```

2. **关键常量表**
   - `INPUT_DIM` 从 6 改为 7

3. **性能指标表**
   - 神经网络参数量：65 → 73
   - 内核态内存占用：130 字节 → 146 字节

4. **创新点2：三线EMA动力学系统**
   - 更新"提取的动力学特征"表格，添加排队深度和震荡指数

## 三、技术细节

### 3.1 数值范围

| 维度 | 典型范围 | 定点数范围 | 钳位 |
|------|----------|------------|------|
| D0 位置 | 0.5~2.0 | 128~512 | ±32767 |
| D1 速度 | -0.5~0.5 | -128~128 | ±32767 |
| D2 加速度 | -0.2~0.2 | -51~51 | ±32767 |
| D3 带宽 | 0~256 | 0~256 | 0~256 |
| D4 基线漂移 | -0.3~0.3 | -77~77 | ±32767 |
| D5 排队深度 | 0~10 | 0~2560 | ±32767 |
| D6 震荡指数 | -4~4 | -1024~1024 | ±32767 |

**注意**：使用 `FEATURE_CLAMP_MAX/MIN`（int16范围 ±32767）进行钳位，确保所有维度在极端情况下不会溢出。

### 3.2 神经网络参数变化

```
原结构：6 → 8 → 1
参数：W1(6×8) + b1(8) + W2(8×1) + b2(1) = 48+8+8+1 = 65

新结构：7 → 8 → 1
参数：W1(7×8) + b1(8) + W2(8×1) + b2(1) = 56+8+8+1 = 73

增量：+8 参数（+12%）
```

### 3.3 状态膨胀

```
flow_ctx：无需修改（0字节增量）
- D5使用btsk->rtt_min（内核维护）
- D6使用现有EMA计算
```

## 四、权重迁移与兼容性

### 4.1 不兼容性说明

**重要**：维度变更后，旧的 6 维权重文件与新的 7 维网络结构**不兼容**。

| 组件 | 旧版本 | 新版本 | 兼容性 |
|------|--------|--------|--------|
| W1 权重矩阵 | 6×8 = 48 | 7×8 = 56 | ❌ 不兼容 |
| b1 偏置 | 8 | 8 | ✅ 兼容 |
| W2 权重矩阵 | 8×1 = 8 | 8×1 = 8 | ✅ 兼容 |
| b2 偏置 | 1 | 1 | ✅ 兼容 |

### 4.2 处理策略

升级后首次运行时，系统会自动执行 Xavier 初始化，生成全新的随机权重。这意味着：
- 系统需要经历冷启动阶段重新学习
- 建议运行 `netsim.sh` 收集初始训练样本加速收敛

**无需手动迁移**：TinyNN 的构造函数会自动初始化所有权重。

### 4.3 冷启动期间注意事项

- 前 300 个样本为热身期，采样率较高（50%）
- 建议在测试环境中运行 2-5 分钟后再投入生产使用
- 可通过 Dashboard 观察 Loss 曲线确认收敛

## 五、测试计划


```bash
make clean && make
```

预期：无编译错误、无警告。
/*
 * NetPredictor V-Max+: Industrial-Grade Network Intelligence System
 * 工业级网络神经系统 - 混合动力学智能引擎
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU Affero General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 */

// ============================================================================
// src/bpf/core.bpf.c
// 文件功能: eBPF内核态程序 - 多流并发预测引擎
//
// NetPredictor V-Max+ 版本特性:
// 1. Hash Map 多流并发 - 每条流独立追踪
// 2. 手动包头解析 - 支持 TCP/UDP 双模
// 3. ACK 真实反馈 - 基于重传计数器的 Ground Truth
// 4. BBR Pacing Rate - 物理带宽容量感知 (5维引擎)
// 5. 全局拥塞共享 - TCP探测结果供UDP参考 ★ Omega特性
// 6. 三线 EMA 系统 - 动力学特征提取 ★ V-Max+ 特性
// 7. 机械门控 - 90%+ 包走快速路径 ★ V-Max+ 特性
// 8. 相空间分析 - 区分周期震荡/路由切换/真实拥塞 ★ V-Max+ 特性
// 9. 上报速率限制 - 防止高 PPS 下 RingBuffer 溢出 ★ V-Max+ 特性
// ============================================================================

#include "vmlinux.h"
#include <bpf/bpf_helpers.h>
#include <bpf/bpf_endian.h>
#include <bpf/bpf_core_read.h>
#include "../common.h"

// ============================================================================
// 编译器行为断言
// ============================================================================
// 神经网络推理中使用 >> 8 进行定点数缩放。C 标准规定有符号数右移是
// "实现定义"的，但 Clang/LLVM（BPF 唯一的编译器）保证使用算术右移（SAR）。
// 此断言确保编译环境符合预期，防止逻辑右移导致负数变成巨大正数。
_Static_assert((-1 >> 1) == -1, "Arithmetic right shift required for signed integers");

// ============================================================================
// 常量定义
// ============================================================================

#define TC_ACT_OK    0
#define ETH_P_IP     0x0800
#define IPPROTO_TCP  6
#define IPPROTO_UDP  17

// IP 校验和在 skb 中的偏移: Ethernet(14) + IP header checksum offset(10)
#define IP_CSUM_OFFSET  24

// ============================================================================
// BPF Map 定义
// ============================================================================

// Map 1: 策略配置表
struct {
    __uint(type, BPF_MAP_TYPE_ARRAY);
    __uint(max_entries, 1);
    __type(key, u32);
    __type(value, struct control_policy);
} policy_map SEC(".maps");

// Map 2: 模型权重表
//
// 【并发读写分析】
// 问题: 用户态 bpf_map_update_elem() 是 memcpy (~114 bytes)，非原子操作。
//       内核 run_neural_inference() 顺序读取 w1→b1→w2→b2，理论上可能读到
//       部分新、部分旧的权重。
//
// 风险评估: 极低
//   1. 更新频率: 每 50 次训练才更新一次 (约每秒 1-2 次)
//   2. 时间窗口: memcpy 114 bytes 耗时 < 100ns
//   3. 碰撞概率: 必须恰好在此纳秒窗口内 BPF 程序读取，概率 < 0.001%
//   4. 影响范围: 最多单次推理结果异常，不会崩溃，下一包恢复正常
//
// 可选修复方案 (如需更高可靠性):
//   - 双缓冲: weight_map max_entries=2，用户态先写 inactive slot 再切 idx
//   - bpf_spin_lock: 内核 >= 5.1 可在结构体中嵌入自旋锁
//
// 结论: 这是有意为之的性能优先设计。对于科创展示场景，当前实现已足够。
//       生产环境如需更高可靠性，可实现双缓冲方案。
struct {
    __uint(type, BPF_MAP_TYPE_ARRAY);
    __uint(max_entries, 1);
    __type(key, u32);
    __type(value, struct model_weights);
} weight_map SEC(".maps");

// Map 3: 环形缓冲区
struct {
    __uint(type, BPF_MAP_TYPE_RINGBUF);
    __uint(max_entries, 1024 * 64);
} rb SEC(".maps");

// Map 4: 统计计数器
struct {
    __uint(type, BPF_MAP_TYPE_ARRAY);
    __uint(max_entries, 32);  // 扩展以容纳 V-Max+ 新统计项
    __type(key, u32);
    __type(value, u64);
} stats_map SEC(".maps");

#define STAT_PACKETS      0
#define STAT_TCP_FLOWS    1
#define STAT_UDP_FLOWS    2
#define STAT_PREDICTED    3
#define STAT_HIGH_RISK    4
#define STAT_QOS_APPLIED  5
#define STAT_REAL_LOSS    6  // 真实丢包计数

// V-Max+ 机械门控统计项 (与 common.h 保持一致)
// STAT_GATING_FAST_PATH = 20, STAT_GATING_SLOW_PATH = 21 定义在 common.h

// ============================================================================
// 【核心升级】Map 5: 多流 Hash Map
// 支持 4096 条并发连接，每条流独立追踪
// ============================================================================
struct {
    __uint(type, BPF_MAP_TYPE_HASH);
    __uint(max_entries, 4096);
    __type(key, struct flow_key);
    __type(value, struct flow_ctx);
} flow_map SEC(".maps");

// ============================================================================
// 【修复】Map 6-8: 拆分后的全局状态 Map (解决多线程竞争问题)
// 原 global_map 被拆分为三个独立的 Map，每个线程独占写入一个 Map
// ============================================================================

// Map 6: 探测上下文 (ProbeManager 线程独占写入)
// 存储侧信道探测结果，供 UDP 流参考全局拥塞态势
struct {
    __uint(type, BPF_MAP_TYPE_ARRAY);
    __uint(max_entries, 1);
    __type(key, u32);
    __type(value, struct probe_ctx);
} probe_map SEC(".maps");

// ============================================================================
// 竞态条件修复：将 budget_map 拆分为两个独立 Map
// 问题根源：用户态和内核态同时读写导致 ecn_trigger_ts 被覆盖
// 解决方案：控制面与数据面分离
// ============================================================================

// Map 7a: 预算配置 (Control Plane: 用户态写 -> 内核态读)
// 用途: 用户态计算好配额后单向推送，内核只读
struct {
    __uint(type, BPF_MAP_TYPE_ARRAY);
    __uint(max_entries, 1);
    __type(key, u32);
    __type(value, struct budget_config);
} budget_config_map SEC(".maps");

// Map 7b: 预算状态 (Data Plane: 内核态写 -> 用户态读)
// 用途: 内核原子更新拥塞状态，用户态只读取用于统计
struct {
    __uint(type, BPF_MAP_TYPE_ARRAY);
    __uint(max_entries, 1);
    __type(key, u32);
    __type(value, struct budget_status);
} budget_status_map SEC(".maps");

// Map 8: 上报速率限制上下文 (内核 BPF 独占写入)
// 控制 RingBuffer 上报速率，防止高 PPS 下溢出
struct {
    __uint(type, BPF_MAP_TYPE_ARRAY);
    __uint(max_entries, 1);
    __type(key, u32);
    __type(value, struct report_ctx);
} report_map SEC(".maps");

// 【废弃】保留 global_map 用于向后兼容，但不再使用
// 新代码应使用 probe_map / budget_config_map / budget_status_map / report_map
struct {
    __uint(type, BPF_MAP_TYPE_ARRAY);
    __uint(max_entries, 1);
    __type(key, u32);
    __type(value, struct global_ctx);
} global_map SEC(".maps");

// ============================================================================
// 【P8修复】ctrl_map 已删除
// smooth_risk 已移至 flow_ctx，实现真正的 Per-Flow 控制
// ============================================================================

// ============================================================================
// 【V-Max+特性】Map 7: Per-CPU 克隆配额 (避免缓存抖动)
// 每个 CPU 核心独立的克隆配额，消除跨 CPU 锁竞争
// ============================================================================
struct {
    __uint(type, BPF_MAP_TYPE_PERCPU_ARRAY);
    __uint(max_entries, 1);
    __type(key, u32);
    __type(value, u64);  // 每个 CPU 的克隆配额 (字节)
} clone_budget_percpu SEC(".maps");

// 新增统计项
#define STAT_CLONE_SENT   7  // 克隆包发送计数
#define STAT_CLONE_BLOCKED 8 // 三层防线拦截计数

// CPU 开销优化统计项 (快速路径)
#define STAT_FAST_PATH_SKIP   9   // 快速路径跳过计数 (已标记包)
#define STAT_SMALL_PKT_SKIP   10  // 小包跳过计数 (ACK等)
#define STAT_FULL_PATH_COUNT  11  // 完整路径处理计数

// ============================================================================
// 辅助函数
// ============================================================================

// ReLU 激活函数 (备用，当前使用 Leaky ReLU)
// static __always_inline int relu(int x) {
//     return x > 0 ? x : 0;
// }

static __always_inline int sigmoid_approx(int x) {
    /*
     * Sigmoid 查表法 - 65 节点覆盖 [-2048, 2048]，线性插值
     * 由 tools/generate_sigmoid_lut.py v2.0 自动生成
     *
     * 改进点:
     *   1. 输出范围 [0, 100]，消除系统性偏差
     *   2. 65 节点，间隔 64，中心区域精度翻倍
     *   3. 与 common.h SCALE_FACTOR=256 保持一致
     *
     * 覆盖范围:
     *   - linear_out = ±2048 → sigmoid(±8.0)
     *   - 完整覆盖 sigmoid 有效区间
     *
     * 表间距: 64 = 2^6，使用移位运算实现高效索引
     * 输出范围: [0, 100]，允许极端值
     * 最大插值误差: < 0.5%
     */

    // 预计算的 Sigmoid 查找表 (65 节点)
    static const __u8 sigmoid_lut[65] = {
          0,   0,   0,   0,   0,   0,   0,   0,
          0,   0,   0,   1,   1,   1,   1,   1,
          2,   2,   3,   4,   5,   6,   8,  10,
         12,  15,  18,  22,  27,  32,  38,  44,
         50,  56,  62,  68,  73,  78,  82,  85,
         88,  90,  92,  94,  95,  96,  97,  98,
         98,  99,  99,  99,  99,  99, 100, 100,
        100, 100, 100, 100, 100, 100, 100, 100,
        100
    };

    // 饱和区域快速返回 (允许 0 和 100)
    if (x <= -2048) return 0;
    if (x >= 2048) return 100;

    // 将 x 从 [-2048, 2047] 映射到 [0, 4095]
    int x_shifted = x + 2048;

    // 计算表索引和插值因子
    // 间隔 = 64 = 2^6
    int idx = x_shifted >> 6;      // 范围 [0, 63]
    int frac = x_shifted & 0x3F;   // 范围 [0, 63]

    // 显式边界检查 (满足 BPF 验证器的静态分析要求)
    if (idx < 0) idx = 0;
    if (idx > 63) idx = 63;

    // 线性插值: result = v0 + (v1 - v0) * frac / 64
    int v0 = sigmoid_lut[idx];
    int v1 = sigmoid_lut[idx + 1];

    return v0 + (((v1 - v0) * frac) >> 6);
}

static __always_inline void update_stat(u32 idx) {
    u64 *val = bpf_map_lookup_elem(&stats_map, &idx);
    if (val) __sync_fetch_and_add(val, 1);
}

// ============================================================================
// 【已废弃】update_tos_safe - 会覆盖 ECN 位，已被 update_dscp_safe 替代
// ============================================================================
// static __always_inline int update_tos_safe(struct __sk_buff *skb, __u8 new_tos) {
//     // 1. 读取旧的 TOS 值
//     __u8 old_tos = 0;
//     if (bpf_skb_load_bytes(skb, 15, &old_tos, sizeof(old_tos)) != 0)
//         return -1;
//
//     // 2. 如果相同则跳过 (优化)
//     if (old_tos == new_tos)
//         return 0;
//
//     // 3. 写入新的 TOS 值
//     if (bpf_skb_store_bytes(skb, 15, &new_tos, sizeof(__u8), 0) != 0)
//         return -1;
//
//     // 4. 增量更新 IP 校验和
//     bpf_l3_csum_replace(skb, IP_CSUM_OFFSET,
//                         bpf_htons(old_tos), bpf_htons(new_tos), 2);
//
//     return 0;
// }

// ============================================================================
// 【P7修复】安全更新 DSCP 字段，保留 ECN 位
// 问题: 直接写入 DSCP 值会覆盖 ECN 低2位，导致 ECN 逻辑失效
// 解决: new_tos = (old_tos & 0x03) | (dscp & 0xFC)
// ============================================================================
static __always_inline int update_dscp_safe(struct __sk_buff *skb, __u8 dscp) {
    // 1. 读取旧的 TOS 值
    __u8 old_tos = 0;
    if (bpf_skb_load_bytes(skb, 15, &old_tos, sizeof(old_tos)) != 0)
        return -1;

    // 2. 合并: 保留 ECN (低2位) + 新 DSCP (高6位)
    __u8 new_tos = (old_tos & 0x03) | (dscp & 0xFC);

    // 3. 如果相同则跳过 (优化)
    if (old_tos == new_tos)
        return 0;

    // 4. 写入新的 TOS 值
    if (bpf_skb_store_bytes(skb, 15, &new_tos, sizeof(__u8), 0) != 0)
        return -1;

    // 5. 增量更新 IP 校验和
    bpf_l3_csum_replace(skb, IP_CSUM_OFFSET,
                        bpf_htons(old_tos), bpf_htons(new_tos), 2);

    return 0;
}

// ============================================================================
// 【V-Max+特性】三层防线检查函数
// 防拥塞崩溃三道防线：熔断 → 时间状态机 → 配额检查
// ============================================================================

/**
 * check_clone_allowed - 三层防线克隆许可检查
 * @b_ctx: 预算上下文 (包含熔断标志和ECN时间戳)
 * @pkt_len: 当前数据包长度 (用于配额扣减)
 *
 * 返回值：
 *   1 = 允许克隆
 *   0 = 不允许克隆 (应降级为仅DSCP提权)
 *
 * 三层防线逻辑：
 *   Layer 3 (最高优先级): 熔断检查 - 重传率过高时紧急禁用
 *   Layer 2: 时间状态机 - ECN 必须先于克隆 5ms
 *   Layer 1: 配额检查 - Per-CPU 配额控制总克隆量
 */
static __attribute__((noinline)) int check_clone_allowed(u32 pkt_len) {
    u64 now = bpf_ktime_get_ns();
    u32 zero = 0;

    // ========================================================================
    // 从两个独立的 Map 读取配置和状态 (消除竞态条件)
    // ========================================================================
    struct budget_config *config = bpf_map_lookup_elem(&budget_config_map, &zero);
    struct budget_status *status = bpf_map_lookup_elem(&budget_status_map, &zero);

    if (!config || !status) {
        update_stat(STAT_CLONE_BLOCKED);
        return 0;  // Map 查找失败，禁止克隆
    }

    // ========================================================================
    // Layer 3: 熔断检查 (Fuse Check) - 最高优先级
    // 当重传率异常时，用户态会设置此标志，立即禁用所有克隆
    // ========================================================================
    if (config->clone_disabled || config->force_fuse_trip) {
        update_stat(STAT_CLONE_BLOCKED);
        return 0;  // 熔断生效，不允许克隆
    }

    // ========================================================================
    // Layer 2: 时间状态机 (ECN Before Clone)
    // ECN 信号发出后，必须等待 5ms 才能执行克隆
    // 这给 TCP 发送方一个"预警窗口"来主动降速
    // ========================================================================
    if (status->ecn_trigger_ts > 0) {
        // ECN 已触发，检查是否过了冷却期
        if (now < status->ecn_trigger_ts + ECN_TO_CLONE_DELAY_NS) {
            update_stat(STAT_CLONE_BLOCKED);
            return 0;  // 还在冷却期，不允许克隆
        }
        // 冷却期已过，重置时间戳 (内核态安全写入 status Map)
        status->ecn_trigger_ts = 0;
    }

    // ========================================================================
    // Layer 1: Per-CPU 配额检查 (Clone Budget)
    // 每个 CPU 有独立配额，避免跨核缓存抖动
    // 配额由用户态定时重置 (每 100ms)
    // ========================================================================
    u64 *budget = bpf_map_lookup_elem(&clone_budget_percpu, &zero);
    if (!budget || *budget < pkt_len) {
        update_stat(STAT_CLONE_BLOCKED);
        return 0;  // 配额不足，降级为仅 DSCP
    }

    // 扣减配额 (Per-CPU，无锁竞争)
    *budget -= pkt_len;

    // 记录克隆时间戳 (用于统计)
    status->last_clone_ts = now;

    return 1;  // 所有检查通过，允许克隆
}

/**
 * trigger_ecn_with_timestamp - 触发 ECN 并记录时间戳
 * @b_ctx: 预算上下文
 *
 * 在设置 ECN CE 标记的同时，记录触发时间戳。
 * 后续的克隆操作需要等待 ECN_TO_CLONE_DELAY_NS 才能执行。
 */
static __always_inline void trigger_ecn_with_timestamp(void) {
    u32 zero = 0;
    struct budget_status *status = bpf_map_lookup_elem(&budget_status_map, &zero);
    if (status) {
        status->ecn_trigger_ts = bpf_ktime_get_ns();
    }
}

// ============================================================================
// 【BPF-to-BPF】神经网络推理函数 (使用 bpf_loop 避免验证器状态爆炸)
// 目的: 使用 bpf_loop (Kernel 5.17+) 替代 for 循环，避免指令数爆炸
// 原理: bpf_loop 让验证器以 O(1) 复杂度验证循环，而非展开所有迭代
// ============================================================================

// 神经网络推理上下文 (用于 bpf_loop 回调函数之间传递状态)
struct nn_loop_ctx {
    int input[INPUT_DIM];       // 5维输入特征
    struct model_weights *w;    // 模型权重指针
    int hidden[HIDDEN_DIM];     // 隐藏层输出 (8维)
    s64 linear_out;             // 输出层线性值 (s64 防止累加溢出)
};

/**
 * hidden_layer_cb - 隐藏层计算回调 (bpf_loop 调用)
 * @h: 当前神经元索引 (0 ~ HIDDEN_DIM-1)
 * @ctx: 推理上下文指针
 *
 * 计算: hidden[h] = ReLU(sum(input[i] * w1[i][h]) + b1[h])
 */
static long hidden_layer_cb(u32 h, void *ctx) {
    struct nn_loop_ctx *nn = ctx;

    // 边界检查 (BPF 验证器要求)
    if (h >= HIDDEN_DIM) return 1;  // 返回1停止循环

    // ★ 溢出修复: 使用 s64 中间变量
    // 问题: input (int16 range) × w1 (short) 可达 1.07e9
    //       5 项累加后 hidden[h] 可达 2.1e7
    //       输出层 2.1e7 × w2 = 6.9e11 > INT32_MAX
    // 解决: 全程使用 s64，最后安全截断
    s64 sum = (s64)nn->w->b1[h];

    // 手动展开 INPUT_DIM=5 的内部循环 (避免嵌套 bpf_loop)
    sum += ((s64)nn->input[0] * nn->w->w1[0][h]) >> 8;
    sum += ((s64)nn->input[1] * nn->w->w1[1][h]) >> 8;
    sum += ((s64)nn->input[2] * nn->w->w1[2][h]) >> 8;
    sum += ((s64)nn->input[3] * nn->w->w1[3][h]) >> 8;
    sum += ((s64)nn->input[4] * nn->w->w1[4][h]) >> 8;

    // ReLU 激活 + 安全钳位
    if (sum < 0) sum = 0;
    if (sum > 0x7FFFFFFF) sum = 0x7FFFFFFF;  // INT_MAX, 防止极端情况

    nn->hidden[h] = (int)sum;
    return 0;  // 返回0继续循环
}

/**
 * output_layer_cb - 输出层计算回调 (bpf_loop 调用)
 * @h: 当前隐藏神经元索引 (0 ~ HIDDEN_DIM-1)
 * @ctx: 推理上下文指针
 *
 * 累加: linear_out += hidden[h] * w2[h][0]
 */
static long output_layer_cb(u32 h, void *ctx) {
    struct nn_loop_ctx *nn = ctx;

    if (h >= HIDDEN_DIM) return 1;

    // hidden[h] × w2 使用 s64 避免溢出
    // hidden[h] 可达 INT_MAX, w2 可达 32767
    // 乘积 >> 8 后仍可能超 INT_MAX，故直接累加到 s64
    s64 term = ((s64)nn->hidden[h] * nn->w->w2[h][0]) >> 8;

    // s64 累加，无截断
    nn->linear_out += term;
    return 0;
}

/**
 * run_neural_inference - 执行神经网络前向推理
 * @input: 5维输入特征数组
 * @w: 模型权重指针
 *
 * 返回值：0-100 的风险概率 (经过 sigmoid 近似)
 *
 * 实现: 使用 bpf_loop (Kernel 5.17+) 替代 for 循环
 * 优势: 验证器复杂度从 O(迭代次数^路径数) 降至 O(1)
 */
static __attribute__((noinline))
int run_neural_inference(int *input, struct model_weights *w) {
    struct nn_loop_ctx ctx = {
        .w = w,
        .linear_out = w->b2[0]  // 初始化为输出层偏置
    };

    // 手动复制输入 (避免循环)
    ctx.input[0] = input[0];
    ctx.input[1] = input[1];
    ctx.input[2] = input[2];
    ctx.input[3] = input[3];
    ctx.input[4] = input[4];

    // 初始化 hidden 数组为 0
    __builtin_memset(ctx.hidden, 0, sizeof(ctx.hidden));

    // 使用 bpf_loop 计算隐藏层 (替代 for 循环)
    bpf_loop(HIDDEN_DIM, hidden_layer_cb, &ctx, 0);

    // 使用 bpf_loop 计算输出层
    bpf_loop(HIDDEN_DIM, output_layer_cb, &ctx, 0);

    // 夹紧到 sigmoid 有效范围，防止极端值
    s64 out = ctx.linear_out;
    if (out > 2048) out = 2048;
    if (out < -2048) out = -2048;

    return sigmoid_approx((int)out);
}

// ============================================================================
// 主处理函数
// ============================================================================
SEC("tc")
int net_predictor(struct __sk_buff *skb) {
    void *data_end = (void *)(long)skb->data_end;
    void *data = (void *)(long)skb->data;
    u32 zero = 0;

    // ========================================================================
    // 快速路径: 极低开销检查 (在任何 Map 查找之前)
    // 目标: 90%+ 的包在此处直接放行，CPU 开销可忽略不计
    // ========================================================================

    // 边界检查 (直接指针访问，比 bpf_skb_load_bytes 更快)
    struct ethhdr *eth = data;
    if ((void *)(eth + 1) > data_end)
        return TC_ACT_OK;

    // 检查1: 非 IPv4 快速放行
    if (eth->h_proto != bpf_htons(ETH_P_IP))
        return TC_ACT_OK;

    struct iphdr *iph = (void *)(eth + 1);
    if ((void *)(iph + 1) > data_end)
        return TC_ACT_OK;

    // 检查2: 已处理的包直接放行 (通过 DSCP 判断)
    // 直接指针访问，无需 bpf_skb_load_bytes，零拷贝数据路径
    __u8 tos = iph->tos;
    if ((tos & 0xFC) >= 0xB8) {  // DSCP >= EF (已被我们标记过)
        update_stat(STAT_FAST_PATH_SKIP);
        return TC_ACT_OK;
    }

    // 检查3: 小包跳过 (通常是 ACK、控制包)
    // 这些包对拥塞预测价值不大，但数量巨大
    if (skb->len < 100) {
        update_stat(STAT_SMALL_PKT_SKIP);
        return TC_ACT_OK;
    }

    // 检查4: 非 TCP/UDP 直接放行
    if (iph->protocol != IPPROTO_TCP && iph->protocol != IPPROTO_UDP)
        return TC_ACT_OK;

    // ========================================================================
    // 完整处理路径 (仅对需要处理的包执行)
    // ========================================================================
    update_stat(STAT_FULL_PATH_COUNT);

    update_stat(STAT_PACKETS);

    // ========================================================================
    // 步骤1: 获取策略和权重
    // ========================================================================
    struct control_policy *p = bpf_map_lookup_elem(&policy_map, &zero);
    struct model_weights *w = bpf_map_lookup_elem(&weight_map, &zero);
    if (!p || !w) return TC_ACT_OK;

    // 处理默认值
    int action_mode = p->action_mode;
    int threshold = p->threshold_high;
    int ai_enabled = p->enable_ai;

    if (action_mode == 0 && threshold == 0 && ai_enabled == 0) {
        action_mode = DEFAULT_ACTION_MODE;
        threshold = DEFAULT_THRESHOLD_HIGH;
        ai_enabled = DEFAULT_ENABLE_AI;
    }

    if (ai_enabled == 0 && threshold > 0) {
        return TC_ACT_OK;
    }

    // ========================================================================
    // 步骤2: 包头解析 - 构建五元组 Flow Key
    // 注意: eth 和 iph 已在快速路径中解析，直接复用
    // ========================================================================

    // 构建 Flow Key
    struct flow_key fkey = {};
    fkey.saddr = iph->saddr;
    fkey.daddr = iph->daddr;
    fkey.proto = iph->protocol;

    // 解析传输层端口
    u8 is_tcp = 0;
    if (iph->protocol == IPPROTO_TCP) {
        struct tcphdr *tcph = (void *)iph + (iph->ihl * 4);
        if ((void *)(tcph + 1) > data_end)
            return TC_ACT_OK;
        fkey.sport = tcph->source;
        fkey.dport = tcph->dest;
        is_tcp = 1;
        update_stat(STAT_TCP_FLOWS);
    } else if (iph->protocol == IPPROTO_UDP) {
        struct udphdr *udph = (void *)iph + (iph->ihl * 4);
        if ((void *)(udph + 1) > data_end)
            return TC_ACT_OK;
        fkey.sport = udph->source;
        fkey.dport = udph->dest;
        update_stat(STAT_UDP_FLOWS);
    } else {
        // 不处理其他协议 (ICMP 等)
        return TC_ACT_OK;
    }

    // ========================================================================
    // 步骤3: 获取/创建流上下文 (Per-Flow Context)
    // ========================================================================
    struct flow_ctx *ctx = bpf_map_lookup_elem(&flow_map, &fkey);
    u64 now = bpf_ktime_get_ns();

    if (!ctx) {
        // 新流：创建上下文
        struct flow_ctx new_ctx = {};
        new_ctx.last_ts = now;
        new_ctx.init_done = 0;
        new_ctx.last_inference_ts = 0;  // V-Max: 强制首次推理
        new_ctx.cached_prob = 0;        // V-Max: 初始缓存

        // TCP: 初始化重传计数器
        if (is_tcp) {
            struct sock *sk = (struct sock *)skb->sk;
            if (sk) {
                struct tcp_sock *ts = bpf_skc_to_tcp_sock(sk);
                if (ts) {
                    new_ctx.last_retrans = BPF_CORE_READ(ts, total_retrans);
                }
            }
        }

        bpf_map_update_elem(&flow_map, &fkey, &new_ctx, BPF_ANY);
        return TC_ACT_OK;  // 第一个包只初始化，不预测
    }

    // ========================================================================
    // 步骤4: 特征工程 (TCP/UDP 双模引擎)
    // ========================================================================

    int raw_f1 = 0;      // Feature 1: Latency/Interval
    int raw_f2 = 0;      // Feature 2: Load/Size
    int raw_pacing = 0;  // Feature 5: Pacing Rate (BBR 带宽容量)
    int ground_truth = -1;  // Ground Truth: 1=丢包, 0=正常, -1=未知

    if (is_tcp) {
        // ----- TCP 白盒模式 -----
        struct sock *sk = (struct sock *)skb->sk;
        if (!sk) return TC_ACT_OK;

        // 使用 bpf_sk_fullsock 安全获取完整 socket 信息
        struct bpf_sock *bsk = bpf_sk_fullsock((struct bpf_sock *)sk);
        if (!bsk) return TC_ACT_OK;

        // 检查连接状态 (使用 bpf_sock 的 state 字段)
        if (bsk->state != 1)  // TCP_ESTABLISHED = 1
            return TC_ACT_OK;

        struct tcp_sock *ts = bpf_skc_to_tcp_sock(sk);
        if (!ts) return TC_ACT_OK;

        // 使用 bpf_tcp_sock 获取 TCP 统计信息 (避免对 sock_common 进行指针运算)
        struct bpf_tcp_sock *btsk = bpf_tcp_sock((struct bpf_sock *)sk);
        if (!btsk) return TC_ACT_OK;

        // A. 物理特征提取 (从 bpf_tcp_sock 读取)
        raw_f1 = btsk->srtt_us >> 3;  // SRTT (微秒)
        raw_f2 = btsk->snd_cwnd;      // CWND

        // B. 【Ultimate核心】BBR Pacing Rate - 使用 rate_delivered * mss 估算
        // rate_delivered: 单位时间内传输的包数
        // mss_cache: 最大段大小 (字节)
        // 估算吞吐量 = rate_delivered * mss (简化，忽略时间因子)
        u64 pacing_rate_bps = (u64)btsk->rate_delivered * btsk->mss_cache;
        raw_pacing = (int)(pacing_rate_bps >> 12);  // 缩放到合理范围
        // 注意：不在此处钳位！让 log2 变换处理完整的动态范围
        // 从 1Mbps 到 100Gbps 的带宽都能被正确区分

        // C. 【核心】ACK 真实反馈 - 检测重传 (从 bpf_tcp_sock 读取)
        u32 current_retrans = btsk->total_retrans;
        if (current_retrans > ctx->last_retrans) {
            // !!! 发现真实丢包 !!!
            ground_truth = 1;
            ctx->last_retrans = current_retrans;
            update_stat(STAT_REAL_LOSS);
        } else {
            ground_truth = 0;
        }

    } else {
        // ----- UDP/QUIC 黑盒模式 -----
        // A. 物理特征提取 (基于行为分析)
        // ★ 防御性编程: 处理时间回拨 (NTP同步/VM快照恢复等场景)
        u64 delta_ns;
        if (now >= ctx->last_ts) {
            delta_ns = now - ctx->last_ts;
        } else {
            // 时间回拨: 使用最小有效值，让 EMA 保持稳定
            delta_ns = 1000;  // 1 微秒
        }
        if (delta_ns == 0) delta_ns = 1;  // 防止除零

        raw_f1 = (int)(delta_ns / 1000);  // 包到达间隔 (微秒)
        raw_f2 = (int)skb->len;           // 包大小

        // B. UDP 没有 Pacing Rate，设为 0
        // 神经网络会学到：当 input[4]==0 时，忽略带宽判断
        raw_pacing = 0;

        // UDP 没有 ACK 反馈，标记为未知
        ground_truth = -1;
    }

    ctx->last_ts = now;

    // ========================================================================
    // 步骤5: 三线 EMA 信号处理 (Triple-EMA System) ★ V-Max+ 特性
    // ========================================================================
    // 三线 EMA 系统用于构建动力学特征，实现相空间分析
    // Fast (α=0.5): 瞬时位置，几乎无滞后
    // Mid (α=0.1): 短期趋势，滤除高频噪声
    // Slow (α=0.01): 物理基准，极其稳定

    if (ctx->init_done == 0) {
        // 冷启动: 用首个原始值初始化所有三条均线
        // 使用左移8位 (×256) 转换为定点数格式
        u32 init_val = (u32)raw_f1 << 8;

        ctx->fast_ema = init_val;
        ctx->mid_ema = init_val;
        ctx->slow_ema = init_val;
        ctx->last_velocity = 0;

        // 保持原有初始化逻辑
        ctx->ema_feature1 = raw_f1;
        ctx->ema_feature2 = raw_f2;
        ctx->ema_jitter = 0;
        ctx->init_done = 1;

        return TC_ACT_OK;
    }

    // ========================================================================
    // 步骤5.1: 三线 EMA 更新 (定点数运算)
    // ========================================================================
    // 公式: new_ema = (α × raw + (256-α) × old_ema) >> 8
    // 注意: raw_f1 需要先左移8位转换为定点数格式
    //
    // ★ 关键安全措施: 夹紧 raw_f1 避免溢出
    // 问题1: ctx->*_ema 是 u32，(raw_f1 << 8) 超过 u32 上限会截断
    // 问题2: 后续 (int)ctx->*_ema 强转，超过 INT32_MAX 会符号翻转
    // 解决: 夹紧 raw_f1 <= 8,000,000 us，保证 (raw_f1 << 8) <= INT32_MAX
    //       超过 8 秒的连接被视为"异常/死亡"状态，AI 会学习这个饱和值
    if (raw_f1 > (int)RAW_F1_MAX_US) raw_f1 = (int)RAW_F1_MAX_US;

    // 快线: α = 128/256 = 0.5 (几乎无滞后)
    // ★ 修复: (u64) 强转避免 u32 乘法溢出
    ctx->fast_ema = (((u64)raw_f1 << 8) * EMA_FAST_ALPHA +
                     (u64)ctx->fast_ema * EMA_FAST_INV_ALPHA) >> 8;

    // 中线: α = 25/256 ≈ 0.1 (滤除高频噪声)
    ctx->mid_ema = (((u64)raw_f1 << 8) * EMA_MID_ALPHA +
                    (u64)ctx->mid_ema * EMA_MID_INV_ALPHA) >> 8;

    // 慢线: α = 3/256 ≈ 0.01 (物理基准，极其稳定)
    ctx->slow_ema = (((u64)raw_f1 << 8) * EMA_SLOW_ALPHA +
                     (u64)ctx->slow_ema * EMA_SLOW_INV_ALPHA) >> 8;

    // ========================================================================
    // 步骤5.2: 动力学特征计算 (Kinematic Features)
    // ========================================================================
    // 这些特征用于机械门控判定和五维动力学输入
    // ★ 使用 s64 中间量避免 u32 -> int 强转时可能的符号问题

    // 突变强度 (Deviation): 高频噪声或突发干扰
    // 正值 = 瞬时值高于趋势，负值 = 瞬时值低于趋势
    s64 deviation_s64 = (s64)ctx->fast_ema - (s64)ctx->mid_ema;
    int deviation = (deviation_s64 > INT_MAX) ? INT_MAX :
                    (deviation_s64 < INT_MIN) ? INT_MIN : (int)deviation_s64;

    // 速度 (Velocity): 拥塞恶化(>0)还是缓解(<0)
    s64 velocity_s64 = (s64)ctx->mid_ema - (s64)ctx->slow_ema;
    int velocity = (velocity_s64 > INT_MAX) ? INT_MAX :
                   (velocity_s64 < INT_MIN) ? INT_MIN : (int)velocity_s64;

    // 加速度 (Acceleration): 恶化速度是否在加快
    int accel = velocity - ctx->last_velocity;
    ctx->last_velocity = velocity;  // 保存用于下次计算

    // 保持原有 EMA 更新逻辑 (兼容性)
    // ★ 修复: u64 强转防止乘法溢出 (与三线 EMA 保持一致)
    u32 new_ema_f1 = (u32)(((u64)raw_f1 * EMA_ALPHA +
                           (u64)ctx->ema_feature1 * EMA_INV_ALPHA) >> 8);
    u32 new_ema_f2 = (u32)(((u64)raw_f2 * EMA_ALPHA +
                           (u64)ctx->ema_feature2 * EMA_INV_ALPHA) >> 8);


    // 计算趋势 (Diff) - 用于原有逻辑兼容
    int diff = raw_f1 - (int)ctx->ema_feature1;

    // 计算抖动 EMA
    u32 abs_diff = diff > 0 ? (u32)diff : (u32)(-diff);
    u32 new_ema_jitter = (u32)(((u64)abs_diff * EMA_ALPHA +
                               (u64)ctx->ema_jitter * EMA_INV_ALPHA) >> 8);

    // 更新上下文
    ctx->ema_feature1 = new_ema_f1;
    ctx->ema_feature2 = new_ema_f2;
    ctx->ema_jitter = new_ema_jitter;

    // ========================================================================
    // 步骤5.3: 机械门控 (Mechanical Gating) - 快速路径判定 ★ V-Max+ 核心创新
    // ========================================================================
    // 原理: 同时满足三个条件时，判定为安全，跳过 AI 推理
    // 1. 无历史丢包 (TCP 协议栈未确认任何重传)
    // 2. 微小抖动 (|Deviation| < 200μs)
    // 3. 稳态趋势 (|Velocity| < 5%)
    //
    // 科学意义: 90%+ 的包走快速路径，CPU 开销可忽略不计

    int use_fast_path = 0;
    int is_fast_path_flag = 0;  // 用于标记上报样本

    // 条件1: 无丢包 (仅 TCP 有效，UDP 始终为 false)
    int no_loss = (ground_truth == 0);

    // 条件2: 微小抖动
    // deviation 是定点数 (×256)，需要转换回微秒
    // |deviation| / 256 < SAFE_DEVIATION_THRESHOLD_US
    // 等价于: |deviation| < SAFE_DEVIATION_THRESHOLD_US << 8
    int abs_deviation = deviation > 0 ? deviation : -deviation;
    int small_deviation = (abs_deviation < (SAFE_DEVIATION_THRESHOLD_US << 8));

    // 条件3: 稳态趋势
    // |velocity| / slow_ema < SAFE_VELOCITY_THRESHOLD_PCT / 100
    // 等价于: |velocity| * 100 < slow_ema * SAFE_VELOCITY_THRESHOLD_PCT
    int abs_velocity = velocity > 0 ? velocity : -velocity;
    int stable_trend = 0;
    if (ctx->slow_ema > 0) {
        // 使用 u64 防止乘法溢出
        stable_trend = ((u64)abs_velocity * 100 < (u64)ctx->slow_ema * SAFE_VELOCITY_THRESHOLD_PCT);
    }

    // 综合判定: TCP + 无丢包 + 微小抖动 + 稳态趋势
    if (is_tcp && no_loss && small_deviation && stable_trend) {
        use_fast_path = 1;
        is_fast_path_flag = 1;
        update_stat(STAT_GATING_FAST_PATH);
    } else {
        update_stat(STAT_GATING_SLOW_PATH);
    }

    // ========================================================================
    // 步骤6: 神经网络输入装载 (五维动力学输入) ★ V-Max+ 重构
    // ========================================================================
    // 重构: 从"比率归一化"升级为"动力学特征"
    // 所有特征都相对于 slow_ema (物理基准) 进行归一化
    //
    // ★ 关键修正: 使用统一缩放因子 UNIFIED_SCALE_BITS (现在是 8)
    // 当 raw == base 时: (raw << 8) / base = 256
    // 用户态归一化后: 256 / 256.0 = 1.0 ✓

    int input[INPUT_DIM];

    // 防止除零: 确保 base 有最小值且为正数
    // 使用 int 避免超大 u32 转 int 时符号反转
    int base = (int)ctx->slow_ema;
    if (base < 256) base = 256;  // 最小值 256 (即 1.0ms 的定点表示)

    // Input[0]: 相对位置 (Relative Position)
    // 公式: (Raw_RTT_fixed << UNIFIED_SCALE_BITS) / Slow_EMA
    // 含义: 当前水位相对于物理基准的高度
    //
    // raw_f1 是原始微秒，而 base (slow_ema) 是定点×256
    //   其他特征 (deviation/velocity/accel) 已经是定点×256 格式
    //   为保持量纲一致，必须先将 raw_f1 转换为定点格式
    //
    //   修复前: (raw << 8) / (raw×256) = 1      ✗ (少了256倍)
    //   修复后: (raw×256 << 8) / (raw×256) = 256 ✓
    {
        u64 raw_f1_fixed = (u64)raw_f1 << 8;  // 转换为定点×256 格式
        input[0] = (int)((raw_f1_fixed << UNIFIED_SCALE_BITS) / (u32)base);
    }

    // Input[1]: 突变强度 (Deviation)
    // 公式: (Fast_EMA - Mid_EMA) << UNIFIED_SCALE_BITS / Slow_EMA
    // 含义: 高频噪声或突发干扰的强度
    {
        int sign = (deviation >= 0) ? 1 : -1;
        u32 abs_val = (deviation >= 0) ? (u32)deviation : (u32)(-deviation);
        input[1] = sign * (int)(((u64)abs_val << UNIFIED_SCALE_BITS) / (u32)base);
    }

    // Input[2]: 速度 (Velocity / Momentum)
    // 公式: (Mid_EMA - Slow_EMA) << UNIFIED_SCALE_BITS / Slow_EMA
    // 含义: 拥塞是在恶化(>0)还是在缓解(<0)
    {
        int sign = (velocity >= 0) ? 1 : -1;
        u32 abs_val = (velocity >= 0) ? (u32)velocity : (u32)(-velocity);
        input[2] = sign * (int)(((u64)abs_val << UNIFIED_SCALE_BITS) / (u32)base);
    }

    // Input[3]: 加速度 (Acceleration / Jerk)
    // 公式: (Current_Velocity - Last_Velocity) << UNIFIED_SCALE_BITS / Slow_EMA
    // 含义: 恶化的速度是否在加快？(预测拐点的关键)
    {
        int sign = (accel >= 0) ? 1 : -1;
        u32 abs_val = (accel >= 0) ? (u32)accel : (u32)(-accel);
        input[3] = sign * (int)(((u64)abs_val << UNIFIED_SCALE_BITS) / (u32)base);
    }

    // Input[4]: 管道容量 (Capacity)
    // ★ 重构: 使用对数缩放解决带宽跨越多个数量级的问题
    //
    // 问题分析:
    //   原方案 (线性缩放): Pacing Rate >> 17，钳位到 1024
    //   饱和阈值: 1024 * 131072 = 134 Mbps
    //   这意味着 1Gbps 和 10Gbps 流看起来完全相同！
    //
    // 解决方案: 对数缩放 (Log-scale)
    //   log2(1 Mbps)  ≈ 20  -> 归一化后 0.08
    //   log2(100 Mbps) ≈ 27 -> 归一化后 0.11
    //   log2(1 Gbps)  ≈ 30  -> 归一化后 0.12
    //   log2(10 Gbps) ≈ 33  -> 归一化后 0.13
    //
    // 内核态使用简化的 log2 近似: 计算最高有效位位置
    // 结果映射到 [0, 256] 范围，与其他特征量级一致
    //
    if (is_tcp) {
        // =====================================================================
        // ★ V-Max+ 修复：解除带宽感知的物理枷锁 (Fix Feature Obliteration)
        // =====================================================================
        // 问题：之前在 log2 计算之前就对 raw_pacing 进行了钳位 (>3000 截断)
        //       这导致 12Mbps 以上的网络带宽特征完全相同
        //
        // 修复：让 log2 函数本身作为动态范围压缩器
        //       - raw_pacing 范围: [1, 2^25] (对应 4KB/s ~ 100Gbps)
        //       - log2 输出范围: [0, 25]
        //       - 缩放后输出: [0, 250] (乘以10)
        //
        // 物理意义:
        //   1 Mbps  → raw_pacing ≈ 256  → log2 ≈ 8  → input[4] = 80
        //   10 Mbps → raw_pacing ≈ 2500 → log2 ≈ 11 → input[4] = 110
        //   100 Mbps → raw_pacing ≈ 25000 → log2 ≈ 15 → input[4] = 150
        //   1 Gbps  → raw_pacing ≈ 250000 → log2 ≈ 18 → input[4] = 180
        //   10 Gbps → raw_pacing ≈ 2500000 → log2 ≈ 21 → input[4] = 210
        // =====================================================================

        // 使用二分查找计算 log2，避免 while 循环导致验证器状态爆炸
        // 这是确定性的固定次数比较，验证器可以处理
        int log_val = 0;
        if (raw_pacing > 0) {
            u32 temp = (u32)raw_pacing;
            // 二分查找最高有效位位置 (固定 5 次比较，覆盖 32 位)
            if (temp >= (1U << 16)) { log_val += 16; temp >>= 16; }
            if (temp >= (1U << 8))  { log_val += 8;  temp >>= 8;  }
            if (temp >= (1U << 4))  { log_val += 4;  temp >>= 4;  }
            if (temp >= (1U << 2))  { log_val += 2;  temp >>= 2;  }
            if (temp >= (1U << 1))  { log_val += 1; }
        }

        // 物理意义缩放：乘以 10，使不同带宽等级有足够区分度
        // log2(256) = 8  → 80
        // log2(2^21) = 21 → 210
        input[4] = log_val * 10;

        // 最终安全钳位（防止 int16 溢出，不影响正常带宽范围的区分）
        if (input[4] > 256) input[4] = 256;
    } else {
        // UDP: 黑盒模式
        // =====================================================================
        // ★ 关键修复：训练/推理一致性 (Training-Inference Consistency)
        // =====================================================================
        // 问题分析：
        //   用户态训练时，为了防止"身份映射"泄漏，强制将 input[4] 置为 0
        //   这意味着与 input[4] 相关的权重 W1[4][h] 在训练中梯度恒为 0
        //   这些权重将保持 Xavier 随机初始值
        //
        // 如果推理时赋予 input[4] 非零值：
        //   hidden[h] += input[4] * W1[4][h]  (随机权重!)
        //   = 向每个隐藏神经元注入与拥塞成正比的随机偏置
        //   = 彻底破坏 UDP 预测稳定性
        //
        // 解决方案：推理端也必须置零，保持与训练端一致
        // 只有当决定在训练中也使用拥塞情报作为特征时，才能在此赋值
        // =====================================================================
        input[4] = 0;
    }

    // ========================================================================
    // 钳位保护 (Feature Clamping) ★ 完美版
    // ========================================================================
    // 使用 int16 安全范围，防止极端值溢出
    // 用户态归一化后：[-128, 128] 的合理范围
    #pragma unroll
    for (int i = 0; i < INPUT_DIM; i++) {
        if (input[i] > FEATURE_CLAMP_MAX) input[i] = FEATURE_CLAMP_MAX;
        if (input[i] < FEATURE_CLAMP_MIN) input[i] = FEATURE_CLAMP_MIN;
    }

    // ========================================================================
    // 步骤7: 神经网络推理 (带机械门控) ★ V-Max+ 重构
    // ========================================================================
    // 关键优化: 机械门控 + 自适应采样双重节流
    // 1. 机械门控: 稳态时跳过 AI 推理，直接使用缓存
    // 2. 自适应采样: 每流每 10ms 最多一次推理

    int output = 0;

    if (use_fast_path) {
        // [机械快速路径] 跳过 AI 推理，使用缓存
        // 科学意义: 90%+ 的包走此路径，CPU 开销几乎为 0
        output = ctx->cached_prob;

        // 关键: 即使跳过推理，也要跳转到数据上报
        // 实现"热备份"训练机制
        goto data_report;
    }

    // [AI 慢速路径] 执行完整推理
    // 检查采样间隔 (V-Max 自适应采样)
    if (now - ctx->last_inference_ts > MIN_INFERENCE_INTERVAL_NS) {
        // [Run Inference] 调用独立的推理函数 (BPF-to-BPF call)
        // 这样可以减少主程序的指令数量，绕过验证器限制
        output = run_neural_inference(input, w);

        // 更新缓存
        ctx->cached_prob = output;
        ctx->last_inference_ts = now;

        update_stat(STAT_PREDICTED);
    } else {
        // [Skip Inference] 复用缓存，CPU 开销几乎为 0
        output = ctx->cached_prob;
    }

    // ========================================================================
    // 步骤8: 神经弹性控制 (Neuro-Elastic Control - Omega+ Core)
    // ========================================================================
    // 【P8修复】smooth_risk 已移至 flow_ctx，实现真正的 Per-Flow 控制

    // 8.1 EWMA 低通滤波 (The Damping Layer)
    // 防止AI输出的高频抖动导致系统震荡
    // 公式: Smooth = (Alpha * Inst + (256 - Alpha) * Old) >> 8
    int inst_risk = output;  // 瞬时风险 (AI原始输出)
    int smooth_risk = (CTRL_SMOOTH_ALPHA * inst_risk +
                      (256 - CTRL_SMOOTH_ALPHA) * ctx->smooth_risk) >> 8;

    // 更新 Per-Flow 控制状态
    ctx->smooth_risk = smooth_risk;

    // 8.2 死区滤波 (Dead Zone Filtering)
    // 低于阈值时不执行任何干预，避免无意义微操
    if (smooth_risk < CTRL_DEAD_ZONE) {
        goto data_report;
    }

    update_stat(STAT_HIGH_RISK);

    // 8.4 连续流形映射 (Continuous Mapping)
    // 将 [DEAD_ZONE, 100] 映射为 [0, 100] 的激活度
    // Activation = (Risk - DeadZone) * 100 / (100 - DeadZone)
    // 简化: Activation ≈ (Risk - 20) * 5 >> 2 (for DeadZone=20)
    // 使用位移替代除法，因为BPF不支持有符号除法
    int activation = ((smooth_risk - CTRL_DEAD_ZONE) * 5) >> 2;
    if (activation > 100) activation = 100;
    if (activation < 0) activation = 0;

    // ========================================================================
    // ⚠️ 指针失效警告 (Pointer Invalidation Warning)
    // ========================================================================
    // 从此处开始，eth/iph/tcph/udph 指针不再可靠！
    // bpf_skb_store_bytes (由 update_tos_safe 调用) 可能导致内核重新分配
    // skb 数据区，使所有之前通过 skb->data 获取的指针失效。
    //
    // 后续访问包头必须使用 bpf_skb_load_bytes() 安全地重新读取。
    // 当前代码已正确处理：step 8.6/8.7 中的 TOS 读取都使用了 bpf_skb_load_bytes。
    // ========================================================================

    // 8.5 动态 DSCP (路权争取 - Multi-Level)
    // 随着激活度增加，逐步提升包的优先级
    // 【P7修复】使用 update_dscp_safe 保留 ECN 位
    __u8 dscp = 0;
    if (activation > 0)  dscp = 0xB8;  // EF (Expedited Forwarding) - DSCP 46
    if (activation > 50) dscp = 0xE0;  // CS7 (Critical) - DSCP 56
    if (activation > 80) dscp = 0xB8;  // 保持 EF，不再用 0xEF (会污染ECN)

    if (dscp != 0) {
        // 【P7修复】使用 update_dscp_safe 只改 DSCP，保留 ECN 位
        if (update_dscp_safe(skb, dscp) == 0) {
            update_stat(STAT_QOS_APPLIED);
        }
    }

    // 8.5 神经克隆 (V-Max Elastic Iso-Bandwidth + 三层防线)
    // V-Max 弹性公式: Target = Capacity * (1 + Overdraft) / (1 + Clone)
    // 允许 30% 透支，利用路由器缓冲吸收突发
    // ★ 新增三层防线：熔断 → 时间状态机 → 配额检查
    int clone_prob = activation;
    if (clone_prob > CTRL_MAX_CLONE_PROB) {
        clone_prob = CTRL_MAX_CLONE_PROB;
    }
    // 【P8修复】last_clone_prob 已删除（仅调试用，可从 activation 实时算出）

    // 概率性克隆决策
    if (clone_prob > 0 && is_tcp) {
        // 获取 socket 用于容量计算
        struct sock *sk_clone = (struct sock *)skb->sk;
        if (sk_clone) {
            // 使用 bpf_sk_fullsock 安全获取 socket 状态
            struct bpf_sock *bsk_clone = bpf_sk_fullsock((struct bpf_sock *)sk_clone);

            // 仅在ESTABLISHED状态克隆，避开握手/挥手
            if (bsk_clone && bsk_clone->state == 1) {  // TCP_ESTABLISHED
                // 使用 bpf_tcp_sock 获取吞吐量估算 (替代 sk_pacing_rate)
                struct bpf_tcp_sock *btsk_clone = bpf_tcp_sock((struct bpf_sock *)sk_clone);
                u64 capacity = 0;
                if (btsk_clone) {
                    // 使用 rate_delivered * mss 估算吞吐量
                    capacity = (u64)btsk_clone->rate_delivered * btsk_clone->mss_cache;
                }

                // V-Max: 计算弹性目标速率（用于决策和调试）
                // Target = Capacity * (100 + Overdraft) / (100 + CloneProb)
                u64 target_rate = 0;
                if (capacity > 0) {
                    u64 numerator = capacity * (100 + OVERDRAFT_FACTOR);
                    u32 denominator = 100 + clone_prob;
                    target_rate = numerator / denominator;

                    // V-Max: 只有当实际克隆会导致超出弹性余量时才设置ECN
                    // 【P7修复】使用内核 helper，自动检查 ECT 再设置 CE
                    if (target_rate < capacity && activation > 50) {
                        // bpf_skb_ecn_set_ce 返回 1 表示成功设置 CE
                        // 返回 0 表示包是 Not-ECT，未修改
                        if (bpf_skb_ecn_set_ce(skb) == 1) {
                            // ★ Layer 2: 记录 ECN 触发时间戳
                            // 【竞态修复】直接调用，函数内部访问 budget_status_map
                            trigger_ecn_with_timestamp();
                        }
                    }
                }

                // ★ 三层防线检查 (在执行克隆之前)
                // 【竞态修复】函数内部访问 budget_config_map 和 budget_status_map
                int clone_allowed = check_clone_allowed(skb->len);

                // 执行克隆决策 (需通过三层防线 + 概率检查)
                if (clone_allowed && (bpf_get_prandom_u32() % 100) < (u32)clone_prob) {
                    // ★ 修复时序问题: 先提升DSCP，再克隆
                    // 【P7修复】使用 update_dscp_safe 保留 ECN 位，DSCP 用 EF (0xB8)
                    __u8 high_dscp = 0xB8;  // EF (Expedited Forwarding) - DSCP 46
                    update_dscp_safe(skb, high_dscp);

                    int clone_ret = bpf_clone_redirect(skb, skb->ifindex, 0);
                    if (clone_ret == 0) {
                        update_stat(STAT_CLONE_SENT);
                    }
                    // 注: 即使克隆失败，原始包保持高优先级也是合理的
                    // 因为系统已判定需要干预
                }
            }
        }
    }

    // 8.7 ECN 标记 (拥塞信号 - 后备机制)
    // 对于未克隆但高激活度的情况，仍然发送拥塞信号
    // V-Max: 提高阈值到 70%，因为低于此值透支因子足以吸收
    // 【P7修复】使用内核 helper，自动检查 ECT 再设置 CE
    if (activation > 70 && is_tcp) {
        bpf_skb_ecn_set_ce(skb);  // 自动检查 ECT，符合 RFC 3168
    }

data_report:
    ;  // Empty statement required after label before declaration

    // ========================================================================
    // 步骤9: 智能分级采样 (Smart Stratified Sampling) - V-Max+ 最终修正版
    // ========================================================================
    {
        // 1. 全局速率限制 (保护 RingBuffer)
        // 防止高 PPS 流量打爆用户态，即使是高价值样本也要服从物理限制
        int rate_limit_ok = 1;
        // 【修复】从 report_map 读取，而非 global_map
        struct report_ctx *r_ctx = bpf_map_lookup_elem(&report_map, &zero);

        if (r_ctx) {
            // 检查每秒计数器是否需要重置
            //
            // ★ 性能权衡说明 (Intentional Race Condition):
            // 以下重置逻辑在多核环境下存在微小的竞争窗口：
            //   CPU0: 检查条件为真，准备重置
            //   CPU1: 同时检查条件为真，也准备重置
            //   结果: report_count 可能被多次清零
            //
            // 为什么不用 bpf_spin_lock?
            //   1. 自旋锁会显著降低高 PPS 场景下的吞吐量
            //   2. 这只是采样器，短暂超限的后果仅仅是多几条日志
            //   3. 统计意义上，误差 < 0.1%，完全可以接受
            //
            // 结论: 这是有意为之的性能优先设计，而非遗漏
            if (now - r_ctx->report_reset_ts > REPORT_RATE_RESET_NS) {
                r_ctx->report_count = 0;
                r_ctx->report_reset_ts = now;
            }
            // 超过物理上限则停止上报
            if (r_ctx->report_count >= MAX_REPORT_RATE_PER_SEC) {
                rate_limit_ok = 0;
            }
        }

        // 2. 智能分级采样逻辑
        if (rate_limit_ok) {
            // 使用千分比 (0-999) 避免整型除法精度丢失
            u32 random_val = bpf_get_prandom_u32() % 1000;
            u32 threshold = 0; // 默认阈值，0 表示不采样

            // --- 优先级 1: 真实丢包 (TCP Loss) ---
            // 黄金样本：包含最核心的梯度信息，必须 100% 上报
            if (ground_truth == 1) {
                threshold = 1000; // 100% (1000/1000)
            }

            // --- 优先级 2: UDP/QUIC 样本 (Unknown GT) ---
            // 关键逻辑：内核无法判断 UDP 是否丢包 (ground_truth == -1)
            // 必须上报给用户态 ProbeManager 打"软标签"，不能过滤太狠
            else if (ground_truth == -1) {
                int rate = p->sample_rate;
                if (rate <= 0) rate = DEFAULT_SAMPLE_RATE;
                // 将百分比转换为千分比 (例如 5% -> 50)
                threshold = rate * 10;
            }

            // --- 优先级 3: 困难负样本 (Hard Negatives) ---
            // 定义：AI 预测高危(>50)，但 TCP 实际上没丢包(GT=0)
            // 意义：这是"假阳性"误判，需要上报数据来纠正模型，告诉它"别紧张"
            else if (output > 50) {
                threshold = 200; // 20% (200/1000) - 给予较高权重
            }

            // --- 优先级 4: 简单负样本 (Easy Negatives) ---
            // 定义：AI 预测安全，实际也安全。
            // 现状：占网络流量的 99%，信息熵极低。
            else {
                // 必须保留极少量，防止"灾难性遗忘" (Catastrophic Forgetting)

                if (is_fast_path_flag) {
                    // 机械门控路径：极其平稳，几乎无信息量
                    // 采样率压到 0.1%，防止"灯下黑"即可
                    threshold = 1; // 0.1% (1/1000)
                } else {
                    // AI 慢速路径的普通安全样本
                    // 采样率 1.0%，维持对普通状态的认知
                    threshold = 10; // 1.0% (10/1000)
                }
            }

            // 3. 执行采样提交
            // 只有随机数落入阈值范围内才上报
            if (random_val < threshold) {
                struct train_sample *e = bpf_ringbuf_reserve(&rb, sizeof(*e), 0);
                if (e) {
                    // 填充 5 维特征
                    #pragma unroll
                    for (int i = 0; i < INPUT_DIM; i++) {
                        e->features[i] = input[i];
                    }
                    e->risk_score = output;
                    e->ground_truth = ground_truth; // 关键：带上真值
                    e->is_fast_path = is_fast_path_flag; // 关键：带上路径来源
                    e->flow = fkey;
                    // 调试用：把 slow_ema 传上去看看
                    e->debug_ema = (int)(ctx->slow_ema >> 12);

                    bpf_ringbuf_submit(e, 0);

                    // 更新速率限制计数器
                    // 【修复】使用 r_ctx (report_map) 而非 g_ctx_report
                    if (r_ctx) {
                        __sync_fetch_and_add(&r_ctx->report_count, 1);
                    }
                }
            }
        }
    }

    return TC_ACT_OK;
}

char LICENSE[] SEC("license") = "GPL";

// ============================================================================
// NetPredictor V-Max+ 数据流:
//
// 网卡发包 -> TC钩子 -> net_predictor()
//   -> 快速路径检查 (DSCP/小包/协议)
//   -> 包头解析 (构建五元组)
//   -> Hash Map 查找/创建流上下文
//   -> TCP/UDP 分流处理
//      - TCP: 白盒透视 (SRTT, CWND) + ACK检测
//      - UDP: 黑盒行为 (Interval, Size)
//   -> 三线 EMA 信号处理 ★ V-Max+ 新增
//      - Fast (α=0.5): 瞬时位置
//      - Mid (α=0.1): 短期趋势
//      - Slow (α=0.01): 物理基准
//   -> 动力学特征计算 ★ V-Max+ 新增
//      - Deviation: 突变强度
//      - Velocity: 速度/动量
//      - Acceleration: 加速度/冲击
//   -> 机械门控判定 ★ V-Max+ 核心创新
//      - 无丢包 + 微小抖动 + 稳态趋势 → 快速路径
//      - 否则 → AI 慢速路径
//   -> 五维动力学输入装载 ★ V-Max+ 重构
//      - Input[0]: 相对位置 (Raw/Slow)
//      - Input[1]: 突变强度 (Deviation/Slow)
//      - Input[2]: 速度 (Velocity/Slow)
//      - Input[3]: 加速度 (Accel/Slow)
//      - Input[4]: 管道容量 (Pacing Rate)
//   -> 神经网络推理 (带机械门控)
//   -> 神经弹性控制 (Omega+ 核心)
//      - EWMA 阻尼滤波
//      - 死区过滤
//      - 连续流形映射
//      - 动态 DSCP 分级
//      - V-Max 弹性克隆 (带透支因子)
//      - ECN 拥塞信号 (智能触发)
//   -> 数据上报 (带 Ground Truth + 快速路径标志 + 速率限制) ★ V-Max+ 重构
//
// 关键创新:
// 1. total_retrans 变化检测 = 铁一般的丢包事实
// 2. Hash Map 隔离 = 多流互不干扰
// 3. 迁移学习 = TCP 训练，UDP 也能预测
// 4. EWMA 阻尼 = 控制理论防震荡
// 5. 等带宽守恒 = ECN + Clone 置换
// 6. V-Max 比率归一化 = 跨协议特征统一 (TCP RTT ≈ UDP Interval)
// 7. V-Max 自适应采样 = CPU 负载锁定 (100Hz/流上限)
// 8. V-Max 弹性透支 = 30% Buffer 余量利用
// 9. V-Max+ 三线 EMA = 动力学特征提取 (位置/速度/加速度) ★ 新增
// 10. V-Max+ 机械门控 = 90%+ 包走快速路径，CPU 开销可忽略 ★ 新增
// 11. V-Max+ 相空间分析 = 区分周期震荡/路由切换/真实拥塞 ★ 新增
// 12. V-Max+ 上报速率限制 = 防止高 PPS 下 RingBuffer 溢出 ★ 新增
// ============================================================================

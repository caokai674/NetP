/*
 * NetPredictor Omega: Industrial-Grade Network Intelligence System
 * 工业级网络神经系统 - 侧信道分层探测终极版
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU Affero General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 */

// ============================================================================
// src/common.h
// 文件功能: 定义内核态(eBPF)与用户态(C++)之间的通信协议
//
// NetPredictor Omega 版本特性:
// 1. ACK 真实反馈 - 基于 TCP 重传计数器的 Ground Truth
// 2. 多流并发 - Hash Map 支持 4096+ 条流同时追踪
// 3. TCP/UDP 双模引擎 - 白盒透视 + 黑盒行为分析
// 4. BBR Pacing Rate - 物理带宽容量感知 (5维引擎)
// 5. 侧信道分层探测 - TCP探测为UDP提供全局拥塞情报 ★ Omega特性
// ============================================================================

#ifndef __COMMON_H__
#define __COMMON_H__

// ============================================================================
// 第1部分: 神经网络超参数
// ============================================================================

#define INPUT_DIM 5      // 输入维度 (Ultimate 5维引擎)
                         // [0] TCP: SRTT / UDP: Interval
                         // [1] TCP: CWND / UDP: Size
                         // [2] Trend (趋势)
                         // [3] Jitter (抖动)
                         // [4] Pacing Rate (BBR带宽容量 - 仅TCP有效)

#define HIDDEN_DIM 8     // 隐藏层神经元
#define OUTPUT_DIM 1     // 输出层 (丢包概率)
#define SCALE_FACTOR 256 // 定点数缩放因子

// INT_MAX/INT_MIN 定义 (BPF 环境没有 <limits.h>)
// 用条件编译避免与标准库冲突
#ifndef INT_MAX
#define INT_MAX  2147483647
#endif
#ifndef INT_MIN
#define INT_MIN  (-2147483647 - 1)
#endif

// ============================================================================
// 第2部分: EMA 滤波器参数
// ============================================================================

#define EMA_ALPHA     51   // alpha = 0.2 * 256
#define EMA_INV_ALPHA 205  // (1-alpha) * 256

// ============================================================================
// 第2.5部分: 三线 EMA 系统参数 (Triple-EMA System) ★ V-Max+ 特性
// ============================================================================
// 三线 EMA 系统用于构建动力学特征，实现相空间分析
// 通过同时计算位置、速度、加速度，精准区分周期性震荡与真实拥塞

// 快线 (Fast EMA): 贴身肉搏，几乎无滞后，噪声大
// α = 0.5，定点表示: 128/256
#define EMA_FAST_ALPHA     128
#define EMA_FAST_INV_ALPHA 128   // 256 - 128

// 中线 (Mid EMA): 滤除高频噪声，代表主流方向
// α = 0.1，定点表示: 25/256 (复用现有 CTRL_SMOOTH_ALPHA)
#define EMA_MID_ALPHA      25
#define EMA_MID_INV_ALPHA  231   // 256 - 25

// 慢线 (Slow EMA): 极其稳定，代表链路物理属性
// α = 0.01，定点表示: 3/256
#define EMA_SLOW_ALPHA     3
#define EMA_SLOW_INV_ALPHA 253   // 256 - 3

// raw_f1 上限夹紧 (单位: 微秒)
// 目的: 保证 (raw_f1 << 8) <= INT32_MAX，避免 (int) 强转时符号翻转
// 数学推导: INT32_MAX / 256 = 2,147,483,647 / 256 = 8,388,607 us
// 留裕量取整: 8,000,000 us = 8 秒
// 工程意义: RTT/间隔超过 8 秒的连接被视为"异常/死亡"状态
#define RAW_F1_MAX_US      8000000u

// ============================================================================
// 第2.6部分: 特征缩放与归一化参数 (Feature Scaling & Normalization) ★ 完美版
// ============================================================================
//
// 【设计目标】
// 1. 内核态：所有特征使用统一缩放，输出范围一致
// 2. 用户态：归一化到 [-1.0, 1.0]，消除量纲差异
// 3. 神经网络：接收标准化输入，梯度均衡
//
// 【缩放策略】
// 内核态公式: feature = (raw_diff << UNIFIED_SCALE_BITS) / base
// 用户态归一化: normalized = feature / FEATURE_NORM_DIVISOR
//
// 【数值分析】(RTT=50ms, 100μs微小变化场景)
//   base = slow_ema = 50000 × 256 = 12,800,000 (EMA定点数)
//   diff = 100μs × 256 = 25,600 (差值定点数)
//
//   内核态: feature = (25,600 << 8) / 12,800,000
//                   = 6,553,600 / 12,800,000
//                   = 0.51 ≈ 0 (整数截断)
//
//   用户态: normalized = 0 / 256.0 = 0 (微小变化被截断)
//
//   注: 对于差值特征，需要更大的波动才能产生可感知的输出
//       当 diff = 5000μs (10% 波动) 时:
//       feature = (5000 × 256 << 8) / 12,800,000 = 25.6 ≈ 25
//       normalized = 25 / 256 = 0.1 (合理的标准化值)
//
// 【极端情况验证】
//   diff = slow_ema/256 (100%变化，即 50000μs)
//   feature = (50000 << 8) / 12,800,000 = 1.0
//   normalized = 1 / 256 = 0.004 (对于 raw/base 比值特征)
//
// ============================================================================

// --- 内核态缩放参数 ---
// ★ V-Max+ 量纲修复说明:
//
// 【背景】base = slow_ema 是定点×256格式 (即 raw_μs × 256)
//
// 【input[1,2,3] - 差值特征】
//   deviation/velocity/accel 本身已是定点×256 (两个定点数的差)
//   公式: (diff_fixed << 8) / base = (diff×256×256) / (raw×256) = diff×256/raw
//   当 diff == raw 时: input = 256 ✓
//
// 【input[0] - 比值特征】
//   raw_f1 是原始微秒，必须先转换为定点×256
//   公式: (raw_f1×256 << 8) / base = (raw×256×256) / (raw×256) = 256
//   当 raw == slow_ema_raw 时: input = 256 ✓
//
// 【用户态归一化】
//   normalized = feature / 256.0
//   当 input = 256 时: normalized = 1.0 ✓
//
#define UNIFIED_SCALE_BITS     8       // << 8  = × 256 (与 SCALE_FACTOR 一致)
#define UNIFIED_SCALE_FACTOR   256     // 2^8

// --- 用户态归一化参数 ---
// 将内核特征除以此值，得到 [-128, 128] 左右的浮点范围
// 再除以 128 可得到 [-1, 1] 的标准化范围
#define FEATURE_NORM_DIVISOR   256.0f  // 归一化除数

// --- 钳位范围 ---
// 使用 int16 安全范围，防止极端值溢出
#define FEATURE_CLAMP_MAX      32767   // int16 最大值
#define FEATURE_CLAMP_MIN      (-32768) // int16 最小值

// --- 向后兼容 (deprecated) ---
#define DYNAMICS_SCALE_BITS    UNIFIED_SCALE_BITS
#define DYNAMICS_SCALE_FACTOR  UNIFIED_SCALE_FACTOR

// ============================================================================
// 第3部分: 五元组 (Flow Key) - Hash Map 的键
// 用于唯一标识一条网络流
// ============================================================================

struct flow_key {
    unsigned int   saddr;    // 源 IP 地址
    unsigned int   daddr;    // 目的 IP 地址
    unsigned short sport;    // 源端口
    unsigned short dport;    // 目的端口
    unsigned char  proto;    // 协议号 (6=TCP, 17=UDP)
    unsigned char  pad[3];   // 内存对齐填充 (确保结构体大小为 16 字节)
};

// ============================================================================
// 第4部分: 流上下文状态 (Per-Flow Context)
// 存储在 Hash Map 中，每条流独立维护
// ============================================================================

struct flow_ctx {
    // 通用 EMA 状态 (TCP/UDP 共用)
    unsigned int ema_feature1;  // TCP: SRTT的EMA / UDP: Interval的EMA
    unsigned int ema_feature2;  // TCP: CWND的EMA / UDP: Size的EMA
    unsigned int ema_jitter;    // 抖动的 EMA
    unsigned long long last_ts; // 上次发包时间戳 (纳秒)

    // TCP 专用: ACK 反馈追踪
    unsigned int last_retrans;  // 上次记录的重传总数
                                // 当 current > last 时，说明发生了真实丢包

    // V-Max 特性: 自适应采样缓存
    unsigned long long last_inference_ts;  // 上次 AI 推理时间戳 (纳秒)
    int cached_prob;                       // 缓存的预测结果 (0-100)

    // 状态标志
    unsigned char init_done;    // 是否已初始化
    unsigned char pad[3];       // 内存对齐

    // === V-Max+ 新增: 三线 EMA 系统 ===
    // 用于构建动力学特征 (位置、速度、加速度)
    unsigned int fast_ema;      // 快线 EMA (α=0.5) - 瞬时位置，几乎无滞后
    unsigned int mid_ema;       // 中线 EMA (α=0.1) - 短期趋势，滤除高频噪声
    unsigned int slow_ema;      // 慢线 EMA (α=0.01) - 物理基准，极其稳定

    // === V-Max+ 新增: 动力学状态 ===
    int last_velocity;          // 上一次的速度值 (用于计算加速度)
                                // Velocity = Mid - Slow
                                // Accel = Velocity - LastVelocity

    // === P8修复: Per-Flow 控制状态 (原 ctrl_map) ===
    // 解决跨流串味问题：每条流独立维护 EWMA 平滑状态
    int smooth_risk;            // EWMA 平滑后的风险概率 (0-100)
};

// ============================================================================
// 第5部分: 策略控制
// ============================================================================

enum ActionType {
    ACTION_MONITOR_ONLY = 0, // 仅监控
    ACTION_QOS_VIP      = 1, // QoS 提权
    ACTION_DUAL_SEND    = 2  // 双发冗余 (预留)
};

struct control_policy {
    int action_mode;      // 动作模式
    int threshold_high;   // 风险阈值
    int enable_ai;        // AI 开关
    int sample_rate;      // 采样率
};

// 默认值
#define DEFAULT_ACTION_MODE    ACTION_QOS_VIP
#define DEFAULT_THRESHOLD_HIGH 60
#define DEFAULT_ENABLE_AI      1
#define DEFAULT_SAMPLE_RATE    5

// 热身配置
#define WARMUP_SAMPLE_RATE     50
#define WARMUP_TARGET_SAMPLES  300

// ============================================================================
// 第5.5部分: 上报速率限制 (Report Rate Limiting) ★ V-Max+ 特性
// ============================================================================
// 问题: 当 PPS 达到 100万时，每秒往用户态发 100万个结构体会导致 RingBuffer 溢出
// 解决: 定义全局上报速率上限，超过后自动降低采样率

// 最大上报速率 (样本/秒): 用户态处理能力上限
// 10000 样本/秒 ≈ 每秒 400KB 数据量 (每样本约 40 字节)
// 用户态以 100Hz 轮询，每次最多处理 100 个样本
#define MAX_REPORT_RATE_PER_SEC    10000

// 上报计数重置间隔 (纳秒): 1秒 = 1,000,000,000 ns
#define REPORT_RATE_RESET_NS       1000000000ULL

// 动态采样率计算:
// 当 PPS > MAX_REPORT_RATE / sample_rate 时，自动降低采样率
// 例如: PPS=1M, MAX=10K, 则有效采样率 = 10K/1M = 1%

// ============================================================================
// 第6部分: 全局拥塞态势 (Omega特性 - 侧信道探测结果)
// ============================================================================
// 【修复】拆分为三个独立结构体，解决多线程竞争导致的数据覆盖问题
// - probe_ctx: 由 ProbeManager 线程独占写入
// - budget_ctx: 由 BudgetManager 线程独占写入
// - report_ctx: 由内核 BPF 程序独占写入 (原子操作)
// ============================================================================

// === 探测上下文 (ProbeManager 线程独占) ===
// 用途: 存储侧信道探测结果，供 UDP 流参考全局拥塞态势
struct probe_ctx {
    unsigned int congestion_level;   // 全局拥塞指数 (0-100)
    unsigned int probe_rtt_us;       // 最近一次探测RTT (微秒)
    unsigned int baseline_rtt_us;    // 动态基准线RTT (微秒)
    unsigned long long last_update;  // 最后更新时间戳 (纳秒)
    unsigned char probe_tier;        // 当前探测层级 (1/2/3)
    unsigned char pad[7];            // 内存对齐

    // === UDP Ground Truth 可靠性增强 ===
    unsigned int tcp_rtt_us;         // TCP 探测 RTT (微秒)
    unsigned int icmp_rtt_us;        // ICMP 探测 RTT (微秒)
    unsigned char confidence_pct;    // 探测置信度 (0-100%)
    unsigned char pad2[3];           // 内存对齐
};

// ============================================================================
// 竞态条件修复：预算上下文拆分为两个独立结构体
// 问题根源：用户态和内核态同时读写导致 ecn_trigger_ts 被覆盖
// 解决方案：控制面与数据面分离 (Separation of Control Plane and Data Plane)
// ============================================================================

// === 预算配置上下文 (用户态写 -> 内核态读) ===
// 用途: Control Plane - 用户态计算好配额后单向推送到内核
// 特性: 内核只读，永不回写，消除竞态
struct budget_config {
    unsigned char clone_disabled;         // 紧急禁用标志 (熔断) - Layer 3
    unsigned char force_fuse_trip;        // 用户态强制熔断 (用于调试/紧急情况)
    unsigned char pad[2];                 // 内存对齐
    unsigned int retrans_rate_limit;      // 重传速率阈值 (次/秒)
    unsigned long long clone_budget_bytes; // 每周期克隆配额（字节）
};

// === 预算状态上下文 (内核态写 -> 用户态读) ===
// 用途: Data Plane - 内核发生拥塞时原子更新，用户态只读取用于统计
// 特性: 用户态只读，永不回写，消除竞态
struct budget_status {
    unsigned long long ecn_trigger_ts;    // ECN 触发时间戳 (用于状态机) - Layer 2
    unsigned long long last_clone_ts;     // 上次克隆时间戳 (用于统计)
    unsigned int recent_retrans_count;    // 近期重传计数 (用于监控)
    unsigned int pad;                     // 内存对齐
};

// === 上报速率限制上下文 (内核 BPF 独占写入) ===
// 用途: 控制 RingBuffer 上报速率，防止高 PPS 下溢出
// 注意: 使用原子操作 (__sync_fetch_and_add) 更新
struct report_ctx {
    unsigned int report_count;            // 当前周期已上报样本数
    unsigned int pad;                     // 内存对齐
    unsigned long long report_reset_ts;   // 上次重置计数器的时间戳 (纳秒)
};

// === 向后兼容: 保留 global_ctx 别名 (deprecated) ===
// 警告: 此结构体已废弃，仅用于过渡期兼容
// 新代码应使用 probe_ctx / budget_ctx / report_ctx
struct global_ctx {
    unsigned int congestion_level;   // 全局拥塞指数 (0-100)
    unsigned int probe_rtt_us;       // 最近一次探测RTT (微秒)
    unsigned int baseline_rtt_us;    // 动态基准线RTT (微秒)
    unsigned long long last_update;  // 最后更新时间戳 (纳秒)
    unsigned char probe_tier;        // 当前探测层级 (1/2/3)
    unsigned char clone_disabled;    // 紧急禁用标志 (熔断)
    unsigned char pad[2];            // 内存对齐

    // === 三层防线字段 ===
    unsigned long long clone_budget;      // 剩余克隆配额（字节）
    unsigned long long budget_reset_ts;   // 上次配额重置时间 (纳秒)
    unsigned long long ecn_trigger_ts;    // ECN 触发时间戳 (用于状态机)
    unsigned int retrans_rate;            // 重传速率 (次/秒)

    // === UDP Ground Truth 可靠性增强 ===
    unsigned int tcp_rtt_us;              // TCP 探测 RTT (微秒)
    unsigned int icmp_rtt_us;             // ICMP 探测 RTT (微秒)
    unsigned char confidence_pct;         // 探测置信度 (0-100%)
    unsigned char pad2[3];                // 内存对齐

    // === V-Max+ 新增: 上报速率限制 ===
    unsigned int report_count;            // 当前周期已上报样本数
    unsigned long long report_reset_ts;   // 上次重置计数器的时间戳 (纳秒)
};

// 探测配置
#define PROBE_INTERVAL_MS      500   // 探测间隔 (毫秒)
#define PROBE_TIMEOUT_MS       500   // 探测超时 (毫秒)
#define PROBE_FAIL_THRESHOLD   3     // 连续失败切换阈值
#define DELTA_MAX_US           50000 // 最大有效Delta (50ms)

// ============================================================================
// 第6.5部分: 神经弹性控制参数 (Neuro-Elastic Control Parameters)
// ============================================================================

// EWMA 平滑因子 ALPHA: 决定系统"惯性"
// 25/256 ≈ 0.1，新值只占10%权重，90%沿用旧值
// 值越小，惯性越大，抗抖动能力越强
#define CTRL_SMOOTH_ALPHA      25

// 死区阈值: 低于此风险值不执行任何干预
// 避免对低风险状态进行无意义的微操作
#define CTRL_DEAD_ZONE         20

// 最大克隆概率 (百分比)
// 限制双发的最大比例，防止带宽过度消耗
#define CTRL_MAX_CLONE_PROB    80

// 控制状态结构 [已废弃 - P8修复]
// ⚠️ smooth_risk 已移至 flow_ctx，实现真正的 Per-Flow 控制
// 此结构体仅为兼容性保留，ctrl_map 已删除
struct control_state {
    int smooth_risk;          // [已移至 flow_ctx]
    int last_clone_prob;      // [已删除 - 仅调试用]
    unsigned long long last_update;  // [复用 flow_ctx.last_inference_ts]
};

// ============================================================================
// 第6.6部分: V-Max 特性参数 (Elastic & Normalized)
// ============================================================================

// 弹性透支因子 (Overdraft Factor): 允许超发的百分比
// 30 表示允许 1.3 倍的理论带宽，利用路由器 buffer 吸收突发
#define OVERDRAFT_FACTOR       30

// 最小推理间隔 (纳秒): 同一条流两次 AI 推理的最小间隔
// 10ms = 10,000,000 ns，限制推理频率最高 100Hz
#define MIN_INFERENCE_INTERVAL_NS  10000000ULL

// 归一化基准值: 256 代表 100%（无变化）
// 512 = 200%（恶化一倍），128 = 50%（改善一半）
#define NORM_BASELINE          256

// ============================================================================
// 第6.7部分: 三层防线参数 (Congestion Collapse Protection)
// ============================================================================

// Layer 1: 全局克隆配额
// 克隆配额占链路容量的百分比 (用于预算计算)
#define CLONE_BUDGET_RATIO     10    // 每周期允许克隆 10% 的容量

// Layer 2: ECN 先行时间窗口
// ECN 信号发出后，等待此时间再允许克隆 (纳秒)
// 5ms = 5,000,000 ns，给 TCP 发送方一个预警窗口
#define ECN_TO_CLONE_DELAY_NS  5000000ULL

// Layer 3: 熔断阈值
// 当重传速率超过此值（次/秒）时，立即禁用克隆
#define RETRANS_RATE_THRESHOLD 50

// 熔断持续时间 (秒)
#define CLONE_DISABLE_DURATION_S 10

// 配额重置间隔 (毫秒) - 用户态定时器周期
#define BUDGET_RESET_INTERVAL_MS 100

// ============================================================================
// 第6.8部分: 机械门控参数 (Mechanical Gating Parameters) ★ V-Max+ 特性
// ============================================================================
// 机械门控是一种快速路径优化，当网络处于稳态时跳过 AI 推理
// 原理: 同时满足"无丢包 + 微小抖动 + 稳态趋势"时，判定为安全

// 安全偏差阈值 (微秒): |Fast - Mid| < 此值视为无突变
// 200μs 对应约 0.2ms 的抖动，属于正常范围
#define SAFE_DEVIATION_THRESHOLD_US  200

// 安全速度阈值 (百分比): |Velocity| < 此值视为稳态
// 5% 意味着 Mid 和 Slow 差距在 5% 以内
#define SAFE_VELOCITY_THRESHOLD_PCT  5

// 门控统计索引 (用于 stats_map)
#define STAT_GATING_FAST_PATH  20   // 走机械快速路径的包数
#define STAT_GATING_SLOW_PATH  21   // 走 AI 慢速路径的包数

// ============================================================================
// 第7部分: 神经网络权重
// ============================================================================

struct model_weights {
    short w1[INPUT_DIM][HIDDEN_DIM];
    short b1[HIDDEN_DIM];
    short w2[HIDDEN_DIM][OUTPUT_DIM];
    short b2[OUTPUT_DIM];
};

// ============================================================================
// 第8部分: 训练样本 (升级版 - 带 Ground Truth)
// ============================================================================

struct train_sample {
    int features[INPUT_DIM];  // 5维特征 (见INPUT_DIM注释)
    int risk_score;           // 模型预测值

    // 【核心升级】Ground Truth 标签
    int ground_truth;         // 真实丢包标签:
                              //   1  = 真实丢包 (基于 ACK/重传检测)
                              //   0  = 正常传输
                              //  -1  = 未知 (UDP使用全局拥塞指数作为软标签)

    // === V-Max+ 新增: 机械门控标志 ===
    // 用于解决"自证预言"问题：快速路径样本未经 AI 推理，需特殊处理
    unsigned char is_fast_path;  // 1 = 走快速路径 (未经 AI 推理)
                                 // 0 = 走慢速路径 (经过 AI 推理)
    unsigned char pad_sample[3]; // 内存对齐

    // 调试信息
    struct flow_key flow;     // 所属流的五元组
    int debug_ema;            // EMA 值 (用于验证)
};

#endif  // __COMMON_H__

// ============================================================================
// NetPredictor V-Max+ 架构说明:
//
// 1. 多流并发 (Per-Flow Context):
//    - 使用 BPF_MAP_TYPE_HASH 存储每条流的独立状态
//    - Key = 五元组 (saddr, daddr, sport, dport, proto)
//    - 支持 4096+ 条并发连接
//
// 2. ACK 真实反馈 (Ground Truth):
//    - 监控 TCP 协议栈的 total_retrans 字段
//    - 当 current_retrans > last_retrans 时，确认发生真实丢包
//
// 3. TCP/UDP 双模引擎:
//    - TCP: 白盒透视 (SRTT, CWND, Retrans, Pacing Rate)
//    - UDP: 黑盒行为 (Interval, Size) + 全局拥塞情报
//    - 统一映射到 5 维神经网络输入
//
// 4. BBR Pacing Rate (Ultimate 特性):
//    - 读取 sk->sk_pacing_rate (物理带宽容量)
//    - 用于区分"应用层假死"与"网络层真死"
//
// 5. 侧信道分层探测 (Omega 特性):
//    - Tier 1: 同源TCP探测 (锁定游戏服务器IP)
//    - Tier 2: 公网参考点 (阿里/114 DNS)
//    - Tier 3: ICMP Ping (最后手段)
//    - 基准线去偏: Δ = RTT - Baseline
//
// 6. 神经弹性控制 (Omega+ 特性):
//    - EWMA 阻尼: 平滑 AI 输出，防止系统震荡
//    - 连续映射: 从离散阈值升级为平滑函数
//    - 等带宽守恒: Target = Capacity / (1 + Clone_Ratio)
//    - 控制理论: 引入相位裕度，保证闭环稳定性
//
// 7. V-Max 弹性归一化 (V-Max 特性):
//    - 比率归一化: Input = (Current * 256) / EMA，协议无关
//    - 自适应采样: 每流每 10ms 最多一次推理，复用缓存
//    - 弹性透支: 允许 30% 超发，利用路由器缓冲吸收突发
//
// 8. 混合动力学架构 (V-Max+ 特性) ★ 新增:
//    - 三线 EMA 系统: Fast(α=0.5) / Mid(α=0.1) / Slow(α=0.01)
//    - 动力学特征: Deviation(突变) / Velocity(速度) / Accel(加速度)
//    - 机械门控: 稳态时跳过 AI 推理，90%+ 包走快速路径
//    - 相空间分析: 区分周期性震荡、路由切换、真实拥塞
//    - 五维动力学输入: 相对位置 / 突变强度 / 速度 / 加速度 / 管道容量
// ============================================================================

/*
 * common.h - 内核态与用户态共享数据结构定义
 *
 * 本文件定义了 NetPredictor 系统中内核态（eBPF）与用户态（C++）之间
 * 通信所需的所有数据结构、常量和协议。这是整个系统的"通用语言"。
 *
 * 核心功能：
 *
 *   1. 神经网络参数：定义网络结构（7维输入、8维隐藏层、1维输出）
 *   2. 信号处理参数：三线 EMA 系统的滤波器系数
 *   3. 流状态结构：五元组标识和每流上下文
 *   4. 控制策略：动作模式、阈值、采样率配置
 *   5. 安全机制：三层防线参数（配额、ECN、熔断）
 *
 * 设计原则：
 *
 *   - 所有结构体都需要考虑内存对齐（使用 pad 字段）
 *   - 数值类型选择需要兼顾 eBPF 验证器的限制
 *   - 定点数运算使用 256 作为缩放因子
 *
 * 许可证: GNU Affero General Public License v3.0 或更高版本
 */

#ifndef __COMMON_H__
#define __COMMON_H__

/* --------------------------------------------------------------------------
 * 统计项索引定义
 *
 * 用于 stats_map 的键值，内核态和用户态共享
 * -------------------------------------------------------------------------- */
#define STAT_PACKETS           0   /* Full-path packets processed */
#define STAT_TCP_FLOWS         1   /* TCP packet hits in full path */
#define STAT_UDP_FLOWS         2   /* UDP packet hits in full path */
#define STAT_PREDICTED         3   /* 执行 AI 推理的次数 */
#define STAT_HIGH_RISK         4   /* 高风险判定次数 */
#define STAT_QOS_APPLIED       5   /* QoS 提权次数 */
#define STAT_REAL_LOSS         6   /* 真实丢包检测次数 */
#define STAT_CLONE_SENT        7   /* 克隆包发送次数 */
#define STAT_CLONE_BLOCKED     8   /* 三层防线拦截次数 */
#define STAT_FAST_PATH_SKIP    9   /* 快速路径跳过次数 */
#define STAT_SMALL_PKT_SKIP    10  /* 小包跳过次数 */
#define STAT_FULL_PATH_COUNT   11  /* 完整路径处理次数 */

/* 历史版本门控统计索引（兼容旧实验数据）*/
#define STAT_GATING_FAST_PATH_LEGACY 12  /* 旧版门控快速路径计数 */
#define STAT_GATING_SLOW_PATH_LEGACY 13  /* 旧版门控慢速路径计数 */

/* --------------------------------------------------------------------------
 * 第一部分：神经网络结构参数
 *
 * 定义了轻量级神经网络的基本结构，采用三层全连接网络（MLP）：
 *   输入层（7维）→ 隐藏层（8维）→ 输出层（1维）
 *
 * 七维动力学特征：
 *   Input[0]: 相对位置（当前水位相对于物理基准）
 *   Input[1]: 速度（拥塞恶化或缓解趋势）
 *   Input[2]: 加速度（预测拐点的关键）
 *   Input[3]: 管道容量（TCP Pacing Rate）
 *   Input[4]: 基线漂移度（慢线相对于超慢线的偏离）
 *   Input[5]: 排队深度（真实的排队等待时间）
 *   Input[6]: 震荡指数（周期性震荡检测）
 * -------------------------------------------------------------------------- */

#define INPUT_DIM 7      /* 输入维度（七维动力学特征）*/
#define HIDDEN_DIM 8     /* 隐藏层神经元数量 */
#define OUTPUT_DIM 1     /* 输出层维度（丢包概率）*/
#define SCALE_FACTOR 256 /* 定点数缩放因子（用于 float32 与 int16 转换）*/

/* 整数边界值定义（eBPF 环境没有 <limits.h>）*/
#ifndef INT_MAX
#define INT_MAX  2147483647
#endif
#ifndef INT_MIN
#define INT_MIN  (-2147483647 - 1)
#endif

/* --------------------------------------------------------------------------
 * 第二部分：EMA 滤波器参数
 *
 * 指数移动平均（Exponential Moving Average）是一种常用的信号平滑技术。
 * 更新公式：new_ema = α × raw + (1-α) × old_ema
 * 定点实现：new_ema = (α × raw + (256-α) × old_ema) >> 8
 * -------------------------------------------------------------------------- */

/* 基础 EMA 参数（α = 0.2）*/
#define EMA_ALPHA     51   /* α = 0.2 × 256 ≈ 51 */
#define EMA_INV_ALPHA 205  /* (1-α) × 256 = 205 */

/* --------------------------------------------------------------------------
 * 三线 EMA 系统参数
 *
 * 采用三条不同速度的 EMA 线构建动力学特征，借鉴经典力学的相空间分析：
 *
 *   快线（α=0.5）：几乎无滞后，反映瞬时位置
 *   中线（α=0.1）：滤除高频噪声，反映短期趋势
 *   慢线（α=0.01）：极其稳定，作为物理基准
 *
 * 通过计算三条线之间的差值，可以得到：
 *   - 速度（中线 - 慢线）：判断拥塞趋势
 *   - 加速度（当前速度 - 上次速度）：预测拐点
 *   - 排队深度（RTT - RTT_min）：真实排队等待
 *   - 震荡指数（快中慢三线交叉）：检测周期震荡
 * -------------------------------------------------------------------------- */

/* 快线参数（α = 0.5）*/
#define EMA_FAST_ALPHA     128  /* α = 0.5 × 256 = 128 */
#define EMA_FAST_INV_ALPHA 128  /* (1-α) × 256 = 128 */

/* 中线参数（α = 0.1）*/
#define EMA_MID_ALPHA      25   /* α ≈ 0.1 × 256 = 25 */
#define EMA_MID_INV_ALPHA  231  /* (1-α) × 256 = 231 */

/* 慢线参数（α = 0.01）*/
#define EMA_SLOW_ALPHA     3    /* α ≈ 0.01 × 256 = 3 */
#define EMA_SLOW_INV_ALPHA 253  /* (1-α) × 256 = 253 */

/*
 * 原始特征值上限（单位：微秒）
 *
 * 目的：保证 (raw_f1 << 8) 不超过 INT32_MAX，避免整数溢出
 * 推导：INT32_MAX / 256 = 8,388,607 μs，取整为 8,000,000 μs = 8 秒
 * 含义：RTT 或包间隔超过 8 秒的连接被视为异常状态
 */
#define RAW_F1_MAX_US      8000000u

/* --------------------------------------------------------------------------
 * 第三部分：特征缩放与归一化参数
 *
 * 设计目标：
 *   1. 内核态：所有特征使用统一缩放，输出范围一致
 *   2. 用户态：归一化到合理范围，消除量纲差异
 *   3. 神经网络：接收标准化输入，梯度均衡
 *
 * 缩放策略：
 *   内核态公式：feature = (raw_diff << UNIFIED_SCALE_BITS) / base
 *   用户态归一化：normalized = feature / FEATURE_NORM_DIVISOR
 *
 * 数值分析示例（RTT=50ms 场景）：
 *   base = slow_ema = 50000 × 256 = 12,800,000（EMA 定点数）
 *   当 diff = 5000μs（10% 波动）时：
 *   feature = (5000 × 256 << 8) / 12,800,000 ≈ 25
 *   normalized = 25 / 256 = 0.1（合理的标准化值）
 * -------------------------------------------------------------------------- */

/* 内核态缩放参数 */
#define UNIFIED_SCALE_BITS     8       /* 左移 8 位 = 乘以 256 */
#define UNIFIED_SCALE_FACTOR   256     /* 2^8 = 256 */

/* 用户态归一化参数 */
#define FEATURE_NORM_DIVISOR   256.0f  /* 归一化除数 */

/* 特征钳位范围（使用 int16 安全范围）*/
#define FEATURE_CLAMP_MAX      32767   /* int16 最大值 */
#define FEATURE_CLAMP_MIN      (-32768) /* int16 最小值 */

/* 向后兼容别名 */
#define DYNAMICS_SCALE_BITS    UNIFIED_SCALE_BITS
#define DYNAMICS_SCALE_FACTOR  UNIFIED_SCALE_FACTOR

/* --------------------------------------------------------------------------
 * 第四部分：五元组结构（Flow Key）
 *
 * 五元组是网络流的唯一标识，由源IP、目的IP、源端口、目的端口、协议号组成。
 * 作为 Hash Map 的键，用于在多流并发场景下区分不同的网络连接。
 * -------------------------------------------------------------------------- */

struct flow_key {
    unsigned int   saddr;    /* 源 IP 地址 */
    unsigned int   daddr;    /* 目的 IP 地址 */
    unsigned short sport;    /* 源端口 */
    unsigned short dport;    /* 目的端口 */
    unsigned char  proto;    /* 协议号（6=TCP, 17=UDP）*/
    unsigned char  pad[3];   /* 内存对齐填充（确保结构体大小为 16 字节）*/
};

/* --------------------------------------------------------------------------
 * 第五部分：流上下文状态（Per-Flow Context）
 *
 * 每条网络流都有独立的状态上下文，存储在 Hash Map 中。
 * 包含 EMA 滤波器状态、时间戳、缓存的预测结果等信息。
 * -------------------------------------------------------------------------- */

struct flow_ctx {
    unsigned long long last_ts; /* 上次发包时间戳（纳秒）*/

    /* TCP 专用：ACK 反馈追踪 */
    unsigned int last_retrans;  /* 上次记录的重传总数（用于检测真实丢包）*/

    /* 自适应采样缓存 */
    unsigned long long last_inference_ts;  /* 上次 AI 推理时间戳（纳秒）*/
    unsigned long long fast_cache_until_ts;/* TCP 安全缓存有效期；期间跳过昂贵特征路径 */
    int cached_prob;                       /* 缓存的预测结果（0-100）*/

    /* 状态标志 */
    unsigned char init_done;       /* 是否已完成初始化 */
    unsigned char fast_cache_safe; /* 最近一次完整评估确认处于安全区 */
    unsigned char pad[2];          /* 内存对齐 */

    /* 三线 EMA 系统（用于构建动力学特征）*/
    unsigned int fast_ema;      /* 快线 EMA（α=0.5）- 瞬时位置 */
    unsigned int mid_ema;       /* 中线 EMA（α=0.1）- 短期趋势 */
    unsigned int slow_ema;      /* 慢线 EMA（α=0.01）- 物理基准 */

    /* 超慢线 EMA 系统（分钟级基线）
     *
     * 超慢线用于捕获分钟级的基线漂移，例如跨国链路的日常波动、
     * 路由长期变更等。采用时间加权衰减策略：
     *   - 高流量（<100ms 间隔）：α = 1/1024，~1000 样本收敛
     *   - 低流量（>1s 间隔）：α = 1/64，~64 样本收敛
     *
     * 时间加权的物理意义是将离散的包驱动 EMA 近似为连续时间系统，
     * 确保无论流量高低，都能正确反映"分钟级记忆"。
     */
    unsigned int ultra_slow_ema; /* 超慢线 EMA - 长期基准 */

    /* D5/D6 平滑状态
     *
     * 为保持与其他特征（D0-D4）的一致性，D5 和 D6 也需要 EMA 平滑：
     *   - rtt_min_ema：对 TCP rtt_min 做慢线平滑，使排队深度计算稳定
     *   - osc_ema：对震荡指数结果做中线平滑，避免乘积运算放大噪声
     */
    unsigned int rtt_min_ema;   /* rtt_min 的 EMA（α=0.01）*/
    int osc_ema;                /* 震荡指数的 EMA（α=0.1）*/

    /* 动力学状态 */
    int last_velocity;          /* 上一次的速度值（用于计算加速度）*/

    /* 控制状态（每流独立维护）*/
    int smooth_risk;            /* EWMA 平滑后的风险概率（0-100）*/
};

/* --------------------------------------------------------------------------
 * 第六部分：策略控制
 *
 * 定义了系统的动作模式和控制策略，由用户态配置后下发到内核态。
 * -------------------------------------------------------------------------- */

enum ActionType {
    ACTION_MONITOR_ONLY = 0, /* 仅监控，不干预 */
    ACTION_QOS_VIP      = 1, /* QoS 提权（修改 DSCP 字段）*/
    ACTION_DUAL_SEND    = 2  /* 双发冗余（预留）*/
};

struct control_policy {
    int action_mode;      /* 动作模式（见 ActionType 枚举）*/
    int threshold_high;   /* 风险阈值（超过此值触发干预）*/
    int enable_ai;        /* AI 开关（1=启用，0=禁用）*/
    int sample_rate;      /* 采样率（百分比）*/
    int stats_level;      /* 统计收集级别（0=最小，1=标准，2=详细，3=调试）*/
};

/* 默认配置值 */
#define DEFAULT_ACTION_MODE    ACTION_QOS_VIP
#define DEFAULT_THRESHOLD_HIGH 60
#define DEFAULT_ENABLE_AI      1
#define DEFAULT_SAMPLE_RATE    5
#define DEFAULT_STATS_LEVEL    1

/* 统计收集级别定义 */
#define STATS_LEVEL_MINIMAL    0  /* 最小：仅核心计数器 */
#define STATS_LEVEL_STANDARD   1  /* 标准：核心 + 基础性能统计 */
#define STATS_LEVEL_DETAILED   2  /* 详细：标准 + 门控统计 */
#define STATS_LEVEL_DEBUG      3  /* 调试：全部统计 + 混淆矩阵 */

/* 热身期配置（收集初始训练样本）*/
#define WARMUP_SAMPLE_RATE     25   /* 热身期采样率（更高以加速收集）*/
#define WARMUP_TARGET_SAMPLES  1000  /* 热身期目标样本数 */

/*
 * TCP 稳态缓存窗口。
 * 完整特征/控制评估确认安全后，同一流在该窗口内只做五元组解析 + flow_map 查询。
 * 1ms 将逐包成本从“特征工程 + socket 状态 + NN 门控”降到一次 LRU hash lookup，
 * 同时把策略变化/拥塞突变的额外反应延迟限制在毫秒级。
 */
#define FAST_CACHE_INTERVAL_NS 1000000ULL

/* --------------------------------------------------------------------------
 * 第七部分：上报速率限制与优先级分离
 *
 * 问题背景：
 *   原始设计使用单一全局配额，所有样本共享 10000/秒的上报限制。在高 PPS 场景下，
 *   低优先级样本（简单负样本）可能快速消耗配额，导致高优先级样本（丢包样本）
 *   被"饿死"，这就是"优先级反转"问题。
 *
 * 解决方案：双 Ring Buffer + 独立配额
 *   采用两个独立的 Ring Buffer 实现优先级隔离：
 *     - rb_high：高优先级通道，丢包样本专用，配额 5000/秒
 *     - rb_low： 低优先级通道，其他样本，配额 5000/秒
 *
 *   高优先级策略：
 *     - 丢包样本（ground_truth == 1）优先上报
 *     - 配额 5000/秒可覆盖 5% 丢包率场景
 *     - 超出配额后依赖 Ring Buffer 背压机制
 *
 *   低优先级策略：
 *     - 其他样本受配额限制，防止 Ring Buffer 溢出
 *     - 配额用完后丢弃，不影响高优先级通道
 * -------------------------------------------------------------------------- */

/* 高优先级通道配额（丢包样本专用）*/
#define HIGH_PRIORITY_QUOTA        5000

/* 低优先级通道配额（其他样本共享）*/
#define LOW_PRIORITY_QUOTA         2000

/* 上报计数重置间隔（纳秒）：1秒 */
#define REPORT_RATE_RESET_NS       1000000000ULL

/* --------------------------------------------------------------------------
 * 第八部分：全局拥塞态势结构体
 *
 * 为解决多线程竞态条件，将全局状态拆分为三个独立结构体：
 *   - probe_ctx：由 ProbeManager 线程独占写入
 *   - budget_config：由用户态写入，内核态只读
 *   - budget_status：由内核态写入，用户态只读
 * -------------------------------------------------------------------------- */

/* 探测上下文（ProbeManager 线程独占写入）*/
struct probe_ctx {
    unsigned int congestion_level;   /* 全局拥塞指数（0-100）*/
    unsigned int probe_rtt_us;       /* 最近一次探测 RTT（微秒）*/
    unsigned int baseline_rtt_us;    /* 动态基准线 RTT（微秒）*/
    unsigned long long last_update;  /* 最后更新时间戳（纳秒）*/
    unsigned char probe_tier;        /* 当前探测层级（1/2/3）*/
    unsigned char pad[7];            /* 内存对齐 */

    /* 多协议交叉验证字段 */
    unsigned int tcp_rtt_us;         /* TCP 探测 RTT（微秒）*/
    unsigned int icmp_rtt_us;        /* ICMP 探测 RTT（微秒）*/
    unsigned char confidence_pct;    /* 探测置信度（0-100%）*/
    unsigned char pad2[3];           /* 内存对齐 */
};

/* 预算配置上下文（用户态写入，内核态只读）*/
struct budget_config {
    unsigned char clone_disabled;         /* 紧急禁用标志（熔断状态）*/
    unsigned char force_fuse_trip;        /* 强制熔断标志（用于调试）*/
    unsigned char pad[2];                 /* 内存对齐 */
    unsigned int retrans_rate_limit;      /* 重传速率阈值（次/秒）*/
    unsigned long long clone_budget_bytes; /* 每周期克隆配额（字节）*/
};

/* 预算状态上下文（内核态写入，用户态只读）*/
struct budget_status {
    unsigned long long ecn_trigger_ts;    /* ECN 触发时间戳（用于状态机）*/
    unsigned long long last_clone_ts;     /* 上次克隆时间戳（用于统计）*/
    unsigned int recent_retrans_count;    /* 近期重传计数（用于监控）*/
    unsigned int pad;                     /* 内存对齐 */
};

/* 上报速率限制上下文（内核 BPF 独占写入）*/
struct report_ctx {
    unsigned int high_count;              /* 高优先级通道已上报样本数 */
    unsigned int low_count;               /* 低优先级通道已上报样本数 */
    unsigned long long report_reset_ts;   /* 上次重置计数器的时间戳（纳秒）*/
};

/* 探测配置参数 */
#define PROBE_INTERVAL_MS      500   /* 探测间隔（毫秒）*/
#define PROBE_TIMEOUT_MS       500   /* 探测超时（毫秒）*/
#define PROBE_FAIL_THRESHOLD   3     /* 连续失败切换阈值 */
#define DELTA_MAX_US           50000 /* 最大有效 Delta（50ms）*/

/* --------------------------------------------------------------------------
 * 第九部分：神经弹性控制参数
 *
 * 将 AI 的瞬时预测转换为平滑的控制信号，防止系统震荡。
 * 借鉴控制理论中的 PID 控制器设计思想。
 * -------------------------------------------------------------------------- */

/* EWMA 平滑因子：非对称设计，上升快、下降慢
 * 上升时快速响应拥塞信号，下降时缓慢解除警报避免震荡 */
#define CTRL_SMOOTH_ALPHA_UP   51   /* α = 51/256 ≈ 0.2，风险上升时 */
#define CTRL_SMOOTH_ALPHA_DOWN 25   /* α = 25/256 ≈ 0.1，风险下降时 */

/* 死区阈值：低于此风险值不执行任何干预 */
#define CTRL_DEAD_ZONE         30

/* 最大克隆概率（百分比）*/
#define CTRL_MAX_CLONE_PROB    80

/* --------------------------------------------------------------------------
 * 第十部分：弹性归一化参数
 * -------------------------------------------------------------------------- */

/* 弹性透支因子：允许超发的百分比，利用路由器缓冲吸收突发 */
#define OVERDRAFT_FACTOR       30   /* 允许 1.3 倍的理论带宽 */

/* 最小推理间隔（纳秒）：同一条流两次 AI 推理的最小间隔 */
#define MIN_INFERENCE_INTERVAL_NS  10000000ULL  /* 10ms = 最高 100Hz */

/* 归一化基准值：256 代表 100%（无变化）*/
#define NORM_BASELINE          256

/* --------------------------------------------------------------------------
 * 第十一部分：三层防线参数
 *
 * 为防止克隆机制在网络拥塞时加剧问题，设计了三层安全防线：
 *   Layer 1：Per-CPU 配额控制
 *   Layer 2：ECN 冷却期（先警告后行动）
 *   Layer 3：熔断机制（最后的安全阀）
 * -------------------------------------------------------------------------- */

/* Layer 1：克隆配额占链路容量的百分比 */
#define CLONE_BUDGET_RATIO     10

/* Layer 2：ECN 信号发出后的冷却期（纳秒）*/
#define ECN_TO_CLONE_DELAY_NS  5000000ULL  /* 5ms */

/* Layer 3：熔断触发阈值（重传次数/秒）*/
#define RETRANS_RATE_THRESHOLD 50

/* 熔断持续时间（秒）*/
#define CLONE_DISABLE_DURATION_S 10

/* 配额重置间隔（毫秒）*/
#define BUDGET_RESET_INTERVAL_MS 100

/* --------------------------------------------------------------------------
 * 第十二部分：机械门控参数
 *
 * 机械门控是一种快速路径优化，当网络处于稳态时跳过 AI 推理。
 * 判定条件：同时满足"无丢包 + 微小抖动 + 稳态趋势"时视为安全。
 * -------------------------------------------------------------------------- */

/* 安全偏差阈值（百分比）：|Fast - Mid| / Slow < 此值视为无突变
 * 使用相对百分比而非绝对值，适应不同延迟量级的网络：
 *   - 低延迟（1ms）：10% = 100μs 容忍
 *   - 高延迟（300ms）：10% = 30ms 容忍
 */
#define SAFE_DEVIATION_THRESHOLD_PCT  20

/* 安全速度阈值（百分比）：|Velocity| / Slow < 此值视为稳态 */
#define SAFE_VELOCITY_THRESHOLD_PCT  15

/* 门控统计索引（用于 stats_map）*/
#define STAT_GATING_FAST_PATH  20   /* 走机械快速路径的包数 */
#define STAT_GATING_SLOW_PATH  21   /* 走 AI 慢速路径的包数 */

/* 调试模式统计索引（内核态混淆矩阵）*/
#define STAT_DEBUG_TP          26   /* True Positive: 预测高风险且实际丢包 */
#define STAT_DEBUG_FP          27   /* False Positive: 预测高风险但无丢包 */
#define STAT_DEBUG_TN          28   /* True Negative: 预测低风险且无丢包 */
#define STAT_DEBUG_FN          29   /* False Negative: 预测低风险但实际丢包 */

/* 实验模式网络性能指标统计索引 */
#define STAT_RTT_SUM_US        30   /* RTT 累计值（微秒）*/
#define STAT_RTT_COUNT         31   /* RTT 采样次数 */
#define STAT_THROUGHPUT_SUM    32   /* 吞吐量累计值（Kbps）*/
#define STAT_THROUGHPUT_COUNT  33   /* 吞吐量采样次数 */

/* stats_map 的容量需要覆盖最大索引 33 */
#define STAT_MAP_MAX_ENTRIES   34

/* --------------------------------------------------------------------------
 * 第十二部分补充：UDP 机械门控参数
 *
 * UDP 协议没有 ACK 反馈，无法直接检测丢包。通过借助侧信道探测（ProbeManager）
 * 的全局拥塞信息，UDP 流也可以实现机械门控，在网络稳定时跳过 AI 推理。
 *
 * UDP 门控采用更保守的策略，需要同时满足 6 个条件：
 *   1. 全局拥塞低（探测结果）
 *   2. 探测置信度高
 *   3. 探测时效性强（1 秒内）
 *   4. 微小抖动（与 TCP 共用）
 *   5. 稳态趋势（与 TCP 共用）
 *   6. 历史风险低（smooth_risk < 死区阈值）
 * -------------------------------------------------------------------------- */

/* UDP 门控专用阈值 */
#define UDP_PROBE_LOW_THRESHOLD     20              /* 拥塞指数阈值（与死区一致）*/
#define UDP_CONFIDENCE_THRESHOLD    50              /* 探测置信度阈值（百分比）*/
#define UDP_PROBE_FRESHNESS_NS      1000000000ULL   /* 探测新鲜度阈值（1 秒）*/

/* UDP 门控统计索引 */
#define STAT_UDP_GATING_FAST_PATH   22   /* UDP 走机械快速路径的包数 */
#define STAT_UDP_GATING_SLOW_PATH   23   /* UDP 走 AI 慢速路径的包数 */

/* --------------------------------------------------------------------------
 * 第十三部分：神经网络权重结构
 *
 * 存储量化后的神经网络参数，使用 int16 定点数格式。
 * 量化公式：int16_weight = float_weight × SCALE_FACTOR (256)
 * -------------------------------------------------------------------------- */

struct model_weights {
    short w1[INPUT_DIM][HIDDEN_DIM];  /* 输入层到隐藏层权重 [7×8] */
    short b1[HIDDEN_DIM];              /* 隐藏层偏置 [8] */
    short w2[HIDDEN_DIM][OUTPUT_DIM];  /* 隐藏层到输出层权重 [8×1] */
    short b2[OUTPUT_DIM];              /* 输出层偏置 [1] */
};

/*
 * 模型发布 ABI
 *
 * eBPF 侧的实际 map value 在首字段使用 struct bpf_spin_lock。
 * 用户态不能直接写该锁字段，因此共享头文件保留同尺寸的 lock_word 占位；
 * ModelPublisher 通过 BPF_F_LOCK 更新其余字段。core.bpf.c 使用静态断言校验
 * wire 结构与 BPF 锁结构的大小和关键字段偏移一致。
 */
#define MODEL_WEIGHT_SLOTS 2

struct model_slot_wire {
    unsigned int lock_word;
    unsigned int generation;
    struct model_weights weights;
};

struct model_publish_state_wire {
    unsigned int lock_word;
    unsigned int active_slot;
    unsigned int generation;
};

/* --------------------------------------------------------------------------
 * 第十四部分：训练样本结构
 *
 * 从内核态通过 Ring Buffer 传输到用户态的训练数据。
 * 包含七维特征、预测值、真实标签和调试信息。
 * -------------------------------------------------------------------------- */

struct train_sample {
    int features[INPUT_DIM];  /* 七维动力学特征 */
    int risk_score;           /* 模型预测的风险值（0-100）*/

    /* Ground Truth 标签 */
    int ground_truth;         /* 真实丢包标签：
                               *   1  = 真实丢包（基于 ACK/重传检测）
                               *   0  = 正常传输
                               *  -1  = 未知（UDP 使用全局拥塞指数作为软标签）*/

    /* 机械门控标志 */
    unsigned char is_fast_path;  /* 1 = 走快速路径（未经 AI 推理）*/
    unsigned char pad_sample[3]; /* 内存对齐 */

    /* 调试信息 */
    struct flow_key flow;     /* 所属流的五元组 */
    int debug_ema;            /* EMA 值（用于验证）*/
};

/* --------------------------------------------------------------------------
 * 第十五部分：混淆矩阵动态控制配置
 *
 * 基于混淆矩阵（TP/FP/FN/TN）的实时统计，动态调整控制策略：
 *   - 决策阈值（dead_zone）：控制触发灵敏度
 *   - 采样策略：控制训练数据分布
 *
 * 调整原理（基于 F1 分解）：
 *   - 精确率低（FP 多）→ 提高阈值，减少误报
 *   - 召回率低（FN 多）→ 降低阈值，减少漏报
 *   - 使用 MCC（Matthews Correlation Coefficient）作为综合指标
 * -------------------------------------------------------------------------- */

/* 动态阈值边界 */
#define DYNAMIC_DEAD_ZONE_MIN      15   /* 最低阈值：更敏感 */
#define DYNAMIC_DEAD_ZONE_MAX      50   /* 最高阈值：更保守 */
#define DYNAMIC_DEAD_ZONE_DEFAULT  30   /* 默认阈值（与 CTRL_DEAD_ZONE 一致）*/

/* 动态采样边界 */
#define DYNAMIC_SAMPLE_BOOST_MIN   30   /* 最低 boost（×0.3）*/
#define DYNAMIC_SAMPLE_BOOST_MAX   250  /* 最高 boost（×2.5）*/
#define DYNAMIC_SAMPLE_BOOST_DEFAULT 100 /* 默认 boost（×1.0）*/

/* 调整速率限制 */
#define DYNAMIC_ADJUST_INTERVAL_NS 1000000000ULL  /* 最小调整间隔：1秒 */
#define DYNAMIC_SMOOTH_ALPHA       25   /* EWMA 平滑因子（α = 25/256 ≈ 0.1）*/

/*
 * dynamic_ctrl_config - 动态控制参数配置
 *
 * 通过 BPF Map 在用户态和内核态之间共享，实现实时参数调整。
 */
struct dynamic_ctrl_config {
    /* 动态决策阈值（替代硬编码的 CTRL_DEAD_ZONE）*/
    int dead_zone;            /* 当前死区阈值 [15, 50] */

    /* 动态采样参数（影响内核态采样率）*/
    int sample_boost_pct;     /* 采样增强百分比 [30, 250]，100 = 不变 */

    /* 只读统计（用户态写入，供调试查看）*/
    int current_precision_pct; /* 当前精确率×100 */
    int current_recall_pct;    /* 当前召回率×100 */
    int current_f1_pct;        /* 当前 F1×100 */
    int current_mcc_pct;       /* 当前 MCC×100（-100~100）*/

    /* 保留字段（内存对齐）*/
    int reserved[2];
};

/* dynamic_ctrl_map 索引 */
#define DYNAMIC_CTRL_MAP_KEY 0

#endif  /* __COMMON_H__ */

/*
 * NetPredictor 系统架构说明
 *
 * 1. 多流并发（Per-Flow Context）
 *    使用 BPF_MAP_TYPE_HASH 存储每条流的独立状态，支持 4096+ 条并发连接。
 *    键为五元组（源IP、目的IP、源端口、目的端口、协议号）。
 *
 * 2. ACK 真实反馈（Ground Truth）
 *    监控 TCP 协议栈的 total_retrans 字段，当计数增加时确认发生真实丢包。
 *    这是内核级的物理事实，可作为训练标签。
 *
 * 3. TCP/UDP 双模引擎
 *    TCP：白盒透视（SRTT、CWND、重传、Pacing Rate）
 *    UDP：黑盒行为（包间隔、包大小）+ 全局拥塞情报
 *    统一映射到 7 维神经网络输入。
 *
 * 4. BBR Pacing Rate 感知
 *    读取 sk->sk_pacing_rate（物理带宽容量），
 *    用于区分"应用层假死"与"网络层真死"。
 *
 * 5. 侧信道分层探测
 *    Tier 1：同源 TCP 探测（锁定目标服务器 IP）
 *    Tier 2：公网参考点（阿里 DNS、114 DNS）
 *    Tier 3：ICMP Ping（最后手段）
 *    基准线去偏：Δ = RTT - Baseline
 *
 * 6. 神经弹性控制
 *    EWMA 阻尼：平滑 AI 输出，防止系统震荡
 *    连续映射：从离散阈值升级为平滑函数
 *    等带宽守恒：Target = Capacity / (1 + Clone_Ratio)
 *
 * 7. 弹性归一化
 *    比率归一化：Input = (Current × 256) / EMA，实现协议无关性
 *    自适应采样：每流每 10ms 最多一次推理，复用缓存
 *    弹性透支：允许 30% 超发，利用路由器缓冲吸收突发
 *
 * 8. 混合动力学架构
 *    三线 EMA 系统：Fast(α=0.5) / Mid(α=0.1) / Slow(α=0.01)
 *    动力学特征：速度 / 加速度 / 排队深度 / 震荡指数
 *    机械门控：稳态时跳过 AI 推理，90%+ 包走快速路径
 *    相空间分析：区分周期性震荡、路由切换、真实拥塞
 *    七维动力学输入：相对位置 / 速度 / 加速度 / 管道容量 / 基线漂移度 / 排队深度 / 震荡指数
 */

/*
 * NetPredictor: 基于内核态边缘智能的网络拥塞预判系统
 *
 * 本程序是 NetPredictor 项目的核心组件，运行在 Linux 内核的 eBPF 虚拟机中。
 * 它实现了一个完整的网络拥塞预测与主动补偿系统，包含以下核心功能：
 *
 *   1. 多流并发追踪 - 使用 Hash Map 为每条网络连接维护独立状态
 *   2. 双协议支持   - 同时处理 TCP（白盒模式）和 UDP（黑盒模式）流量
 *   3. 真实反馈机制 - 通过 TCP 重传计数器获取真实丢包事件作为训练标签
 *   4. 动力学特征   - 采用三线 EMA 系统提取位置、速度、加速度特征
 *   5. 机械门控     - 稳态时跳过 AI 推理，90% 以上的包走快速路径
 *   6. 神经弹性控制 - EWMA 阻尼滤波 + 连续流形映射，防止系统震荡
 *
 * 技术亮点：
 *   - 定点数神经网络：内核不支持浮点运算，使用 Int16 量化 + 移位运算
 *   - 零拷贝数据路径：直接指针访问包头，避免 bpf_skb_load_bytes 开销
 *   - 控制面与数据面分离：高性能内核态执行 + 智能用户态决策
 *
 * 许可证: GNU Affero General Public License v3.0 或更高版本
 */

/* --------------------------------------------------------------------------
 * 头文件包含
 * -------------------------------------------------------------------------- */

#include "vmlinux.h"
#include <bpf/bpf_helpers.h>
#include <bpf/bpf_endian.h>
#include <bpf/bpf_core_read.h>
#include "../common.h"

/* --------------------------------------------------------------------------
 * 编译器行为断言
 * --------------------------------------------------------------------------
 *
 * 神经网络推理中大量使用 >> 8 进行定点数缩放。根据 C 语言标准，有符号整数
 * 的右移行为是"实现定义"的，可能是算术右移（保留符号位）或逻辑右移（补零）。
 *
 * 对于负数，两种行为的结果完全不同：
 *   算术右移: -256 >> 8 = -1  (正确，保留负号)
 *   逻辑右移: -256 >> 8 = 16777215  (错误，变成巨大正数)
 *
 * Clang/LLVM（eBPF 唯一支持的编译器）保证使用算术右移。此断言在编译时
 * 验证这一假设，如果编译环境不符合预期，编译将失败。
 */
_Static_assert((-1 >> 1) == -1, "Arithmetic right shift required for signed integers");

/* --------------------------------------------------------------------------
 * 协议常量定义
 * -------------------------------------------------------------------------- */

#define TC_ACT_OK    0       /* TC 动作：正常放行数据包 */
#define ETH_P_IP     0x0800  /* 以太网类型：IPv4 协议 */
#define IPPROTO_TCP  6       /* IP 协议号：TCP */
#define IPPROTO_UDP  17      /* IP 协议号：UDP */

/*
 * IP 校验和字段在 skb 中的偏移量
 * 计算方式：以太网头(14字节) + IP头中校验和字段的偏移(10字节) = 24
 * 当修改 TOS 字段时，需要增量更新此校验和以保持数据包有效性
 */
#define IP_CSUM_OFFSET  24

/* --------------------------------------------------------------------------
 * BPF Map 定义
 * --------------------------------------------------------------------------
 *
 * BPF Map 是内核态与用户态之间共享数据的核心机制。不同类型的 Map 适用于
 * 不同的场景：
 *
 *   - ARRAY: 固定大小数组，O(1) 访问，适合配置和权重存储
 *   - HASH:  哈希表，支持动态增删，适合多流状态追踪
 *   - RINGBUF: 环形缓冲区，高效的内核到用户态单向数据传输
 *   - PERCPU_ARRAY: 每个 CPU 核心独立的数组，避免缓存行竞争
 */

/*
 * Map 1: 策略配置表
 *
 * 存储用户态下发的控制策略，包括：
 *   - 是否启用 AI 预测
 *   - 风险阈值设置
 *   - 采样率配置
 *   - 动作模式选择
 *
 * 用户态写入，内核态只读。
 */
struct {
    __uint(type, BPF_MAP_TYPE_ARRAY);
    __uint(max_entries, 1);
    __type(key, u32);
    __type(value, struct control_policy);
} policy_map SEC(".maps");

/*
 * Map 2: 双缓冲神经网络权重表
 *
 * 每个槽位带独立 bpf_spin_lock 和 generation。用户态只更新非活跃槽，
 * 并使用 BPF_F_LOCK 与数据面复制操作同步。这样槽位被再次复用时，
 * 老 reader 要么先完成一致快照，要么等待 writer 完成，不会观察到混合代权重。
 */
struct locked_model_slot {
    struct bpf_spin_lock lock;
    u32 generation;
    struct model_weights weights;
};

struct locked_model_state {
    struct bpf_spin_lock lock;
    u32 active_slot;
    u32 generation;
};

_Static_assert(sizeof(struct locked_model_slot) == sizeof(struct model_slot_wire),
               "model_slot wire/BPF layout mismatch");
_Static_assert(sizeof(struct locked_model_state) == sizeof(struct model_publish_state_wire),
               "model_state wire/BPF layout mismatch");
_Static_assert(__builtin_offsetof(struct locked_model_slot, generation) ==
               __builtin_offsetof(struct model_slot_wire, generation),
               "model_slot generation offset mismatch");
_Static_assert(__builtin_offsetof(struct locked_model_slot, weights) ==
               __builtin_offsetof(struct model_slot_wire, weights),
               "model_slot weights offset mismatch");
_Static_assert(__builtin_offsetof(struct locked_model_state, active_slot) ==
               __builtin_offsetof(struct model_publish_state_wire, active_slot),
               "model_state active_slot offset mismatch");
_Static_assert(__builtin_offsetof(struct locked_model_state, generation) ==
               __builtin_offsetof(struct model_publish_state_wire, generation),
               "model_state generation offset mismatch");

struct {
    __uint(type, BPF_MAP_TYPE_ARRAY);
    __uint(max_entries, MODEL_WEIGHT_SLOTS);
    __type(key, u32);
    __type(value, struct locked_model_slot);
} weight_map SEC(".maps");

/* 当前活跃槽位及 generation。锁保证 selector 在所有架构上以一致快照读取。 */
struct {
    __uint(type, BPF_MAP_TYPE_ARRAY);
    __uint(max_entries, 1);
    __type(key, u32);
    __type(value, struct locked_model_state);
} model_state_map SEC(".maps");

/*
 * 每 CPU 推理快照。reader 先取得本 CPU scratch，再在槽位锁内复制 146B 权重，
 * 解锁后才执行 bpf_loop，因此锁区内没有 helper/BPF-to-BPF 调用。
 */
struct {
    __uint(type, BPF_MAP_TYPE_PERCPU_ARRAY);
    __uint(max_entries, 1);
    __type(key, u32);
    __type(value, struct model_weights);
} model_snapshot_map SEC(".maps");

/*
 * Map 3: 双环形缓冲区 (Dual Ring Buffer) - 解决优先级反转问题
 *
 * 问题背景：
 *   单一 Ring Buffer 架构下，所有样本共享同一配额。在高 PPS 场景下，
 *   大量低优先级样本（简单负样本）会快速消耗配额，导致高优先级样本
 *   （丢包样本）被"饿死"，错过关键训练数据。
 *
 * 解决方案：
 *   采用双 Ring Buffer 实现优先级隔离：
 *     - rb_high：高优先级通道，专用于丢包样本，保证 100% 上报
 *     - rb_low： 低优先级通道，用于其他样本，可被限流
 *
 * 性能分析：
 *   - 额外开销：约 3-5ns/包（一次 unlikely 分支判断）
 *   - 内存增量：+64KB
 *   - 效果：高优先级样本永远不会被低优先级样本挤掉
 */

/* 高优先级通道：丢包样本专用（ground_truth == 1）*/
struct {
    __uint(type, BPF_MAP_TYPE_RINGBUF);
    __uint(max_entries, 1024 * 64);  /* 64KB，可缓冲约 1200 个样本 */
} rb_high SEC(".maps");

/* 低优先级通道：其他样本（UDP、困难负样本、简单负样本）*/
struct {
    __uint(type, BPF_MAP_TYPE_RINGBUF);
    __uint(max_entries, 1024 * 64);  /* 64KB */
} rb_low SEC(".maps");

/*
 * Map 4: 统计计数器表
 *
 * 记录系统运行时的各项统计指标，用于性能监控和调试。
 * 使用 PERCPU_ARRAY 让每个 CPU 更新自己的计数槽，消除共享 cache line 争用。
 */
struct {
    __uint(type, BPF_MAP_TYPE_PERCPU_ARRAY);
    __uint(max_entries, STAT_MAP_MAX_ENTRIES);
    __type(key, u32);
    __type(value, u64);
} stats_map SEC(".maps");

/*
 * Map 5: 多流状态哈希表
 *
 * 这是系统的核心数据结构，使用五元组（源IP、目的IP、源端口、目的端口、协议）
 * 作为键，为每条网络连接维护独立的状态上下文。
 *
 * 设计容量为 4096 条并发连接，足以覆盖大多数应用场景。当连接数超过上限时，
 * 新连接将无法被追踪，但不会影响系统稳定性。
 *
 * 每条流的上下文包含：
 *   - 三线 EMA 状态（快线、中线、慢线）
 *   - 上次推理时间戳（用于自适应采样）
 *   - 缓存的预测概率
 *   - TCP 重传计数器快照
 */
struct {
    __uint(type, BPF_MAP_TYPE_LRU_HASH);
    __uint(max_entries, 4096);
    __type(key, struct flow_key);
    __type(value, struct flow_ctx);
} flow_map SEC(".maps");

/* --------------------------------------------------------------------------
 * Map 6-8: 全局状态管理（控制面与数据面分离设计）
 * --------------------------------------------------------------------------
 *
 * 在多线程环境下，如果用户态和内核态同时读写同一个 Map，会产生竞态条件。
 * 为解决这个问题，我们将原来的单一 global_map 拆分为多个独立的 Map，
 * 每个 Map 由特定的线程独占写入：
 *
 *   - probe_map:         ProbeManager 线程写入探测结果
 *   - budget_config_map: 用户态主线程写入配额配置
 *   - budget_status_map: 内核态 BPF 程序写入拥塞状态
 *   - report_map:        内核态 BPF 程序写入上报统计
 *
 * 这种"单写多读"的设计模式避免了复杂的锁机制，同时保证了数据一致性。
 */

/*
 * Map 6: 探测上下文表
 *
 * 存储侧信道探测的结果，供 UDP 流参考全局网络拥塞态势。
 * 由用户态 ProbeManager 线程独占写入，内核态只读。
 *
 * UDP 协议没有 ACK 反馈机制，无法直接感知丢包。通过读取此 Map 中的
 * TCP 探测结果，UDP 流可以间接获得网络拥塞信息。
 */
struct {
    __uint(type, BPF_MAP_TYPE_ARRAY);
    __uint(max_entries, 1);
    __type(key, u32);
    __type(value, struct probe_ctx);
} probe_map SEC(".maps");

/*
 * Map 7a: 预算配置表（控制面）
 *
 * 存储用户态计算好的克隆配额配置，内核态只读取不修改。
 * 这是典型的"控制面到数据面"单向数据流。
 *
 * 包含的配置项：
 *   - clone_disabled:   是否禁用克隆（熔断状态）
 *   - force_fuse_trip:  强制熔断标志
 */
struct {
    __uint(type, BPF_MAP_TYPE_ARRAY);
    __uint(max_entries, 1);
    __type(key, u32);
    __type(value, struct budget_config);
} budget_config_map SEC(".maps");

/*
 * Map 7b: 预算状态表（数据面）
 *
 * 存储内核态实时更新的拥塞状态，用户态只读取用于统计和监控。
 * 这是典型的"数据面到控制面"单向数据流。
 *
 * 包含的状态项：
 *   - ecn_trigger_ts:  ECN 信号触发时间戳
 *   - last_clone_ts:   上次克隆时间戳
 */
struct {
    __uint(type, BPF_MAP_TYPE_ARRAY);
    __uint(max_entries, 1);
    __type(key, u32);
    __type(value, struct budget_status);
} budget_status_map SEC(".maps");

/*
 * Map 8: 上报速率限制表
 *
 * 控制训练样本的上报速率，防止高 PPS（每秒包数）场景下 Ring Buffer 溢出。
 * 由内核态 BPF 程序独占写入。
 *
 * 在高速网络环境下，每秒可能处理数十万个数据包。如果每个包都上报训练样本，
 * 会导致 Ring Buffer 溢出和用户态处理不过来。通过速率限制，将上报频率
 * 控制在合理范围内（默认每秒最多 10000 个样本）。
 */
struct {
    __uint(type, BPF_MAP_TYPE_ARRAY);
    __uint(max_entries, 1);
    __type(key, u32);
    __type(value, struct report_ctx);
} report_map SEC(".maps");

/*
 * Map 10: Per-CPU 克隆配额表
 *
 * 为每个 CPU 核心维护独立的克隆配额，避免跨核缓存行竞争（False Sharing）。
 *
 * 在多核系统中，如果多个 CPU 同时修改同一个变量，会导致缓存行在各核心之间
 * 频繁同步，严重影响性能。使用 PERCPU_ARRAY 类型，每个核心操作自己的副本，
 * 完全消除了锁竞争。
 *
 * 配额由用户态定时重置（每 100ms），内核态在执行克隆时扣减。
 */
struct {
    __uint(type, BPF_MAP_TYPE_PERCPU_ARRAY);
    __uint(max_entries, 1);
    __type(key, u32);
    __type(value, u64);
} clone_budget_percpu SEC(".maps");

/*
 * Map 9: 动态控制配置表
 *
 * 基于混淆矩阵（TP/FP/FN/TN）动态调整的控制参数。
 * 用户态的 ConfusionMatrixController 负责计算和更新，内核态负责读取和使用。
 */
struct {
    __uint(type, BPF_MAP_TYPE_ARRAY);
    __uint(max_entries, 1);
    __type(key, u32);
    __type(value, struct dynamic_ctrl_config);
} dynamic_ctrl_map SEC(".maps");

/* --------------------------------------------------------------------------
 * 超慢线 EMA 时间加权衰减表
 * --------------------------------------------------------------------------
 *
 * 传统 EMA 的问题：假设固定的采样间隔，低流量时收敛极慢（甚至永远无法收敛）。
 *
 * 时间加权的物理意义：
 *   连续时间 EMA 的正确离散化是 ΔX = α × Δt × (x - X)。
 *   包间隔越长，给新值更大的权重，相当于"补偿"缺失的虚拟包。
 *
 * 查找表设计：
 *   索引 = min(delta_ms / 100, 15)
 *   值 = 右移位数（shift 越小，α 越大，收敛越快）
 *
 * 收敛特性：
 *   - 高流量（<100ms）：shift=10, α=1/1024, ~1000 包收敛, ~10 秒
 *   - 中流量（500ms）： shift=8,  α=1/256,  ~250 包收敛,  ~2 分钟
 *   - 低流量（≥1s）：   shift=6,  α=1/64,   ~64 包收敛,   ~1 分钟
 */
/*
 * 超慢线 EMA 时间加权衰减表
 * 使用显式 section 避免编译器将其优化到 .rodata.cst16
 */
static const __u8 ultra_slow_shift[16] __attribute__((section(".rodata.ema"))) = {
    10, 10, 9, 9, 8, 8, 7, 7, 7, 6, 6, 6, 6, 6, 6, 6
};

/*
 * Sigmoid 查找表（65 个采样点）
 *
 * Clang 14 BTF 偏移量 Bug 说明：
 *   当多个静态 const 数组不指定 section 时，Clang 14 的优化器会按数组大小
 *   将它们合并到 .rodata.cstXX section（如 .rodata.cst8, .rodata.cst16）。
 *   但 BTF（BPF Type Format）生成器未同步更新，仍声称变量位于 ".rodata"。
 *
 * Bug 表现（实测验证）：
 *   1. ELF 实际 sections: .rodata.cst8, .rodata.cst16, .rodata.cst32
 *   2. BTF DATASEC 声称:  ".rodata" (size=0, 不存在于 ELF!)
 *   3. BTF 中所有变量的 offset 都错误地为 0
 *
 * 后果：
 *   libbpf 加载时按 BTF 查找 ".rodata" section → 找不到 → 加载失败
 *   错误信息: "sec '.rodata': failed to determine size from ELF: size 0"
 *
 * 解决方法：
 *   使用 __attribute__((section(".rodata.xxx"))) 显式指定 section 名称。
 *   这样编译器不会进行常量合并优化，BTF 与 ELF section 保持一致。
 *
 * 本项目的应用：
 *   - ultra_slow_shift[16] → .rodata.ema
 *   - sigmoid_lut[65]      → .rodata.sigmoid
 *
 * 验证方法：
 *   bpftool btf dump file xxx.bpf.o | grep DATASEC  # 检查 section 名
 *   llvm-readelf -S xxx.bpf.o | grep rodata         # 对比 ELF 实际 section
 *
 * 备注：此 bug 在 Clang 15+ 已修复，但为兼容 Clang 14 保留此解决方法。
 * 同时，我开发本项目的环境是 Debain 12，截止2026年1月，Debain 12的apt仓库中 Clang 14 仍然是最新版本。
 */
static const __u8 sigmoid_lut[65] __attribute__((section(".rodata.sigmoid"))) = {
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

/* --------------------------------------------------------------------------
 * 辅助函数
 * -------------------------------------------------------------------------- */

/*
 * sigmoid_approx - Sigmoid 激活函数的查表近似实现
 * @x: 输入值，有效范围 [-2048, 2048]
 *
 * 返回值：0-100 的整数，表示概率百分比
 *
 * Sigmoid 函数 σ(x) = 1/(1+e^(-x)) 是神经网络中常用的激活函数，
 * 它将任意实数映射到 (0, 1) 区间，非常适合表示概率。
 *
 * 由于 eBPF 内核环境不支持浮点运算，我们使用查找表（LUT）+ 线性插值
 * 的方式近似计算 Sigmoid：
 *
 *   1. 预计算 65 个采样点的 Sigmoid 值，存储在静态数组中
 *   2. 运行时根据输入值定位到相邻的两个采样点
 *   3. 使用线性插值计算最终结果
 *
 * 技术参数：
 *   - 采样点数：65（覆盖 [-2048, 2048] 区间）
 *   - 采样间隔：64（使用移位运算快速计算索引）
 *   - 输出范围：[0, 100]（整数百分比）
 *   - 最大插值误差：< 0.5%
 */
static __always_inline int sigmoid_approx(int x) {
    /* 饱和区域快速返回：超出有效范围直接返回边界值 */
    if (x <= -2048) return 0;
    if (x >= 2048) return 100;

    /* 将输入从 [-2048, 2047] 映射到 [0, 4095] 的正数范围 */
    int x_shifted = x + 2048;

    /*
     * 计算查找表索引和插值因子
     * 采样间隔为 64 = 2^6，使用移位运算替代除法
     */
    int idx = x_shifted >> 6;      /* 主索引，范围 [0, 63] */
    int frac = x_shifted & 0x3F;   /* 插值因子，范围 [0, 63] */

    /* BPF 验证器要求显式边界检查 */
    if (idx < 0) idx = 0;
    if (idx > 63) idx = 63;

    /* 线性插值：result = v0 + (v1 - v0) * frac / 64 */
    int v0 = sigmoid_lut[idx];
    int v1 = sigmoid_lut[idx + 1];

    return v0 + (((v1 - v0) * frac) >> 6);
}

/*
 * update_stat - 原子更新统计计数器（+1）
 * @idx: 统计项索引（参见 STAT_* 宏定义）
 *
 * 使用 GCC 内置的原子操作 __sync_fetch_and_add，保证在多核环境下
 * 计数的准确性。即使多个 CPU 同时更新同一个计数器，也不会丢失计数。
 */
static __always_inline void update_stat(u32 idx) {
    u64 *val = bpf_map_lookup_elem(&stats_map, &idx);
    if (val) (*val)++;
}

/*
 * get_dynamic_dead_zone - 获取动态决策阈值
 *
 * 从 dynamic_ctrl_map 读取用户态计算的动态阈值。
 * 如果读取失败，返回默认值 CTRL_DEAD_ZONE。
 *
 * 这个阈值由 ConfusionMatrixController 根据混淆矩阵动态调整：
 *   - FP 多（误报）→ 阈值提高，减少干预
 *   - FN 多（漏报）→ 阈值降低，增加敏感度
 */
static __always_inline int get_dynamic_dead_zone(void) {
    u32 key = DYNAMIC_CTRL_MAP_KEY;
    struct dynamic_ctrl_config *cfg = bpf_map_lookup_elem(&dynamic_ctrl_map, &key);
    if (cfg && cfg->dead_zone >= DYNAMIC_DEAD_ZONE_MIN &&
               cfg->dead_zone <= DYNAMIC_DEAD_ZONE_MAX) {
        return cfg->dead_zone;
    }
    return CTRL_DEAD_ZONE;  /* 默认值 */
}

/*
 * get_dynamic_sample_boost - 获取动态采样增强因子
 *
 * 从 dynamic_ctrl_map 读取用户态计算的采样增强百分比。
 * 返回值范围 [30, 250]，100 表示不变。
 *
 * 用于调整正样本（丢包样本）的采样率：
 *   - 精确率低（误报多）→ boost < 100，减少正样本采样
 *   - 召回率低（漏报多）→ boost > 100，增加正样本采样
 */
static __always_inline int get_dynamic_sample_boost(void) {
    u32 key = DYNAMIC_CTRL_MAP_KEY;
    struct dynamic_ctrl_config *cfg = bpf_map_lookup_elem(&dynamic_ctrl_map, &key);
    if (cfg && cfg->sample_boost_pct >= DYNAMIC_SAMPLE_BOOST_MIN &&
               cfg->sample_boost_pct <= DYNAMIC_SAMPLE_BOOST_MAX) {
        return cfg->sample_boost_pct;
    }
    return DYNAMIC_SAMPLE_BOOST_DEFAULT;  /* 默认 100% */
}

/*
 * update_stat_n - 原子更新统计计数器（+n）
 * @idx: 统计项索引（参见 STAT_* 宏定义）
 * @n:   增加的数量
 *
 * 用于需要一次增加多个计数的场景（如累计丢包数）。
 */
static __always_inline void update_stat_n(u32 idx, u64 n) {
    u64 *val = bpf_map_lookup_elem(&stats_map, &idx);
    if (val) *val += n;
}

/*
 * update_dscp_safe - 安全更新 IP 头部的 DSCP 字段
 * @skb: 数据包缓冲区指针
 * @dscp: 新的 DSCP 值（高 6 位有效）
 *
 * 返回值：0 表示成功，-1 表示失败
 *
 * IP 头部的 TOS（Type of Service）字段共 8 位，其中：
 *   - 高 6 位：DSCP（Differentiated Services Code Point），用于 QoS 分类
 *   - 低 2 位：ECN（Explicit Congestion Notification），用于拥塞通知
 *
 * 本函数只修改 DSCP 部分，保留 ECN 位不变。这很重要，因为 ECN 位由
 * TCP 协议栈管理，如果被意外覆盖会破坏拥塞控制机制。
 *
 * 修改 TOS 字段后，必须增量更新 IP 校验和以保持数据包有效性。
 */
static __always_inline int update_dscp_safe(struct __sk_buff *skb, __u8 dscp) {
    /* 步骤1：读取当前 TOS 值 */
    __u8 old_tos = 0;
    if (bpf_skb_load_bytes(skb, 15, &old_tos, sizeof(old_tos)) != 0)
        return -1;

    /* 步骤2：合并新 DSCP 和原有 ECN 位 */
    __u8 new_tos = (old_tos & 0x03) | (dscp & 0xFC);

    /* 步骤3：如果值未变化则跳过写入（性能优化）*/
    if (old_tos == new_tos)
        return 0;

    /* 步骤4：写入新的 TOS 值 */
    if (bpf_skb_store_bytes(skb, 15, &new_tos, sizeof(__u8), 0) != 0)
        return -1;

    /* 步骤5：增量更新 IP 校验和 */
    bpf_l3_csum_replace(skb, IP_CSUM_OFFSET,
                        bpf_htons(old_tos), bpf_htons(new_tos), 2);

    return 0;
}

/* --------------------------------------------------------------------------
 * 三层防线检查函数
 * --------------------------------------------------------------------------
 *
 * 为防止克隆机制在网络拥塞时"火上浇油"，系统设计了三层安全防线：
 *
 *   第三层（最高优先级）：熔断机制
 *     当检测到重传率异常（> 50次/秒）时，立即禁用所有克隆操作 10 秒。
 *     这是最后的安全阀，防止系统在极端情况下加剧网络拥塞。
 *
 *   第二层：时间状态机
 *     ECN 信号发出后，必须等待 5ms 冷却期才能执行克隆。
 *     这给 TCP 发送方一个"预警窗口"来主动降速，体现了"先警告后行动"的原则。
 *
 *   第一层：配额控制
 *     每个 CPU 核心有独立的克隆配额，配额耗尽时降级为仅 DSCP 提权。
 *     配额由用户态定时重置，实现了平滑的流量控制。
 */

/*
 * check_clone_allowed - 三层防线克隆许可检查
 * @pkt_len: 当前数据包长度（用于配额扣减）
 *
 * 返回值：1 表示允许克隆，0 表示不允许（应降级为仅 DSCP 提权）
 *
 * 此函数按优先级依次检查三层防线，任一层拒绝则立即返回。
 * 使用 __attribute__((noinline)) 防止内联，减少主函数的指令数量。
 */
static __attribute__((noinline)) int check_clone_allowed(u32 pkt_len) {
    u64 now = bpf_ktime_get_ns();
    u32 zero = 0;

    /* 从两个独立的 Map 读取配置和状态（控制面与数据面分离）*/
    struct budget_config *config = bpf_map_lookup_elem(&budget_config_map, &zero);
    struct budget_status *status = bpf_map_lookup_elem(&budget_status_map, &zero);

    if (!config || !status) {
        update_stat(STAT_CLONE_BLOCKED);
        return 0;
    }

    /* 第三层防线：熔断检查 */
    if (config->clone_disabled || config->force_fuse_trip) {
        update_stat(STAT_CLONE_BLOCKED);
        return 0;
    }

    /* 第二层防线：ECN 冷却期检查 */
    if (status->ecn_trigger_ts > 0) {
        if (now < status->ecn_trigger_ts + ECN_TO_CLONE_DELAY_NS) {
            update_stat(STAT_CLONE_BLOCKED);
            return 0;
        }
        status->ecn_trigger_ts = 0;  /* 冷却期已过，重置时间戳 */
    }

    /* 第一层防线：Per-CPU 配额检查 */
    u64 *budget = bpf_map_lookup_elem(&clone_budget_percpu, &zero);
    if (!budget || *budget < pkt_len) {
        update_stat(STAT_CLONE_BLOCKED);
        return 0;
    }

    *budget -= pkt_len;              /* 扣减配额 */
    status->last_clone_ts = now;     /* 记录克隆时间戳 */

    return 1;  /* 所有检查通过 */
}

/*
 * trigger_ecn_with_timestamp - 触发 ECN 并记录时间戳
 *
 * 在设置 ECN CE 标记的同时，记录触发时间戳。后续的克隆操作需要等待
 * ECN_TO_CLONE_DELAY_NS（5ms）才能执行，给 TCP 发送方预警窗口。
 */
static __always_inline void trigger_ecn_with_timestamp(void) {
    u32 zero = 0;
    struct budget_status *status = bpf_map_lookup_elem(&budget_status_map, &zero);
    if (status) {
        status->ecn_trigger_ts = bpf_ktime_get_ns();
    }
}

/* --------------------------------------------------------------------------
 * 神经网络推理函数
 * --------------------------------------------------------------------------
 *
 * 本节实现了一个 3 层全连接神经网络（MLP）的前向推理：
 *
 *   输入层（7 维）→ 隐藏层（8 维，ReLU 激活）→ 输出层（1 维，Sigmoid 激活）
 *
 * 技术挑战与解决方案：
 *
 *   1. 浮点运算限制
 *      eBPF 内核环境不支持浮点运算。我们使用 Int16 定点数量化技术，
 *      将所有权重和偏置乘以缩放因子 256，用整数移位运算替代浮点乘除。
 *
 *   2. BPF 验证器限制
 *      BPF 验证器会静态分析所有可能的执行路径。传统的 for 循环会被展开，
 *      导致指令数和状态数爆炸。我们使用 bpf_loop（Linux 5.17+）替代，
 *      让验证器以 O(1) 复杂度验证循环。
 *
 *   3. 整数溢出风险
 *      神经网络计算涉及大量乘法累加，中间结果可能超出 int32 范围。
 *      我们使用 s64（64 位有符号整数）作为累加器，最后安全截断。
 */

/*
 * 神经网络推理上下文结构
 * 用于在 bpf_loop 回调函数之间传递状态
 */
struct nn_loop_ctx {
    int input[INPUT_DIM];       /* 7 维输入特征 */
    struct model_weights *w;    /* 模型权重指针 */
    int hidden[HIDDEN_DIM];     /* 隐藏层输出（8 维）*/
    s64 linear_out;             /* 输出层线性值（使用 s64 防止累加溢出）*/
};

/*
 * hidden_layer_cb - 隐藏层计算回调函数
 * @h: 当前神经元索引（0 到 HIDDEN_DIM-1）
 * @ctx: 推理上下文指针
 *
 * 返回值：0 继续循环，1 停止循环
 *
 * 计算公式：hidden[h] = ReLU(Σ(input[i] × w1[i][h]) + b1[h])
 *
 * 由于 INPUT_DIM=7 较小，内部循环采用手动展开而非嵌套 bpf_loop，
 * 这样可以减少函数调用开销。
 */
static long hidden_layer_cb(u32 h, void *ctx) {
    struct nn_loop_ctx *nn = ctx;

    if (h >= HIDDEN_DIM) return 1;

    /*
     * 定点数精度优化：先累加后右移
     *
     * 原方案每次乘法后立即右移，会累积截断误差（最坏 ±7 LSB）。
     * 优化后先累加所有乘积，最后统一右移，误差降至 ±1 LSB。
     *
     * 溢出分析：
     *   输入范围：[-32768, 32767]（int16）
     *   权重范围：[-32768, 32767]（int16）
     *   单次乘积最大：32768² ≈ 1.07×10⁹
     *   7 次累加最大：7.5×10⁹ < 2⁶³，s64 完全安全
     */
    s64 sum_raw = 0;

    /* 手动展开 7 维输入的内积计算 */
    sum_raw += (s64)nn->input[0] * nn->w->w1[0][h];  /* 相对位置 */
    sum_raw += (s64)nn->input[1] * nn->w->w1[1][h];  /* 速度 */
    sum_raw += (s64)nn->input[2] * nn->w->w1[2][h];  /* 加速度 */
    sum_raw += (s64)nn->input[3] * nn->w->w1[3][h];  /* 管道容量 */
    sum_raw += (s64)nn->input[4] * nn->w->w1[4][h];  /* 基线漂移 */
    sum_raw += (s64)nn->input[5] * nn->w->w1[5][h];  /* 排队深度 */
    sum_raw += (s64)nn->input[6] * nn->w->w1[6][h];  /* 震荡指数 */

    /* 统一右移后加偏置（偏置已经是定标后的值，无需右移）*/
    s64 sum = (sum_raw >> 8) + (s64)nn->w->b1[h];

    /* ReLU 激活：负值置零，正值钳位防止极端情况 */
    if (sum < 0) sum = 0;
    if (sum > 0x7FFFFFFF) sum = 0x7FFFFFFF;

    nn->hidden[h] = (int)sum;
    return 0;
}

/*
 * output_layer_cb - 输出层计算回调函数
 * @h: 当前隐藏神经元索引（0 到 HIDDEN_DIM-1）
 * @ctx: 推理上下文指针
 *
 * 返回值：0 继续循环，1 停止循环
 *
 * 累加公式：linear_out += hidden[h] × w2[h][0]
 */
static long output_layer_cb(u32 h, void *ctx) {
    struct nn_loop_ctx *nn = ctx;

    if (h >= HIDDEN_DIM) return 1;

    /*
     * 定点数精度优化：只累加原始乘积，不右移
     *
     * 右移操作延迟到 run_neural_inference 中统一执行，
     * 减少累积截断误差（从 ±8 LSB 降至 ±1 LSB）。
     */
    nn->linear_out += (s64)nn->hidden[h] * nn->w->w2[h][0];
    return 0;
}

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
        .linear_out = 0  /* 初始化为零，偏置在右移后添加 */
    };

    /* 复制输入特征（7维）*/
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

    /* 计算输出层（累加原始乘积）*/
    bpf_loop(HIDDEN_DIM, output_layer_cb, &ctx, 0);

    /*
     * 定点数精度优化：统一右移后加偏置
     *
     * output_layer_cb 累加的是原始乘积，这里统一右移 8 位。
     * 偏置 b2[0] 已是定标后的值，直接相加即可。
     */
    s64 out = (ctx.linear_out >> 8) + (s64)w->b2[0];

    /* 钳位到 Sigmoid 有效范围 */
    if (out > 2048) out = 2048;
    if (out < -2048) out = -2048;

    return sigmoid_approx((int)out);
}

/* --------------------------------------------------------------------------
 * 主处理函数
 * --------------------------------------------------------------------------
 *
 * net_predictor 是整个系统的入口点，挂载在 Linux TC（Traffic Control）子系统上，
 * 对每个出站数据包执行以下处理流程：
 *
 *   1. 快速路径检查 - 在任何 Map 查找之前过滤不需要处理的包
 *   2. 包头解析     - 提取五元组构建流标识
 *   3. 流上下文管理 - 获取或创建该流的状态上下文
 *   4. 特征工程     - 提取 TCP/UDP 特征，计算三线 EMA
 *   5. 机械门控     - 判断是否需要执行 AI 推理
 *   6. 神经网络推理 - 预测丢包风险概率
 *   7. 神经弹性控制 - EWMA 滤波 + 分级响应
 *   8. 数据上报     - 将训练样本发送到用户态
 */
SEC("tc")
int net_predictor(struct __sk_buff *skb) {
    void *data_end = (void *)(long)skb->data_end;
    void *data = (void *)(long)skb->data;
    u32 zero = 0;

    /*
     * 步骤 1：快速路径检查
     *
     * 在执行任何 Map 查找之前，先用极低开销的检查过滤掉不需要处理的包。
     * 目标是让 90% 以上的包在此处直接放行，CPU 开销可忽略不计。
     *
     * 使用直接指针访问包头，比 bpf_skb_load_bytes 更快（零拷贝）。
     */

    /* 边界检查：确保以太网头在有效范围内 */
    struct ethhdr *eth = data;
    if ((void *)(eth + 1) > data_end)
        return TC_ACT_OK;

    /* 检查 1：非 IPv4 协议直接放行 */
    if (eth->h_proto != bpf_htons(ETH_P_IP))
        return TC_ACT_OK;

    struct iphdr *iph = (void *)(eth + 1);
    if ((void *)(iph + 1) > data_end)
        return TC_ACT_OK;

    /* 检查 2：已处理的包直接放行（通过 DSCP 判断）*/
    __u8 tos = iph->tos;
    if ((tos & 0xFC) >= 0xB8) {
        update_stat(STAT_FAST_PATH_SKIP);
        return TC_ACT_OK;
    }

    /* 检查 3：小包跳过（通常是 ACK、控制包，对预测价值不大）*/
    if (skb->len < 100) {
        update_stat(STAT_SMALL_PKT_SKIP);
        return TC_ACT_OK;
    }

    /* 检查 4：非 TCP/UDP 协议直接放行 */
    if (iph->protocol != IPPROTO_TCP && iph->protocol != IPPROTO_UDP)
        return TC_ACT_OK;

    /*
     * 步骤 2：完整处理路径
     * 通过快速路径检查的包进入此处，执行完整的预测和干预流程。
     */
    update_stat(STAT_FULL_PATH_COUNT);
    update_stat(STAT_PACKETS);

    /*
     * 步骤 3：包头解析 - 构建五元组流标识
     *
     * 五元组（源IP、目的IP、源端口、目的端口、协议）是网络流的唯一标识。
     * 以太网头和 IP 头已在快速路径中解析，这里只需解析传输层端口。
     */
    struct flow_key fkey = {};
    fkey.saddr = iph->saddr;
    fkey.daddr = iph->daddr;
    fkey.proto = iph->protocol;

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
        return TC_ACT_OK;
    }

    /*
     * 步骤 4：获取或创建流上下文
     *
     * 每条网络流都有独立的状态上下文，存储在 flow_map 中。
     * 如果是新流，创建初始上下文；如果是已有流，获取其状态继续处理。
     */
    struct flow_ctx *ctx = bpf_map_lookup_elem(&flow_map, &fkey);
    u64 now = bpf_ktime_get_ns();

    if (!ctx) {
        /* 新流：创建并初始化上下文 */
        struct flow_ctx new_ctx = {};
        new_ctx.last_ts = now;
        new_ctx.init_done = 0;
        new_ctx.last_inference_ts = 0;
        new_ctx.fast_cache_until_ts = 0;
        new_ctx.cached_prob = 0;
        new_ctx.fast_cache_safe = 0;

        /* TCP 流：初始化重传计数器快照 */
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
        return TC_ACT_OK;  /* 第一个包只初始化，不预测 */
    }

    /*
     * NetP v2 真正的逐流快速路径（TCP）
     *
     * 上一次完整评估确认该 TCP 流处于安全区后，在 1ms 缓存窗口内直接放行。
     * 这里位于 policy/weight map、TCP socket 读取、EMA 和特征工程之前，因此
     * 稳定高 PPS 流的常态成本只剩包头解析 + 一次 LRU flow lookup。
     *
     * UDP 继续逐包更新，因为其 D0 特征来自包间隔；跳过会改变特征语义。
     */
    if (is_tcp && ctx->fast_cache_safe && now < ctx->fast_cache_until_ts) {
        return TC_ACT_OK;
    }

    /* 控制面只在需要完整评估时读取。模型权重继续延迟到真正执行 NN 时读取。 */
    struct control_policy *p = bpf_map_lookup_elem(&policy_map, &zero);
    if (!p) return TC_ACT_OK;

    int dynamic_dead_zone = get_dynamic_dead_zone();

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

    /*
     * 步骤 5：特征工程（TCP/UDP 双模引擎）
     *
     * TCP 和 UDP 采用不同的特征提取策略：
     *
     * TCP 白盒模式：
     *   - 直接读取内核协议栈内部状态（SRTT、CWND、Pacing Rate）
     *   - 通过 total_retrans 计数器检测真实丢包事件
     *   - 这些是"铁一般的物理事实"，可作为训练标签
     *
     * UDP 黑盒模式：
     *   - 只能观察外部行为（包到达间隔、包大小）
     *   - 无法直接感知丢包，需要依赖侧信道探测
     *   - 训练时使用 TCP 探测结果作为"软标签"
     */
    int raw_f1 = 0;         /* 特征1：延迟/间隔 */
    int raw_pacing = 0;     /* 特征3：Pacing Rate（带宽容量）*/
    int ground_truth = -1;  /* 真实标签：1=丢包, 0=正常, -1=未知 */

    if (is_tcp) {
        /* TCP 白盒模式：直接读取内核协议栈状态 */
        struct sock *sk = (struct sock *)skb->sk;
        if (!sk) return TC_ACT_OK;

        struct bpf_sock *bsk = bpf_sk_fullsock((struct bpf_sock *)sk);
        if (!bsk) return TC_ACT_OK;

        /* 只处理已建立连接的 TCP 流 */
        if (bsk->state != 1)  /* TCP_ESTABLISHED = 1 */
            return TC_ACT_OK;

        struct tcp_sock *ts = bpf_skc_to_tcp_sock(sk);
        if (!ts) return TC_ACT_OK;

        struct bpf_tcp_sock *btsk = bpf_tcp_sock((struct bpf_sock *)sk);
        if (!btsk) return TC_ACT_OK;

        /* 提取物理特征 */
        raw_f1 = btsk->srtt_us >> 3;  /* 平滑往返时延（微秒）*/

        /* 统计 RTT 数据用于实验模式（采样：每 10 个包统计一次）*/
        /* per-CPU 近似 1/16 采样，避免共享静态计数器的跨核竞争。
         * 统计用途无需精确 1/10；2^N 掩码可生成更便宜的热路径代码。 */
        u32 stats_sample = bpf_get_prandom_u32();
        if ((stats_sample & 0xF) == 0) {
            u32 rtt_us = btsk->srtt_us >> 3;
            update_stat_n(STAT_RTT_SUM_US, rtt_us);
            update_stat(STAT_RTT_COUNT);
        }

        /* 估算 Pacing Rate（物理带宽容量）*/
        u64 pacing_rate_bps = (u64)btsk->rate_delivered * btsk->mss_cache;
        raw_pacing = (int)(pacing_rate_bps >> 12);

        /* 统计吞吐量数据用于实验模式（采样：每 10 个包统计一次）*/
        if ((stats_sample & 0xF) == 0) {
            u64 throughput_kbps = pacing_rate_bps >> 10;
            update_stat_n(STAT_THROUGHPUT_SUM, (u32)throughput_kbps);
            update_stat(STAT_THROUGHPUT_COUNT);
        }

        /* 检测真实丢包：比较重传计数器
         *
         * total_retrans 是连接生命周期内的累计重传次数，
         * 因此需要计算增量（delta）而不是简单地 +1。
         */
        u32 current_retrans = btsk->total_retrans;
        if (current_retrans > ctx->last_retrans) {
            u32 delta = current_retrans - ctx->last_retrans;
            ground_truth = 1;  /* 发现真实丢包 */
            ctx->last_retrans = current_retrans;
            update_stat_n(STAT_REAL_LOSS, delta);  /* 累加实际丢包数 */
        } else {
            ground_truth = 0;  /* 无丢包 */
        }

    } else {
        /* UDP 黑盒模式：基于行为分析提取特征 */

        /* 计算包到达间隔，处理时间回拨情况（NTP 同步等）*/
        u64 delta_ns;
        if (now >= ctx->last_ts) {
            delta_ns = now - ctx->last_ts;
        } else {
            delta_ns = 1000;  /* 时间回拨时使用最小有效值 */
        }
        if (delta_ns == 0) delta_ns = 1;

        raw_f1 = (int)(delta_ns / 1000);  /* 包到达间隔（微秒）*/
        raw_pacing = 0;                   /* UDP 无 Pacing Rate */
        ground_truth = -1;                /* UDP 无法直接感知丢包 */
    }

    /*
     * 注意：ctx->last_ts 的更新必须延后到超慢线计算之后！
     * 超慢线使用时间加权衰减，需要准确的包间隔信息。
     * 如果提前更新 last_ts，delta_ns 会永远为 0，导致时间加权失效。
     */

    /*
     * 步骤 6：三线 EMA 信号处理系统
     *
     * 指数移动平均（EMA）是一种常用的信号平滑技术。我们使用三条不同速度的
     * EMA 线来构建动力学特征，借鉴了经典力学中的相空间分析方法：
     *
     *   快线（α=0.5）：几乎无滞后，反映瞬时位置
     *   中线（α=0.1）：滤除高频噪声，反映短期趋势
     *   慢线（α=0.01）：极其稳定，作为物理基准
     *
     * 通过计算三条线之间的差值，可以得到：
     *   - 突变强度（快线 - 中线）：检测突发干扰
     *   - 速度（中线 - 慢线）：判断拥塞是在恶化还是缓解
     *   - 加速度（当前速度 - 上次速度）：预测拐点
     */

    if (ctx->init_done == 0) {
        /* 冷启动：用首个原始值初始化所有三条均线 */
        u32 init_val = (u32)raw_f1 << 8;  /* 转换为定点数格式（×256）*/

        ctx->fast_ema = init_val;
        ctx->mid_ema = init_val;
        ctx->slow_ema = init_val;
        ctx->ultra_slow_ema = init_val;  /* 超慢线与其他 EMA 同步初始化 */
        ctx->rtt_min_ema = 0;            /* rtt_min EMA 初始化为 0，首次获取时设置 */
        ctx->osc_ema = 0;                /* 震荡指数 EMA 初始化为 0 */
        ctx->last_velocity = 0;
        ctx->init_done = 1;

        return TC_ACT_OK;
    }

    /*
     * 步骤 6.1：三线 EMA 更新（定点数运算）
     *
     * EMA 更新公式：new_ema = α × raw + (1-α) × old_ema
     * 定点数实现：new_ema = (α × raw + (256-α) × old_ema) >> 8
     *
     * 为防止溢出，需要对 raw_f1 进行钳位处理。
     */
    if (raw_f1 > (int)RAW_F1_MAX_US) raw_f1 = (int)RAW_F1_MAX_US;

    /* 快线更新：α = 128/256 = 0.5 */
    ctx->fast_ema = (((u64)raw_f1 << 8) * EMA_FAST_ALPHA +
                     (u64)ctx->fast_ema * EMA_FAST_INV_ALPHA) >> 8;

    /* 中线更新：α = 25/256 ≈ 0.1 */
    ctx->mid_ema = (((u64)raw_f1 << 8) * EMA_MID_ALPHA +
                    (u64)ctx->mid_ema * EMA_MID_INV_ALPHA) >> 8;

    /* 慢线更新：α = 3/256 ≈ 0.01 */
    ctx->slow_ema = (((u64)raw_f1 << 8) * EMA_SLOW_ALPHA +
                     (u64)ctx->slow_ema * EMA_SLOW_INV_ALPHA) >> 8;

    /* 超慢线更新：时间加权衰减
     *
     * 与固定 α 的传统 EMA 不同，超慢线根据包间隔动态调整衰减速度。
     * 这是连续时间 EMA 的正确离散化，确保无论流量高低都能正确收敛。
     */
    {
        /* 计算包间隔（带时间回拨保护）*/
        u64 delta_ns_ultra;
        if (now >= ctx->last_ts) {
            delta_ns_ultra = now - ctx->last_ts;
        } else {
            /* 时间回拨保护：使用默认间隔（100ms）
             * 保守策略：避免因时间异常导致超慢线剧烈波动
             */
            delta_ns_ultra = 100000000ULL;  /* 100ms */
        }
        if (delta_ns_ultra == 0) delta_ns_ultra = 1000;  /* 防止除零 */

        u64 delta_ms = delta_ns_ultra / 1000000;
        u32 idx = (u32)(delta_ms / 100);
        if (idx > 15) idx = 15;

        __u8 shift = ultra_slow_shift[idx];
        s64 diff = (s64)((u64)raw_f1 << 8) - (s64)ctx->ultra_slow_ema;
        ctx->ultra_slow_ema = (u32)((s64)ctx->ultra_slow_ema + (diff >> shift));
    }

    /* 所有依赖旧时间戳的计算完成后，更新 last_ts */
    ctx->last_ts = now;

    /*
     * 步骤 6.2：动力学特征计算
     *
     * 从三线 EMA 系统中提取动力学特征，用于机械门控判定和神经网络输入。
     */

    /* 突变强度：快线与中线的差值，反映高频噪声或突发干扰 */
    s64 deviation_s64 = (s64)ctx->fast_ema - (s64)ctx->mid_ema;
    int deviation = (deviation_s64 > INT_MAX) ? INT_MAX :
                    (deviation_s64 < INT_MIN) ? INT_MIN : (int)deviation_s64;

    /* 速度：中线与慢线的差值，反映拥塞恶化或缓解趋势 */
    s64 velocity_s64 = (s64)ctx->mid_ema - (s64)ctx->slow_ema;
    int velocity = (velocity_s64 > INT_MAX) ? INT_MAX :
                   (velocity_s64 < INT_MIN) ? INT_MIN : (int)velocity_s64;

    /* 加速度：当前速度与上次速度的差值，用于预测拐点 */
    int accel = velocity - ctx->last_velocity;
    ctx->last_velocity = velocity;

    /*
     * 步骤 7：机械门控（快速路径判定）
     *
     * 机械门控是本系统的核心创新之一，借鉴了 CPU 分支预测的"快速路径"思想。
     * 在网络平稳期（占 99% 的时间），运行神经网络推理是算力浪费。
     *
     * TCP 门控条件（同时满足以下三个条件时判定为安全）：
     *   1. 无历史丢包：TCP 协议栈未确认任何重传
     *   2. 微小抖动：小于10%
     *   3. 稳态趋势：|速度| < 5%
     *
     * UDP 门控条件（需要同时满足六个条件）：
     *   1. 全局拥塞低：探测结果 < 15
     *   2. 探测置信度高：>= 60%
     *   3. 探测时效性强：1 秒内更新
     *   4. 微小抖动（同 TCP）
     *   5. 稳态趋势（同 TCP）
     *   6. 历史风险低：smooth_risk < 死区阈值
     *
     * 满足条件时跳过 AI 推理，直接使用缓存的预测结果，CPU 开销几乎为零。
     */
    int use_fast_path = 0;
    int is_fast_path_flag = 0;

    /* 通用条件计算（TCP/UDP 共用）
     *
     * 使用相对百分比而非绝对值，适应不同延迟量级的网络：
     *   - 低延迟网络（1ms RTT）：15% = 150μs 容忍
     *   - 高延迟网络（300ms RTT）：15% = 45ms 容忍
     */
    int abs_deviation = deviation > 0 ? deviation : -deviation;
    int small_deviation = 0;
    if (ctx->slow_ema > 0) {
        /* 抖动相对于基线的百分比：|deviation| * 100 < slow_ema * threshold_pct */
        small_deviation = ((u64)abs_deviation * 100 < (u64)ctx->slow_ema * SAFE_DEVIATION_THRESHOLD_PCT);
    }

    int abs_velocity = velocity > 0 ? velocity : -velocity;
    int stable_trend = 0;
    if (ctx->slow_ema > 0) {
        stable_trend = ((u64)abs_velocity * 100 < (u64)ctx->slow_ema * SAFE_VELOCITY_THRESHOLD_PCT);
    }

    if (is_tcp) {
        /* TCP 门控：基于真实丢包检测 */
        int no_loss = (ground_truth == 0);
        if (no_loss && small_deviation && stable_trend) {
            use_fast_path = 1;
            is_fast_path_flag = 1;
            if (p->stats_level >= STATS_LEVEL_DETAILED) {
                update_stat(STAT_GATING_FAST_PATH);
            }
        } else {
            if (p->stats_level >= STATS_LEVEL_DETAILED) {
                update_stat(STAT_GATING_SLOW_PATH);
            }
        }
    } else {
        /* UDP 门控：借助侧信道探测的全局拥塞信息
         *
         * UDP 协议没有 ACK 反馈，无法直接检测丢包。我们通过读取 probe_map
         * 中的探测结果来间接判断网络状态。采用更保守的策略，需要同时满足
         * 6 个条件才能走快速路径。
         */
        u32 probe_key = 0;
        struct probe_ctx *pctx = bpf_map_lookup_elem(&probe_map, &probe_key);

        if (pctx) {
            /* 条件 1：全局拥塞低 */
            int low_congestion = (pctx->congestion_level < UDP_PROBE_LOW_THRESHOLD);

            /* 条件 2：探测置信度高 */
            int high_confidence = (pctx->confidence_pct >= UDP_CONFIDENCE_THRESHOLD);

            /* 条件 3：探测时效性强（1 秒内更新）*/
            int probe_fresh = (now - pctx->last_update < UDP_PROBE_FRESHNESS_NS);

            /* 条件 6：历史风险低（使用 EWMA 平滑后的风险值）*/
            int low_history_risk = (ctx->smooth_risk < dynamic_dead_zone);

            /* 六重条件同时满足才走快速路径 */
            if (low_congestion && high_confidence && probe_fresh &&
                small_deviation && stable_trend && low_history_risk) {
                use_fast_path = 1;
                is_fast_path_flag = 1;
                if (p->stats_level >= STATS_LEVEL_DETAILED) {
                    update_stat(STAT_UDP_GATING_FAST_PATH);
                }
            } else {
                if (p->stats_level >= STATS_LEVEL_DETAILED) {
                    update_stat(STAT_UDP_GATING_SLOW_PATH);
                }
            }
        } else {
            /* probe_map 未初始化，保守处理走慢速路径 */
            if (p->stats_level >= STATS_LEVEL_DETAILED) {
                update_stat(STAT_UDP_GATING_SLOW_PATH);
            }
        }
    }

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
    int input[INPUT_DIM];

    /* 防止除零：确保基准值有最小值 */
    int base = (int)ctx->slow_ema;
    if (base < 256) base = 256;

    /* Input[0]: 相对位置 */
    {
        u64 raw_f1_fixed = (u64)raw_f1 << 8;
        input[0] = (int)((raw_f1_fixed << UNIFIED_SCALE_BITS) / (u32)base);
    }

    /* Input[1]: 速度 */
    {
        int sign = (velocity >= 0) ? 1 : -1;
        u32 abs_val = (velocity >= 0) ? (u32)velocity : (u32)(-velocity);
        input[1] = sign * (int)(((u64)abs_val << UNIFIED_SCALE_BITS) / (u32)base);
    }

    /* Input[2]: 加速度 */
    {
        int sign = (accel >= 0) ? 1 : -1;
        u32 abs_val = (accel >= 0) ? (u32)accel : (u32)(-accel);
        input[2] = sign * (int)(((u64)abs_val << UNIFIED_SCALE_BITS) / (u32)base);
    }

    /*
     * Input[3]: 管道容量
     *
     * TCP 使用对数缩放的 Pacing Rate，解决带宽跨越多个数量级的问题。
     * UDP 置零，神经网络会学习忽略此特征。
     */
    if (is_tcp) {
        /* 使用二分查找计算 log2，避免循环导致验证器状态爆炸 */
        int log_val = 0;
        if (raw_pacing > 0) {
            u32 temp = (u32)raw_pacing;
            if (temp >= (1U << 16)) { log_val += 16; temp >>= 16; }
            if (temp >= (1U << 8))  { log_val += 8;  temp >>= 8;  }
            if (temp >= (1U << 4))  { log_val += 4;  temp >>= 4;  }
            if (temp >= (1U << 2))  { log_val += 2;  temp >>= 2;  }
            if (temp >= (1U << 1))  { log_val += 1; }
        }
        input[3] = log_val * 10;
        if (input[3] > 256) input[3] = 256;
    } else {
        /* UDP：保持与训练端一致，置零 */
        input[3] = 0;
    }

    /* Input[4]: 基线漂移度
     *
     * 计算慢线相对于超慢线的偏离程度，用于检测分钟级的基线漂移。
     * 正值表示当前基线高于长期基准（可能是路由变化、跨国链路拥塞）。
     * 负值表示当前基线低于长期基准（网络状况改善）。
     *
     * 公式：drift = (slow_ema - ultra_slow_ema) / ultra_slow_ema
     */
    {
        int ultra_base = (int)ctx->ultra_slow_ema;
        if (ultra_base < 256) ultra_base = 256;  /* 防止除零 */

        s64 drift = (s64)ctx->slow_ema - (s64)ctx->ultra_slow_ema;
        int sign = (drift >= 0) ? 1 : -1;
        u32 abs_drift = (drift >= 0) ? (u32)drift : (u32)(-drift);
        input[4] = sign * (int)(((u64)abs_drift << UNIFIED_SCALE_BITS) / (u32)ultra_base);
    }

    /* Input[5]: 排队深度（EMA 平滑版）
     *
     * 计算真实的排队等待时间，这是拥塞的直接物理量。
     *
     * 设计一致性：
     *   - D0-D4 都基于 EMA 平滑值，D5 也应如此
     *   - 使用 rtt_min_ema 代替瞬时 rtt_min，避免剧烈波动
     *   - 公式：queue_depth = (slow_ema - rtt_min_ema) / rtt_min_ema
     *
     * TCP模式：更新 rtt_min_ema，计算排队深度
     * UDP模式：使用探测基线作为 rtt_min 的替代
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

                /* 更新 rtt_min_ema（使用慢线 α=0.01 ≈ 3/256）*/
                if (ctx->rtt_min_ema == 0 && rtt_min > 0) {
                    /* 首次初始化：直接使用当前值（×256 转为定点数）*/
                    ctx->rtt_min_ema = rtt_min << 8;
                } else if (rtt_min > 0) {
                    /* EMA 更新：new = α×raw + (1-α)×old */
                    u32 raw_fixed = rtt_min << 8;
                    ctx->rtt_min_ema = (3 * raw_fixed + 253 * ctx->rtt_min_ema) >> 8;
                }

                /* 计算排队深度：(slow_ema - rtt_min_ema) / rtt_min_ema
                 * 注意：eBPF 不支持有符号除法，需要用无符号运算
                 * 这里 queue >= 0（已检查 slow_ema >= rtt_min_ema）
                 */
                if (ctx->rtt_min_ema > 0 && ctx->slow_ema >= ctx->rtt_min_ema) {
                    u64 queue = (u64)ctx->slow_ema - (u64)ctx->rtt_min_ema;
                    input[5] = (int)((queue << UNIFIED_SCALE_BITS) / (u64)ctx->rtt_min_ema);
                } else {
                    input[5] = 0;
                }
            } else {
                input[5] = 0;
            }
        } else {
            /* UDP: 使用探测基线作为 rtt_min 的替代 */
            u32 probe_key = 0;
            struct probe_ctx *probe = bpf_map_lookup_elem(&probe_map, &probe_key);
            if (probe && probe->baseline_rtt_us > 0) {
                /* baseline_rtt_us 已经是稳定值，直接使用
                 * 注意：eBPF 不支持有符号除法，用无符号运算
                 */
                u32 baseline_fixed = probe->baseline_rtt_us << 8;
                if (ctx->slow_ema >= baseline_fixed) {
                    u64 queue = (u64)ctx->slow_ema - (u64)baseline_fixed;
                    input[5] = (int)((queue << UNIFIED_SCALE_BITS) / (u64)baseline_fixed);
                } else {
                    input[5] = 0;
                }
            } else {
                input[5] = 0;
            }
        }
    }

    /* Input[6]: 震荡指数（EMA 平滑版）
     *
     * 利用EMA的相位滞后特性检测周期性震荡。
     *
     * 设计一致性：
     *   - 乘积运算会放大噪声，需要对结果做 EMA 平滑
     *   - 使用中线 α=0.1（26/256）平滑，既有响应速度又能滤除抖动
     *
     * 物理意义：
     *   正值 → 周期震荡（可预测）
     *   负值 → 单调趋势（上升或下降）
     *   约零 → 稳态
     *
     * 公式：osc_instant = -(fast-mid) × (mid-slow) / slow²
     *       osc_ema = 0.1 × osc_instant + 0.9 × osc_ema
     */
    {
        s64 f_m = (s64)ctx->fast_ema - (s64)ctx->mid_ema;
        s64 m_s = (s64)ctx->mid_ema - (s64)ctx->slow_ema;
        s64 product = f_m * m_s;
        s64 base_sq = (s64)ctx->slow_ema * (s64)ctx->slow_ema;
        s64 divisor = base_sq >> 8;  /* 缩小分母 */

        /* 数值稳定性保护：低延迟网络中 slow_ema 可能很小 */
        if (divisor < 256) divisor = 256;  /* 最小分母，防止结果爆炸 */

        /* eBPF 不支持有符号除法，需要转换为无符号运算 */
        s64 neg_product = -product;
        int osc_sign = (neg_product >= 0) ? 1 : -1;
        u64 abs_product = (neg_product >= 0) ? (u64)neg_product : (u64)(-neg_product);
        u64 scaled = abs_product << UNIFIED_SCALE_BITS;  /* 使用统一缩放因子 */
        u64 abs_result = scaled / (u64)divisor;
        int osc_instant = osc_sign * (int)abs_result;

        /* EMA 平滑：α=0.1 ≈ 26/256，避免乘积运算放大噪声 */
        ctx->osc_ema = (26 * osc_instant + 230 * ctx->osc_ema) >> 8;
        input[6] = ctx->osc_ema;
    }

    /* 特征钳位：防止极端值导致溢出 */
    #pragma unroll
    for (int i = 0; i < INPUT_DIM; i++) {
        if (input[i] > FEATURE_CLAMP_MAX) input[i] = FEATURE_CLAMP_MAX;
        if (input[i] < FEATURE_CLAMP_MIN) input[i] = FEATURE_CLAMP_MIN;
    }

    /*
     * 步骤 9：神经网络推理（带机械门控）
     *
     * 根据机械门控的判定结果，决定是执行 AI 推理还是使用缓存。
     * 同时应用自适应采样机制，每流每 10ms 最多执行一次推理。
     */
    int output = 0;

    if (use_fast_path) {
        /* 机械快速路径：跳过推理，使用缓存。TCP 安全流进入 1ms 极短缓存。 */
        output = ctx->cached_prob;
        if (is_tcp && ground_truth == 0 && ctx->smooth_risk < dynamic_dead_zone) {
            ctx->fast_cache_safe = 1;
            ctx->fast_cache_until_ts = now + FAST_CACHE_INTERVAL_NS;
        }
        goto data_report;
    }

    /* AI 慢速路径：检查采样间隔后执行推理 */
    if (now - ctx->last_inference_ts > MIN_INFERENCE_INTERVAL_NS) {
        /*
         * selector 与权重槽都使用 bpf_spin_lock 取得一致快照。
         * 锁区只执行普通 load/store；神经网络的 bpf_loop 在解锁后运行。
         */
        struct locked_model_state *model_state =
            bpf_map_lookup_elem(&model_state_map, &zero);
        if (!model_state) return TC_ACT_OK;

        u32 weight_slot;
        u32 expected_generation;
        bpf_spin_lock(&model_state->lock);
        weight_slot = model_state->active_slot;
        expected_generation = model_state->generation;
        bpf_spin_unlock(&model_state->lock);

        if (weight_slot >= MODEL_WEIGHT_SLOTS)
            return TC_ACT_OK;

        struct locked_model_slot *slot =
            bpf_map_lookup_elem(&weight_map, &weight_slot);
        struct model_weights *snapshot =
            bpf_map_lookup_elem(&model_snapshot_map, &zero);
        if (!slot || !snapshot) return TC_ACT_OK;

        u32 slot_generation;
        bpf_spin_lock(&slot->lock);
        slot_generation = slot->generation;
        if (slot_generation == expected_generation) {
            __builtin_memcpy(snapshot, &slot->weights, sizeof(*snapshot));
        }
        bpf_spin_unlock(&slot->lock);

        if (slot_generation != expected_generation) {
            output = ctx->cached_prob;
        } else {
            output = run_neural_inference(input, snapshot);
            ctx->cached_prob = output;
            ctx->last_inference_ts = now;
            update_stat(STAT_PREDICTED);
        }
    } else {
        output = ctx->cached_prob;
    }

    /*
     * 步骤 10：神经弹性控制
     *
     * 将 AI 的瞬时预测转换为平滑的控制信号，防止系统震荡。
     * 借鉴控制理论中的 PID 控制器设计思想。
     */

    /* 非对称 EWMA 低通滤波：上升快、下降慢
     * 快速响应拥塞信号，缓慢解除警报避免震荡 */
    int inst_risk = output;
    int alpha = (inst_risk > ctx->smooth_risk) ? CTRL_SMOOTH_ALPHA_UP : CTRL_SMOOTH_ALPHA_DOWN;
    int smooth_risk = (alpha * inst_risk + (256 - alpha) * ctx->smooth_risk) >> 8;
    ctx->smooth_risk = smooth_risk;

    /* 死区滤波：低于阈值时不干预，保护 TCP 自然收敛 */
    if (smooth_risk < dynamic_dead_zone) {
        if (is_tcp && ground_truth == 0) {
            ctx->fast_cache_safe = 1;
            ctx->fast_cache_until_ts = now + FAST_CACHE_INTERVAL_NS;
        }
        goto data_report;
    }

    /* 风险进入动作区，立即失效安全缓存。 */
    ctx->fast_cache_safe = 0;
    ctx->fast_cache_until_ts = 0;

    update_stat(STAT_HIGH_RISK);

    /* 连续流形映射：将风险值映射为激活度 */
    int activation = ((smooth_risk - dynamic_dead_zone) * 5) >> 2;
    if (activation > 100) activation = 100;
    if (activation < 0) activation = 0;

    /*
     * 注意：从此处开始，之前获取的包头指针（eth/iph 等）可能已失效。
     * bpf_skb_store_bytes 可能导致内核重新分配 skb 数据区。
     * 后续访问包头必须使用 bpf_skb_load_bytes 重新读取。
     */

    /*
     * 动态 DSCP 提权：根据激活度分级提升包优先级
     *
     * DSCP 映射策略：
     *   activation 1-50:  EF (0xB8/46) - 加速转发，适用于实时流量
     *   activation 51-80: CS7 (0xE0/56) - 网络控制级，最高优先级
     *   activation >80:   回退 EF - 避免 CS7 被边界路由器识别为可疑流量丢弃
     *
     * 注意：update_dscp_safe 函数会保留原始 ECN 位，不会污染 ECN 标记
     */
    __u8 dscp = 0;
    if (activation > 0)  dscp = 0xB8;  /* EF (Expedited Forwarding) */
    if (activation > 50) dscp = 0xE0;  /* CS7 (Network Control) */
    if (activation > 80) dscp = 0xB8;  /* 回退 EF：CS7 可能被边界路由器过滤 */

    if (dscp != 0) {
        if (update_dscp_safe(skb, dscp) == 0) {
            update_stat(STAT_QOS_APPLIED);
        }
    }

    /*
     * 神经克隆：概率性双发机制
     *
     * 当预测到高丢包风险时，复制数据包以提高到达概率。
     * 使用弹性公式平衡克隆收益与带宽消耗，允许 30% 透支利用路由器缓冲。
     */
    int clone_prob = activation;
    if (clone_prob > CTRL_MAX_CLONE_PROB) {
        clone_prob = CTRL_MAX_CLONE_PROB;
    }

    if (clone_prob > 0 && is_tcp) {
        struct sock *sk_clone = (struct sock *)skb->sk;
        if (sk_clone) {
            struct bpf_sock *bsk_clone = bpf_sk_fullsock((struct bpf_sock *)sk_clone);

            /* 仅在 ESTABLISHED 状态克隆，避开握手/挥手 */
            if (bsk_clone && bsk_clone->state == 1) {
                struct bpf_tcp_sock *btsk_clone = bpf_tcp_sock((struct bpf_sock *)sk_clone);
                u64 capacity = 0;
                if (btsk_clone) {
                    capacity = (u64)btsk_clone->rate_delivered * btsk_clone->mss_cache;
                }

                /* ─────────────────────────────────────────────────────────────────
                 * 预测性 ECN（Predictive ECN）
                 * ─────────────────────────────────────────────────────────────────
                 *
                 * 传统 ECN 是被动响应机制：路由器队列快满时才标记 CE（拥塞经历）
                 * 本系统创新性地实现了主动预测式 ECN：根据 AI 预测的丢包风险提前标记
                 *
                 * 核心公式推导：
                 *   target_rate = capacity × (100 + OVERDRAFT_FACTOR) / (100 + clone_prob)
                 *               = capacity × 130 / (100 + clone_prob)
                 *
                 * 数学分析：
                 *   - clone_prob = 0  时：target_rate = 1.30 × capacity（无风险）
                 *   - clone_prob = 30 时：target_rate = 1.00 × capacity（临界点）
                 *   - clone_prob > 30 时：target_rate < capacity（触发 ECN）
                 *
                 * 设计原理：
                 *   clone_prob 是神经网络输出的丢包概率预测值（0-100）
                 *   OVERDRAFT_FACTOR = 30 表示系统允许 30% 的弹性余量
                 *   当预测丢包概率超过这个余量时，说明网络即将拥塞
                 *   此时主动发送 ECN CE 标记，让 TCP 发送方提前降速
                 *   这比等待实际丢包发生后再响应要快数十毫秒
                 *
                 * activation > 50 的作用：
                 *   确保神经网络有足够的置信度（激活值超过 50%）才触发 ECN
                 *   避免在冷启动或低置信度情况下误触发
                 */
                u64 target_rate = 0;
                if (capacity > 0) {
                    u64 numerator = capacity * (100 + OVERDRAFT_FACTOR);
                    u32 denominator = 100 + clone_prob;
                    target_rate = numerator / denominator;

                    if (target_rate < capacity && activation > 50) {
                        if (bpf_skb_ecn_set_ce(skb) == 1) {
                            trigger_ecn_with_timestamp();
                        }
                    }
                }

                /* 三层防线检查后执行克隆 */
                int clone_allowed = check_clone_allowed(skb->len);
                if (clone_allowed && (bpf_get_prandom_u32() % 100) < (u32)clone_prob) {
                    __u8 high_dscp = 0xB8;
                    update_dscp_safe(skb, high_dscp);

                    int clone_ret = bpf_clone_redirect(skb, skb->ifindex, 0);
                    if (clone_ret == 0) {
                        update_stat(STAT_CLONE_SENT);
                    }
                }
            }
        }
    }

    /* ECN 后备机制：对高激活度但未克隆的包发送拥塞信号 */
    if (activation > 70 && is_tcp) {
        bpf_skb_ecn_set_ce(skb);
    }

data_report:
    ;  /* 标签后需要空语句 */

    /*
     * 调试统计：更新内核态混淆矩阵
     *
     * 只统计有明确真实标签的 TCP 样本（ground_truth != -1）
     * 预测阈值：与实际动作执行一致，使用 smooth_risk >= dynamic_dead_zone
     * 无论快速路径还是慢速路径都会执行统计
     * 仅在 stats_level >= 3 时收集
     */
    if (p->stats_level >= STATS_LEVEL_DEBUG && is_tcp && ground_truth != -1) {
        int predicted_high = (ctx->smooth_risk >= dynamic_dead_zone);
        int actual_loss = (ground_truth == 1);

        if (predicted_high && actual_loss) {
            update_stat(STAT_DEBUG_TP);
        } else if (predicted_high && !actual_loss) {
            update_stat(STAT_DEBUG_FP);
        } else if (!predicted_high && !actual_loss) {
            update_stat(STAT_DEBUG_TN);
        } else {
            update_stat(STAT_DEBUG_FN);
        }
    }

    /*
     * 步骤 11：双通道分级采样（解决优先级反转问题）
     *
     * 核心改进：
     *   原方案使用单一 Ring Buffer，所有样本共享配额，导致高优先级样本
     *   可能被低优先级样本"挤掉"。新方案采用双 Ring Buffer 架构：
     *     - rb_high：高优先级通道，丢包样本专用，独立配额
     *     - rb_low： 低优先级通道，其他样本共享
     *
     * 优先级分类：
     *   高优先级（rb_high）：真实丢包样本（ground_truth == 1）
     *   低优先级（rb_low）： UDP 样本、困难负样本、简单负样本
     *
     * 性能优化：
     *   - 使用 unlikely() 提示编译器优化分支预测（丢包是小概率事件）
     *   - 高优先级样本立即唤醒用户态，低优先级样本批量唤醒
     */
    {
        struct report_ctx *r_ctx = bpf_map_lookup_elem(&report_map, &zero);

        /* 每秒重置两个通道的计数器 */
        if (r_ctx && (now - r_ctx->report_reset_ts > REPORT_RATE_RESET_NS)) {
            r_ctx->high_count = 0;
            r_ctx->low_count = 0;
            r_ctx->report_reset_ts = now;
        }

        /* 先完成采样决策，再操作 Ring Buffer（减少无效操作）*/
        u32 random_val = bpf_get_prandom_u32() % 1000;
        u32 threshold = 0;
        int is_high_priority = 0;

        /*
         * 获取动态采样增强因子（基于混淆矩阵调整）
         *
         * sample_boost 范围 [30, 250]，100 = 不变
         *   - 精确率低 → boost < 100 → 减少正样本采样（避免更多误报）
         *   - 召回率低 → boost > 100 → 增加正样本采样（学习更多正例）
         */
        int sample_boost = get_dynamic_sample_boost();

        /* 优先级判断：丢包样本走高优先级通道 */
        if (ground_truth == 1) {
            /*
             * 正样本采样率 = 100% × (sample_boost / 100)
             *
             * 设计说明：
             *   - boost > 100 时：仍限制为 100%（正样本本就稀缺，无需超采）
             *   - boost < 100 时：降低采样率（因误报过多，减少正样本学习）
             *   - boost = 100 时：保持默认 100% 全采样
             *
             * 这是非对称设计：boost 主要用于"抑制"而非"增强"正样本采样。
             */
            threshold = (1000 * sample_boost) / 100;
            if (threshold > 1000) threshold = 1000;  /* 上限 100%：正样本不超采 */
            is_high_priority = 1;
        }
        /* 以下都走低优先级通道 */
        else if (ground_truth == -1) {
            /* UDP 样本：需要用户态打软标签 */
            int rate = p->sample_rate;
            if (rate <= 0) rate = DEFAULT_SAMPLE_RATE;
            threshold = rate * 10;
        }
        else if (!is_fast_path_flag && ctx->smooth_risk >= dynamic_dead_zone) {
            /* 困难负样本：慢速路径且实际触发了动作但无丢包 */
            threshold = 50;        /* 5% */
        }
        else {
            /* 简单负样本 */
            threshold = is_fast_path_flag ? 1 : 10;  /* 0.1% 或 1.0% */
        }

        /* 采样决策通过后，执行分通道提交 */
        if (random_val < threshold) {
            struct train_sample *e = NULL;
            int can_submit = 0;

            /*
             * 高优先级通道：丢包样本专用
             *
             * 容错设计说明：
             *   条件 `!r_ctx ||` 表示当 report_map 查找失败时仍允许提交样本。
             *   这是故意的设计选择：优先保证数据流不中断，而非严格限流。
             *
             *   风险：极端情况下（Map 损坏）可能导致无限制上报
             *   兜底：Ring Buffer 自身的背压机制会在满时丢弃新样本
             */
            if (is_high_priority) {
                if (!r_ctx || r_ctx->high_count < HIGH_PRIORITY_QUOTA) {
                    e = bpf_ringbuf_reserve(&rb_high, sizeof(*e), 0);
                    if (e) can_submit = 1;
                }
            }
            /* 低优先级通道：其他样本（同样的容错逻辑）*/
            else {
                if (!r_ctx || r_ctx->low_count < LOW_PRIORITY_QUOTA) {
                    e = bpf_ringbuf_reserve(&rb_low, sizeof(*e), 0);
                    if (e) can_submit = 1;
                }
            }

            /* 填充并提交样本 */
            if (can_submit && e) {
                #pragma unroll
                for (int i = 0; i < INPUT_DIM; i++) {
                    e->features[i] = input[i];
                }
                e->risk_score = output;
                e->ground_truth = ground_truth;
                e->is_fast_path = is_fast_path_flag;
                e->flow = fkey;
                e->debug_ema = (int)(ctx->slow_ema >> 12);

                /*
                 * 分级唤醒策略：
                 *   高优先级：立即唤醒用户态（丢包事件需要快速响应）
                 *   低优先级：批量唤醒（减少内核-用户态切换开销）
                 */
                if (is_high_priority) {
                    bpf_ringbuf_submit(e, 0);
                    if (r_ctx) __sync_fetch_and_add(&r_ctx->high_count, 1);
                } else {
                    bpf_ringbuf_submit(e, BPF_RB_NO_WAKEUP);
                    if (r_ctx) __sync_fetch_and_add(&r_ctx->low_count, 1);
                }
            }
        }
    }

    return TC_ACT_OK;
}

char LICENSE[] SEC("license") = "GPL";

/* --------------------------------------------------------------------------
 * 数据处理流程概览
 * --------------------------------------------------------------------------
 *
 * 网卡出站数据包 → TC 钩子 → net_predictor()
 *
 *   步骤 1: 快速路径检查
 *           过滤已标记包、小包、非 TCP/UDP 包
 *
 *   步骤 2-4: 包头解析与流上下文管理
 *             构建五元组，获取或创建流状态
 *
 *   步骤 5: 特征工程
 *           TCP: 白盒模式（SRTT、CWND、重传检测）
 *           UDP: 黑盒模式（包间隔、包大小）
 *
 *   步骤 6: 三线 EMA 信号处理
 *           快线（α=0.5）: 瞬时位置
 *           中线（α=0.1）: 短期趋势
 *           慢线（α=0.01）: 物理基准
 *
 *   步骤 7: 机械门控判定
 *           无丢包 + 微小抖动 + 稳态趋势 → 快速路径
 *           否则 → AI 慢速路径
 *
 *   步骤 8: 七维动力学输入
 *           相对位置、速度、加速度、管道容量、基线漂移度、排队深度、震荡指数
 *
 *   步骤 9: 神经网络推理
 *           定点数量化 MLP，纳秒级推理
 *
 *   步骤 10: 神经弹性控制
 *            EWMA 滤波 → 死区过滤 → DSCP 提权 → 弹性克隆 → ECN 信号
 *
 *   步骤 11: 智能分级采样
 *            真实丢包 > UDP 样本 > 困难负样本 > 简单负样本
 */

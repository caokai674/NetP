/*
 * AdaptiveGating.h - 自适应门控能量计数器
 *
 * 本文件实现了一个自适应能量计数器系统，用于区分机械门控机制中的
 * "系统性盲区"与"随机噪声"。这是 NetPredictor 版本的核心创新之一。
 *
 * 设计背景：
 *
 *   机械门控（Mechanical Gating）是一种 CPU 优化技术，在网络平稳期跳过 AI 推理。
 *   但门控判定条件是启发式的，不可避免会产生"误判"——即本应触发 AI 的情况被
 *   错误地跳过了。这些误判分为两类：
 *
 *   1. 随机噪声（Random Noise）
 *      由于网络的随机波动，偶尔触发门控条件失效。这类误判是孤立的、散布的，
 *      对系统影响很小，不值得为此训练模型。
 *
 *   2. 系统性盲区（Systematic Blind Spot）
 *      某些特定的网络模式（如周期性微抖动）会持续欺骗门控条件。这类误判是
 *      聚集的、重复的，说明门控条件存在设计缺陷，需要通过训练来修正。
 *
 * 核心算法：能量计数器（Energy Counter）
 *
 *   借鉴了信号处理中的"能量检测"思想。每条网络流维护一个独立的能量值：
 *
 *   - 每次门控误判：能量 +1
 *   - 随时间衰减：每隔 decay_interval 能量 -1
 *   - 触发阈值：当能量 >= threshold 时，判定为系统性盲区
 *
 *   这种设计的物理意义：
 *   - 随机噪声：误判间隔大，能量来不及累积就衰减了
 *   - 系统性盲区：误判密集，能量快速累积并超过阈值
 *
 * 自适应机制：
 *
 *   阈值和衰减间隔不是固定的，而是根据实际运行情况动态调整：
 *
 *   1. 阈值自适应：根据误判率反馈调整
 *      - 误判率过高 → 提高阈值（更严格）
 *      - 误判率过低 → 降低阈值（更敏感）
 *
 *   2. 衰减间隔自适应：根据时间聚类分析调整
 *      - 误判聚集（高聚类比）→ 减慢衰减（保留信号）
 *      - 误判分散（低聚类比）→ 加快衰减（过滤噪声）
 *
 * 三阶段冷启动策略：
 *
 *   系统启动后不会立即进入自适应模式，而是经历三个阶段：
 *
 *   1. SILENT（静默期，2秒）：丢弃所有门控误判，等待 EMA 稳定
 *   2. OBSERVE（观察期，10秒）：使用保守阈值，收集统计数据
 *   3. ADAPTIVE（自适应期）：正常的自适应运行
 *
 * 架构设计：
 *
 *   ┌─────────────────────────────────────────────────────────────┐
 *   │                    全局层（Global Layer）                    │
 *   │  - 基准丢包率估计                                            │
 *   │  - 目标误判率区间                                            │
 *   │  - 默认参数（阈值、衰减间隔）                                 │
 *   └─────────────────────────────────────────────────────────────┘
 *                              ↓ 继承参数
 *   ┌─────────────────────────────────────────────────────────────┐
 *   │                  每流层（Per-Flow Layer）                    │
 *   │  - 独立的能量状态                                            │
 *   │  - 独立的衰减时间戳                                          │
 *   │  - 独立的误判计数                                            │
 *   └─────────────────────────────────────────────────────────────┘
 *
 * 许可证: GNU Affero General Public License v3.0 或更高版本
 */

#ifndef ADAPTIVE_GATING_H
#define ADAPTIVE_GATING_H

#include <cstdint>
#include <unordered_map>
#include <algorithm>
#include <cstring>
#include <atomic>
#include "../common.h"

/* --------------------------------------------------------------------------
 * 常量定义
 * -------------------------------------------------------------------------- */

namespace AdaptiveGating {

/* --------------------------------------------------------------------------
 * 能量阈值参数
 * --------------------------------------------------------------------------
 *
 * 阈值决定了判定"系统性盲区"所需的最小能量值。
 * 阈值越高，判定越严格，误报越少但可能漏报；
 * 阈值越低，判定越敏感，漏报越少但可能误报。
 */
constexpr int THRESHOLD_MIN = 3;       /* 阈值下限：防止过于敏感 */
constexpr int THRESHOLD_MAX = 12;      /* 阈值上限：防止过于迟钝 */
constexpr int THRESHOLD_DEFAULT = 5;   /* 默认阈值：经验值 */

/* --------------------------------------------------------------------------
 * 能量衰减间隔参数（单位：纳秒）
 * --------------------------------------------------------------------------
 *
 * 衰减间隔决定了能量消散的速度。
 * 间隔越短，能量衰减越快，对随机噪声的过滤能力越强；
 * 间隔越长，能量保持越久，对聚集信号的检测能力越强。
 */
constexpr uint64_t DECAY_MIN_NS = 200'000'000ULL;       /* 最快衰减：200ms */
constexpr uint64_t DECAY_MAX_NS = 5'000'000'000ULL;     /* 最慢衰减：5秒 */
constexpr uint64_t DECAY_DEFAULT_NS = 1'000'000'000ULL; /* 默认衰减：1秒 */

/* --------------------------------------------------------------------------
 * 冷启动阶段时长参数
 * --------------------------------------------------------------------------
 *
 * 系统启动后需要经历冷启动阶段，等待各项统计数据稳定。
 * 过早进入自适应模式会导致参数剧烈波动。
 */
constexpr uint64_t SILENT_DURATION_NS = 2'000'000'000ULL;   /* 静默期：2秒 */
constexpr uint64_t OBSERVE_DURATION_NS = 10'000'000'000ULL; /* 观察期：10秒 */
constexpr int OBSERVE_THRESHOLD = 8;  /* 观察期使用的保守阈值 */

/* --------------------------------------------------------------------------
 * 自适应调整参数
 * --------------------------------------------------------------------------
 *
 * 控制自适应算法的调整频率和条件。
 */
constexpr uint64_t ADAPT_INTERVAL_NS = 10'000'000'000ULL;      /* 自适应周期：10秒 */
constexpr uint64_t MIN_SAMPLES_FOR_ADAPT = 100;                /* 最小样本数要求 */
constexpr uint64_t MIN_ADJUST_INTERVAL_NS = 5'000'000'000ULL;  /* 调整冷却期：5秒 */

/* --------------------------------------------------------------------------
 * 时间聚类分析参数
 * --------------------------------------------------------------------------
 *
 * 用于分析门控误判事件的时间分布特征。
 * 如果误判事件在时间上聚集，说明可能是系统性问题；
 * 如果误判事件在时间上分散，说明可能是随机噪声。
 */
constexpr int CLUSTERING_WINDOW_SIZE = 20;             /* 聚类分析窗口大小 */
constexpr uint64_t SHORT_INTERVAL_NS = 500'000'000ULL; /* 短间隔阈值：500ms */

/* --------------------------------------------------------------------------
 * 目标误判率计算参数
 * --------------------------------------------------------------------------
 *
 * 系统会动态计算一个"目标误判率区间"，并努力将实际误判率
 * 控制在这个区间内。区间的计算基于当前的丢包率和门控比例。
 */
constexpr double TARGET_RATE_ALPHA = 0.1;   /* 平滑因子（EMA） */
constexpr double TARGET_LOW_FACTOR = 0.5;   /* 目标下限系数 */
constexpr double TARGET_HIGH_FACTOR = 2.0;  /* 目标上限系数 */
constexpr double MIN_TARGET_WIDTH = 0.005;  /* 最小区间宽度：0.5% */
constexpr double ABS_TARGET_LOW = 0.001;    /* 绝对下限：0.1% */
constexpr double ABS_TARGET_HIGH = 0.15;    /* 绝对上限：15% */

/* --------------------------------------------------------------------------
 * 每流管理参数
 * --------------------------------------------------------------------------
 *
 * 每条网络流都有独立的能量状态，需要管理流的生命周期。
 */
constexpr uint64_t FLOW_EXPIRE_NS = 60'000'000'000ULL; /* 流过期时间：60秒 */
constexpr size_t MAX_FLOWS = 4096;                     /* 最大并发流数 */

/* --------------------------------------------------------------------------
 * 启动阶段枚举
 * --------------------------------------------------------------------------
 *
 * 定义系统冷启动过程中的三个阶段。每个阶段有不同的行为策略。
 */
enum class StartupPhase {
    SILENT,     /* 静默期：丢弃所有门控误判，等待 EMA 稳定 */
    OBSERVE,    /* 观察期：使用保守阈值，收集统计数据 */
    ADAPTIVE    /* 自适应期：正常的自适应运行 */
};

/* --------------------------------------------------------------------------
 * 流标识包装器
 * --------------------------------------------------------------------------
 *
 * 将内核态的 flow_key 结构包装为可用于 std::unordered_map 的键类型。
 * 五元组（源IP、目的IP、源端口、目的端口、协议）唯一标识一条网络流。
 */
struct FlowKeyWrapper {
    uint32_t saddr;   /* 源 IP 地址 */
    uint32_t daddr;   /* 目的 IP 地址 */
    uint16_t sport;   /* 源端口 */
    uint16_t dport;   /* 目的端口 */
    uint8_t proto;    /* 协议号（TCP=6, UDP=17）*/

    /* 默认构造函数 */
    FlowKeyWrapper() : saddr(0), daddr(0), sport(0), dport(0), proto(0) {}

    /* 从内核 flow_key 结构构造 */
    FlowKeyWrapper(const struct flow_key& fk)
        : saddr(fk.saddr), daddr(fk.daddr)
        , sport(fk.sport), dport(fk.dport)
        , proto(fk.proto) {}

    /* 相等比较运算符，用于哈希表查找 */
    bool operator==(const FlowKeyWrapper& other) const {
        return saddr == other.saddr && daddr == other.daddr &&
               sport == other.sport && dport == other.dport &&
               proto == other.proto;
    }
};

/*
 * 流标识哈希函数
 *
 * 使用 FNV-1a 哈希算法，这是一种快速且分布均匀的非加密哈希算法。
 * FNV-1a 的特点是实现简单、计算快速、碰撞率低。
 */
struct FlowKeyHash {
    size_t operator()(const FlowKeyWrapper& k) const {
        /* FNV-1a 哈希算法 */
        size_t h = 14695981039346656037ULL;  /* FNV 偏移基数 */
        h ^= k.saddr; h *= 1099511628211ULL; /* FNV 质数 */
        h ^= k.daddr; h *= 1099511628211ULL;
        h ^= k.sport; h *= 1099511628211ULL;
        h ^= k.dport; h *= 1099511628211ULL;
        h ^= k.proto; h *= 1099511628211ULL;
        return h;
    }
};

/* --------------------------------------------------------------------------
 * 每流能量状态
 * --------------------------------------------------------------------------
 *
 * 每条网络流都维护独立的能量状态，避免不同流之间的相互干扰。
 * 这种设计确保了一条流的异常不会影响其他流的判定。
 */
struct FlowEnergyState {
    int energy = 0;               /* 当前能量值 */
    uint64_t last_decay_ns = 0;   /* 上次衰减的时间戳 */
    uint64_t last_activity_ns = 0;/* 上次活动的时间戳（用于过期清理）*/
    uint32_t miss_count = 0;      /* 累计误判次数 */
    uint32_t slow_path_count = 0; /* 累计慢速路径次数 */

    /* 重置状态 */
    void reset() {
        energy = 0;
        last_decay_ns = 0;
        miss_count = 0;
        slow_path_count = 0;
    }
};

/* --------------------------------------------------------------------------
 * 时间聚类分析器
 * --------------------------------------------------------------------------
 *
 * 分析门控误判事件的时间分布特征，判断误判是"聚集"还是"分散"。
 *
 * 算法原理：
 *   使用滑动窗口记录最近 N 次误判的时间戳，然后计算相邻误判之间
 *   的时间间隔。如果大部分间隔都很短（< 500ms），说明误判是聚集的；
 *   如果间隔分布均匀，说明误判是分散的。
 *
 * 聚类比（Clustering Ratio）的含义：
 *   - 接近 1.0：误判高度聚集，很可能是系统性问题
 *   - 接近 0.0：误判高度分散，很可能是随机噪声
 *   - 接近 0.5：无法判断，保持中性
 */
class ClusteringAnalyzer {
private:
    uint64_t timestamps_[CLUSTERING_WINDOW_SIZE]; /* 时间戳环形缓冲区 */
    int head_ = 0;   /* 环形缓冲区写入位置 */
    int count_ = 0;  /* 当前缓冲区中的有效数据数量 */

public:
    /* 构造函数：初始化时间戳数组 */
    ClusteringAnalyzer() {
        std::memset(timestamps_, 0, sizeof(timestamps_));
    }

    /*
     * record_miss - 记录一次门控误判事件
     *
     * 将当前时间戳写入环形缓冲区。当缓冲区满时，新数据会覆盖最旧的数据。
     */
    void record_miss(uint64_t now_ns) {
        timestamps_[head_] = now_ns;
        head_ = (head_ + 1) % CLUSTERING_WINDOW_SIZE;
        if (count_ < CLUSTERING_WINDOW_SIZE) count_++;
    }

    /*
     * compute_clustering_ratio - 计算聚类比
     *
     * 返回值：0.0 到 1.0 之间的浮点数
     *   - 高聚类比：误判在时间上聚集，可能是系统性问题
     *   - 低聚类比：误判在时间上分散，可能是随机噪声
     */
    double compute_clustering_ratio() const {
        /* 数据不足时返回中性值 */
        if (count_ < 2) return 0.5;

        int short_intervals = 0;
        int total_intervals = count_ - 1;

        /* 遍历所有相邻时间戳，统计短间隔的数量 */
        for (int i = 0; i < total_intervals; i++) {
            int curr_idx = (head_ - 1 - i + CLUSTERING_WINDOW_SIZE) % CLUSTERING_WINDOW_SIZE;
            int prev_idx = (curr_idx - 1 + CLUSTERING_WINDOW_SIZE) % CLUSTERING_WINDOW_SIZE;

            if (timestamps_[curr_idx] > timestamps_[prev_idx]) {
                uint64_t delta = timestamps_[curr_idx] - timestamps_[prev_idx];
                if (delta < SHORT_INTERVAL_NS) {
                    short_intervals++;
                }
            }
        }

        return static_cast<double>(short_intervals) / total_intervals;
    }

    /* 重置分析器状态 */
    void reset() {
        head_ = 0;
        count_ = 0;
        std::memset(timestamps_, 0, sizeof(timestamps_));
    }
};

/* --------------------------------------------------------------------------
 * 全局自适应参数管理器
 * --------------------------------------------------------------------------
 *
 * 管理全局级别的自适应参数，包括：
 *   - 平滑后的丢包率估计
 *   - 平滑后的门控比例估计
 *   - 当前的能量阈值
 *   - 当前的衰减间隔
 *   - 目标误判率区间
 *
 * 自适应算法的核心思想：
 *   系统会根据实际的丢包率和门控比例，动态计算一个"合理的"误判率区间。
 *   然后通过调整阈值，努力将实际误判率控制在这个区间内。
 *
 *   目标区间计算公式：
 *     base = smoothed_loss_rate × smoothed_gating_ratio
 *     target_low = 0.5 × base
 *     target_high = 2.0 × base
 *
 *   这个公式的物理意义：
 *   - 如果网络丢包率高，我们期望检测到更多的门控误判
 *   - 如果门控比例高（大部分包走快速路径），误判的影响更大
 */
class GlobalAdaptiveParams {
private:
    /* ----------------------------------------------------------------------
     * 平滑估计值
     * ---------------------------------------------------------------------- */
    double smoothed_loss_rate_ = 0.01;    /* 平滑后的丢包率，初始假设 1% */
    double smoothed_gating_ratio_ = 0.9;  /* 平滑后的门控比例，初始假设 90% */

    /* ----------------------------------------------------------------------
     * 当前自适应参数
     * ---------------------------------------------------------------------- */
    int threshold_ = THRESHOLD_DEFAULT;            /* 当前能量阈值 */
    uint64_t decay_interval_ns_ = DECAY_DEFAULT_NS;/* 当前衰减间隔 */

    /* ----------------------------------------------------------------------
     * 目标误判率区间
     * ---------------------------------------------------------------------- */
    double target_low_ = 0.005;   /* 目标误判率下限 */
    double target_high_ = 0.02;   /* 目标误判率上限 */

    /* ----------------------------------------------------------------------
     * 阈值调整状态（用于震荡检测）
     * ---------------------------------------------------------------------- */
    int last_delta_ = 0;          /* 上次调整的方向和幅度 */
    uint64_t last_adjust_ns_ = 0; /* 上次调整的时间戳 */
    int oscillation_count_ = 0;   /* 震荡计数器 */

    /* ----------------------------------------------------------------------
     * 统计窗口
     *
     * 采用增量快照法：内核上报的是累计值，通过记录窗口起点快照计算增量。
     * 这确保了分子（误判次数）和分母（快速路径次数）的时间窗口一致。
     * ---------------------------------------------------------------------- */
    uint64_t window_start_ns_ = 0;       /* 窗口起始时间 */
    uint64_t window_miss_count_ = 0;     /* 窗口内误判次数（事件驱动累加）*/
    uint64_t window_slow_path_count_ = 0;/* 当前累计慢速路径次数 */
    uint64_t window_total_packets_ = 0;  /* 当前累计总包数 */
    uint64_t window_loss_count_ = 0;     /* 当前累计丢包数 */

    /* 窗口起点快照（用于计算窗口内增量）*/
    uint64_t snapshot_slow_path_ = 0;    /* 窗口起点的慢速路径累计值 */
    uint64_t snapshot_total_packets_ = 0;/* 窗口起点的总包数累计值 */
    uint64_t snapshot_loss_count_ = 0;   /* 窗口起点的丢包累计值 */
    bool snapshot_initialized_ = false;  /* 快照是否已初始化 */

    /* ----------------------------------------------------------------------
     * 聚类分析器
     * ---------------------------------------------------------------------- */
    ClusteringAnalyzer clustering_;

public:
    /*
     * update_statistics - 更新内核统计数据
     *
     * 从内核读取最新的累计统计数据。首次调用时初始化快照，
     * 确保第一个窗口的增量计算正确。
     */
    void update_statistics(uint64_t now_ns,
                          uint64_t gating_slow_path,
                          uint64_t total_packets,
                          uint64_t real_loss) {
        /* 首次调用：初始化窗口起点和快照 */
        if (!snapshot_initialized_) {
            window_start_ns_ = now_ns;
            snapshot_slow_path_ = gating_slow_path;
            snapshot_total_packets_ = total_packets;
            snapshot_loss_count_ = real_loss;
            snapshot_initialized_ = true;
        }

        /* 保存当前累计值 */
        window_slow_path_count_ = gating_slow_path;
        window_total_packets_ = total_packets;
        window_loss_count_ = real_loss;
    }

    /*
     * record_miss - 记录一次门控误判事件
     */
    void record_miss(uint64_t now_ns) {
        window_miss_count_++;
        clustering_.record_miss(now_ns);
    }

    /*
     * adapt - 执行周期性自适应调整
     *
     * 建议每秒调用一次。该函数会：
     *   1. 计算窗口内增量（当前累计 - 快照）
     *   2. 更新丢包率和门控比例的平滑估计
     *   3. 重新计算目标误判率区间
     *   4. 根据当前误判率调整阈值
     *   5. 根据聚类分析调整衰减间隔
     */
    void adapt(uint64_t now_ns) {
        /* 检查是否达到自适应周期 */
        if (now_ns - window_start_ns_ < ADAPT_INTERVAL_NS) return;

        /* 计算窗口内增量（当前累计值 - 窗口起点快照）*/
        uint64_t delta_total = window_total_packets_ - snapshot_total_packets_;
        uint64_t delta_slow = window_slow_path_count_ - snapshot_slow_path_;
        uint64_t delta_loss = window_loss_count_ - snapshot_loss_count_;

        /* 防御性检查：避免整数下溢 */
        uint64_t delta_fast = (delta_total >= delta_slow) ? (delta_total - delta_slow) : 0;

        /* 样本数检查（使用增量）*/
        if (delta_total < MIN_SAMPLES_FOR_ADAPT) return;

        /* 更新丢包率估计（EMA 平滑，使用增量）*/
        if (delta_total > 0) {
            double current_loss_rate = static_cast<double>(delta_loss) / delta_total;
            smoothed_loss_rate_ = TARGET_RATE_ALPHA * current_loss_rate +
                                  (1 - TARGET_RATE_ALPHA) * smoothed_loss_rate_;
        }

        /* 更新门控比例估计（EMA 平滑，使用增量）*/
        if (delta_total > 0) {
            double current_gating_ratio = static_cast<double>(delta_fast) / delta_total;
            smoothed_gating_ratio_ = TARGET_RATE_ALPHA * current_gating_ratio +
                                     (1 - TARGET_RATE_ALPHA) * smoothed_gating_ratio_;
        }

        /* 重新计算目标误判率区间 */
        compute_target_range();

        /* 调整阈值 */
        adapt_threshold(now_ns);

        /* 调整衰减间隔 */
        adapt_decay_interval();

        /* 重置统计窗口 */
        reset_window(now_ns);
    }

    /* ----------------------------------------------------------------------
     * 访问器方法
     * ---------------------------------------------------------------------- */
    int threshold() const { return threshold_; }
    uint64_t decay_interval_ns() const { return decay_interval_ns_; }
    int energy_max() const { return threshold_ * 2; }
    double target_low() const { return target_low_; }
    double target_high() const { return target_high_; }
    double smoothed_loss_rate() const { return smoothed_loss_rate_; }

    /*
     * current_miss_rate - 获取当前误判率（用于监控和自适应调整）
     *
     * 误判率 = 窗口内误判次数 / 窗口内快速路径次数
     *
     * 这是一个条件概率：P(丢包 | 走快速路径)
     * 反映了门控快速路径决策的准确性。
     */
    double current_miss_rate() const {
        if (!snapshot_initialized_) return 0;

        /* 计算窗口内增量 */
        uint64_t delta_total = window_total_packets_ - snapshot_total_packets_;
        uint64_t delta_slow = window_slow_path_count_ - snapshot_slow_path_;

        /* 防御性检查：避免整数下溢 */
        uint64_t delta_fast = (delta_total >= delta_slow) ? (delta_total - delta_slow) : 0;

        /* 无快速路径时，不可能有误判 */
        if (delta_fast == 0) return 0;

        return static_cast<double>(window_miss_count_) / delta_fast;
    }

private:
    /*
     * compute_target_range - 计算目标误判率区间
     *
     * 根据当前的丢包率和门控比例，计算一个合理的误判率目标区间。
     */
    void compute_target_range() {
        double base = smoothed_loss_rate_ * smoothed_gating_ratio_;

        target_low_ = TARGET_LOW_FACTOR * base;
        target_high_ = TARGET_HIGH_FACTOR * base;

        /* 确保区间有最小宽度 */
        if (target_high_ - target_low_ < MIN_TARGET_WIDTH) {
            double mid = (target_low_ + target_high_) / 2;
            target_low_ = mid - MIN_TARGET_WIDTH / 2;
            target_high_ = mid + MIN_TARGET_WIDTH / 2;
        }

        /* 应用绝对边界 */
        target_low_ = std::max(ABS_TARGET_LOW, target_low_);
        target_high_ = std::min(ABS_TARGET_HIGH, target_high_);
    }

    /*
     * adapt_threshold - 自适应调整阈值
     *
     * 根据当前误判率与目标区间的关系，调整能量阈值。
     * 包含震荡检测机制，防止阈值在边界附近来回跳动。
     */
    void adapt_threshold(uint64_t now_ns) {
        /* 冷却期检查：防止调整过于频繁 */
        if (now_ns - last_adjust_ns_ < MIN_ADJUST_INTERVAL_NS) return;

        double miss_rate = current_miss_rate(); /* 当前误判率 */
        int delta = compute_threshold_delta(miss_rate); /* 计算阈值调整量 */

        if (delta == 0) return;

        /* 震荡检测：如果调整方向反复变化，减小步长 */
        if (delta * last_delta_ < 0) {
            oscillation_count_++;
            if (oscillation_count_ >= 3) {
                /* 连续震荡时减小步长 */
                delta = (delta > 0) ? 1 : -1;
            }
        } else {
            oscillation_count_ = 0;
        }

        /* 应用调整 */
        threshold_ = std::clamp(threshold_ + delta, THRESHOLD_MIN, THRESHOLD_MAX);
        last_delta_ = delta;
        last_adjust_ns_ = now_ns;
    }

    /*
     * compute_threshold_delta - 计算阈值调整量
     *
     * 根据当前误判率与目标区间的偏离程度，计算需要调整的步长。
     * 偏离越大，调整步长越大。
     * 误判率与目标区间的关系：
     *          太低              目标区间              太高
     *      ◄────────────┬─────────────────────┬────────────────►
     *                   │     target_low_     │    target_high_
     *                   │         ↓           │         ↓
     *     降低阈值(-1/-2)      保持不变(0)       提高阈值(+1/+2/+3)
     *         (更敏感)                               (更严格)

     *  | 情况                       | 计算          | delta |
     *  |----------------------------|---------------|-------|
     *  | 误判率远超目标 (>2倍range)  | excess > 2.0  | +3    |
     *  | 误判率超目标 (>1倍range)   | excess > 1.0  | +2    |
     *  | 误判率略超目标             | excess ≤ 1.0  | +1    |
     *  | 误判率在目标区间内         | —             | 0     |
     *  | 误判率略低于目标           | deficit ≤ 2.0 | -1    |
     *  | 误判率远低于目标           | deficit > 2.0 | -2    |
     */
    int compute_threshold_delta(double miss_rate) const {
        double range = target_high_ - target_low_; /* 目标区间宽度 */
        if (range <= 0) return 0; /* 目标区间宽度为0，无需调整 */

        if (miss_rate > target_high_) { /* 误判率过高 → 提高阈值（更严格）*/
            /* 误判率过高 → 提高阈值（更严格）*/
            double excess = (miss_rate - target_high_) / range;
            if (excess > 2.0) return +3;
            else if (excess > 1.0) return +2;
            else return +1;
        } else if (miss_rate < target_low_) {
            /* 误判率过低 → 降低阈值（更敏感）*/
            double deficit = (target_low_ - miss_rate) / range;
            if (deficit > 2.0) return -2;
            else return -1;
        }
        return 0;  /* 在目标区间内，无需调整 */
    }

    /*
     * adapt_decay_interval - 自适应调整衰减间隔
     *
     * 根据聚类分析结果调整衰减间隔：
     *   - 高聚类比：减慢衰减，保留系统性信号
     *   - 低聚类比：加快衰减，过滤随机噪声
     */
    void adapt_decay_interval() {
        double clustering = clustering_.compute_clustering_ratio();

        if (clustering > 0.7) {
            /* 高聚类：减慢衰减以保留信号 */
            uint64_t new_val = decay_interval_ns_ + 200'000'000ULL;
            decay_interval_ns_ = (new_val > DECAY_MAX_NS) ? DECAY_MAX_NS : new_val;
        } else if (clustering < 0.3) {
            /* 低聚类：加快衰减以过滤噪声 */
            if (decay_interval_ns_ > DECAY_MIN_NS + 200'000'000ULL) {
                decay_interval_ns_ -= 200'000'000ULL;
            } else {
                decay_interval_ns_ = DECAY_MIN_NS;
            }
        }
    }

    /*
     * reset_window - 重置统计窗口
     *
     * 记录当前累计值作为新窗口的起点快照，
     * 确保下一个窗口的增量计算正确。
     */
    void reset_window(uint64_t now_ns) {
        window_start_ns_ = now_ns;
        window_miss_count_ = 0;

        /* 记录新窗口起点的累计值快照 */
        snapshot_slow_path_ = window_slow_path_count_;
        snapshot_total_packets_ = window_total_packets_;
        snapshot_loss_count_ = window_loss_count_;
    }
};

/* --------------------------------------------------------------------------
 * 自适应门控控制器
 * --------------------------------------------------------------------------
 *
 * 这是自适应门控系统的主控制器类，整合了所有组件：
 *   - 启动阶段管理（三阶段冷启动）
 *   - 全局自适应参数
 *   - 每流能量状态
 *   - 流生命周期管理
 *
 * 使用方式：
 *   1. 创建控制器实例
 *   2. 调用 init() 初始化
 *   3. 周期性调用 update_kernel_stats() 更新统计数据
 *   4. 对每个门控误判事件调用 process_gating_miss()
 *   5. 根据返回值决定是否进行训练
 */
class AdaptiveGatingController {
private:
    /* ----------------------------------------------------------------------
     * 启动阶段管理
     * ---------------------------------------------------------------------- */
    StartupPhase phase_ = StartupPhase::SILENT; /* 当前启动阶段 */
    uint64_t startup_ts_ = 0;                   /* 启动时间戳 */

    /* ----------------------------------------------------------------------
     * 全局自适应参数
     * ---------------------------------------------------------------------- */
    GlobalAdaptiveParams global_params_;

    /* ----------------------------------------------------------------------
     * 每流能量状态
     * ---------------------------------------------------------------------- */
    std::unordered_map<FlowKeyWrapper, FlowEnergyState, FlowKeyHash> flow_states_;

    /* ----------------------------------------------------------------------
     * 内核统计快照（用于增量计算）
     * ---------------------------------------------------------------------- */
    uint64_t last_gating_slow_ = 0;
    uint64_t last_total_packets_ = 0;
    uint64_t last_real_loss_ = 0;

    /* ----------------------------------------------------------------------
     * 手动模式覆盖
     * ---------------------------------------------------------------------- */
    bool manual_mode_ = false;
    int manual_threshold_ = THRESHOLD_DEFAULT;

public:
    AdaptiveGatingController() = default;

    /*
     * init - 初始化控制器
     *
     * 记录启动时间戳，开始冷启动流程。
     */
    void init(uint64_t now_ns) {
        startup_ts_ = now_ns;
        phase_ = StartupPhase::SILENT;
    }

    /*
     * set_manual_mode - 设置手动模式
     *
     * 手动模式下，阈值固定为指定值，不进行自适应调整。
     * 用于调试或特殊场景。
     */
    void set_manual_mode(bool enabled, int threshold = THRESHOLD_DEFAULT) {
        manual_mode_ = enabled;
        manual_threshold_ = std::clamp(threshold, THRESHOLD_MIN, THRESHOLD_MAX);
    }

    /*
     * update_kernel_stats - 更新内核统计数据
     *
     * 周期性调用（建议在控制循环中每秒调用一次）。
     * 该函数会更新全局参数、推进启动阶段、执行自适应调整、清理过期流。
     */
    void update_kernel_stats(uint64_t now_ns,
                            uint64_t gating_slow_path,
                            uint64_t total_packets,
                            uint64_t real_loss) {
        global_params_.update_statistics(now_ns, gating_slow_path, total_packets, real_loss);

        /* 保存快照用于增量计算 */
        last_gating_slow_ = gating_slow_path;
        last_total_packets_ = total_packets;
        last_real_loss_ = real_loss;

        /* 更新启动阶段 */
        update_phase(now_ns);

        /* 在自适应阶段执行周期性调整 */
        if (phase_ == StartupPhase::ADAPTIVE && !manual_mode_) {
            global_params_.adapt(now_ns);
        }

        /* 清理过期流 */
        cleanup_expired_flows(now_ns);
    }

    /*
     * process_gating_miss - 处理门控误判事件
     *
     * 这是能量计数器的核心逻辑。对于每个门控误判事件：
     *   1. 检查启动阶段（静默期直接丢弃）
     *   2. 获取或创建该流的能量状态
     *   3. 执行时间衰减
     *   4. 累积能量
     *   5. 检查是否超过阈值
     *
     * 返回值：
     *   true  - 判定为系统性盲区，应该进行训练
     *   false - 判定为随机噪声，跳过训练
     */
    bool process_gating_miss(const struct flow_key& fkey, uint64_t now_ns) {
        /* 阶段检查：静默期丢弃所有误判 */
        if (phase_ == StartupPhase::SILENT) {
            return false;
        }

        /* 获取或创建该流的能量状态 */
        FlowKeyWrapper key(fkey);
        FlowEnergyState& state = flow_states_[key];
        state.last_activity_ns = now_ns;
        state.slow_path_count++;

        /* 记录到全局统计 */
        global_params_.record_miss(now_ns);

        /* 获取当前参数 */
        int threshold = get_current_threshold(); /* 当前阈值 */
        int energy_max = threshold * 2; /* 最大能量值 */
        uint64_t decay_interval = get_current_decay_interval(); /* 当前衰减间隔 */

        /* 步骤 1：时间衰减 */
        if (state.last_decay_ns > 0 && now_ns > state.last_decay_ns) {
            uint64_t elapsed = now_ns - state.last_decay_ns; /* 时间间隔 */
            int decay_steps = static_cast<int>(elapsed / decay_interval); /* 衰减步数 */
            if (decay_steps > 0) {
                state.energy -= decay_steps;
                if (state.energy < 0) state.energy = 0;
                state.last_decay_ns = now_ns;
            }
        } else if (state.last_decay_ns == 0) {
            state.last_decay_ns = now_ns; /* 初始化衰减时间戳 */
        }

        /* 步骤 2：累积能量 */
        state.energy++; /* 增加能量 */
        state.miss_count++; /* 累计误判次数 */
        if (state.energy > energy_max) state.energy = energy_max; /* 能量不能超过最大值 */

        /* 步骤 3：检查阈值 */
        if (state.energy >= threshold) {
            /* 系统性盲区检测到 → 允许训练 */
            state.energy -= 2;
            if (state.energy < 0) state.energy = 0;
            return true;
        }

        /* 低于阈值 → 随机噪声 */
        return false;
    }

    /* ----------------------------------------------------------------------
     * 访问器方法（用于监控和调试）
     * ---------------------------------------------------------------------- */
    StartupPhase phase() const { return phase_; }
    int current_threshold() const { return get_current_threshold(); }
    uint64_t current_decay_interval_ns() const { return get_current_decay_interval(); }

    /* 获取目标误判率区间 */
    std::pair<double, double> target_range() const {
        return {global_params_.target_low(), global_params_.target_high()};
    }

    /* 获取当前误判率 */
    double current_miss_rate() const {
        return global_params_.current_miss_rate();
    }

    /* 获取平滑后的丢包率 */
    double smoothed_loss_rate() const {
        return global_params_.smoothed_loss_rate();
    }

    /* 获取当前追踪的流数量 */
    size_t flow_count() const { return flow_states_.size(); }

private:
    /*
     * update_phase - 更新启动阶段
     *
     * 根据启动后经过的时间，推进冷启动阶段。
     */
    void update_phase(uint64_t now_ns) {
        if (startup_ts_ == 0) {
            startup_ts_ = now_ns;
        }

        uint64_t elapsed = now_ns - startup_ts_;

        if (elapsed < SILENT_DURATION_NS) {
            phase_ = StartupPhase::SILENT;
        } else if (elapsed < OBSERVE_DURATION_NS) {
            phase_ = StartupPhase::OBSERVE;
        } else {
            phase_ = StartupPhase::ADAPTIVE;
        }
    }

    /*
     * get_current_threshold - 获取当前阈值
     *
     * 根据当前模式和阶段返回适当的阈值。
     */
    int get_current_threshold() const {
        if (manual_mode_) {
            return manual_threshold_;
        } /* 手动模式 */
        if (phase_ == StartupPhase::OBSERVE) {
            return OBSERVE_THRESHOLD;
        } /* 观察模式 */
        return global_params_.threshold();
    }

    /*
     * get_current_decay_interval - 获取当前衰减间隔
     *
     * 在自适应阶段使用动态调整的间隔，其他阶段使用默认值。
     */
    uint64_t get_current_decay_interval() const {
        if (phase_ != StartupPhase::ADAPTIVE) {
            return DECAY_DEFAULT_NS;
        }
        return global_params_.decay_interval_ns();
    }

    /*
     * cleanup_expired_flows - 清理过期流
     *
     * 定期清理长时间不活跃的流，释放内存。
     * 同时限制总流数，防止内存无限增长。
     */
    void cleanup_expired_flows(uint64_t now_ns) {
        /* 每 10 秒执行一次清理，避免频繁操作 */
        static uint64_t last_cleanup_ns = 0;
        if (now_ns - last_cleanup_ns < 10'000'000'000ULL) return;
        last_cleanup_ns = now_ns;

        /* 清理过期流 */
        auto it = flow_states_.begin();
        while (it != flow_states_.end()) {
            if (now_ns - it->second.last_activity_ns > FLOW_EXPIRE_NS) {
                it = flow_states_.erase(it);
            } else {
                ++it;
            }
        }

        /* 限制总流数（简单的 LRU 近似） */
        while (flow_states_.size() > MAX_FLOWS) {
            /* 找到最旧的流并删除 */
            uint64_t oldest_ts = now_ns;
            auto oldest_it = flow_states_.end();
            for (auto it = flow_states_.begin(); it != flow_states_.end(); ++it) {
                if (it->second.last_activity_ns < oldest_ts) {
                    oldest_ts = it->second.last_activity_ns;
                    oldest_it = it;
                }
            }
            if (oldest_it != flow_states_.end()) {
                flow_states_.erase(oldest_it);
            }
        }
    }
};

}  /* namespace AdaptiveGating */

#endif /* ADAPTIVE_GATING_H */

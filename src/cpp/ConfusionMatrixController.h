/*
 * ConfusionMatrixController.h - 基于混淆矩阵的动态控制器
 *
 * 利用内核态统计的 TP/FP/FN/TN 四象限数据，综合调整：
 *   1. 决策阈值（dead_zone）：控制内核态触发灵敏度
 *   2. 采样策略（sample_boost）：控制用户态训练数据平衡
 *
 * 核心算法：
 *   - 使用 MCC（Matthews Correlation Coefficient）作为综合指标
 *   - MCC 同时考虑四个象限，适合类别不平衡场景
 *   - 通过精确率/召回率分解指导具体调整方向
 *
 * 许可证: GNU Affero General Public License v3.0 或更高版本
 */

#ifndef __CONFUSION_MATRIX_CONTROLLER_H__
#define __CONFUSION_MATRIX_CONTROLLER_H__

#include <cmath>
#include <algorithm>
#include <cstdint>
#include <bpf/libbpf.h>
#include <bpf/bpf.h>
#include "../common.h"
#include "BpfStats.h"

/*
 * ConfusionMatrixController - 混淆矩阵动态控制器
 *
 * 设计原理：
 * ┌──────────────────────────────────────────────────────────────────────┐
 * │                        混淆矩阵四象限                                 │
 * ├──────────────────────┬───────────────────────────────────────────────┤
 * │                      │     实际丢包        │      实际无丢包          │
 * ├──────────────────────┼───────────────────────────────────────────────┤
 * │ 预测高风险           │ TP（正确预警）      │ FP（误报，浪费资源）     │
 * │ 预测低风险           │ FN（漏报，最危险）  │ TN（正确放行）           │
 * └──────────────────────┴───────────────────────────────────────────────┘
 *
 * 调整策略：
 *   - FP 多（误报）→ 提高阈值，减少干预频率
 *   - FN 多（漏报）→ 降低阈值，增加敏感度
 *   - 使用 EWMA 平滑，避免策略频繁震荡
 */
class ConfusionMatrixController {
public:
    /* 构造函数 */
    ConfusionMatrixController(int stats_map_fd, int dynamic_ctrl_map_fd)
        : stats_map_fd_(stats_map_fd)
        , dynamic_ctrl_map_fd_(dynamic_ctrl_map_fd)
        , current_dead_zone_(DYNAMIC_DEAD_ZONE_DEFAULT)
        , current_sample_boost_(DYNAMIC_SAMPLE_BOOST_DEFAULT)
        , smooth_precision_(0.5f)
        , smooth_recall_(0.5f)
        , smooth_f1_(0.5f)
        , smooth_mcc_(0.0f)
        , last_tp_(0), last_fp_(0), last_fn_(0), last_tn_(0)
        , last_update_ns_(0)
        , enabled_(true)
    {
        /* 初始化时同步默认值到内核 */
        sync_to_kernel();
    }

    /*
     * update - 主更新函数（每秒调用一次）
     *
     * 从内核读取混淆矩阵，计算指标，调整参数。
     * 返回：是否发生了参数调整
     */
    bool update(uint64_t now_ns) {
        if (!enabled_) return false;

        /* 速率限制：最小调整间隔 */
        if (now_ns - last_update_ns_ < DYNAMIC_ADJUST_INTERVAL_NS) {
            return false;
        }
        last_update_ns_ = now_ns;

        /* 步骤 1：从内核读取混淆矩阵 */
        uint64_t tp = 0, fp = 0, fn = 0, tn = 0;
        if (!read_confusion_matrix(tp, fp, fn, tn)) {
            return false;
        }

        /* 步骤 2：计算增量（只看最近一个周期）*/
        uint64_t delta_tp = (tp >= last_tp_) ? (tp - last_tp_) : tp;
        uint64_t delta_fp = (fp >= last_fp_) ? (fp - last_fp_) : fp;
        uint64_t delta_fn = (fn >= last_fn_) ? (fn - last_fn_) : fn;
        uint64_t delta_tn = (tn >= last_tn_) ? (tn - last_tn_) : tn;

        /* 更新快照 */
        last_tp_ = tp;
        last_fp_ = fp;
        last_fn_ = fn;
        last_tn_ = tn;

        /* 步骤 3：数据充足性检查 */
        uint64_t total = delta_tp + delta_fp + delta_fn + delta_tn;
        if (total < 100) {
            /* 数据不足，保持当前策略 */
            return false;
        }

        /* 步骤 4：计算性能指标 */
        Metrics m = compute_metrics(delta_tp, delta_fp, delta_fn, delta_tn);

        /* 步骤 5：EWMA 平滑 */
        constexpr float alpha = DYNAMIC_SMOOTH_ALPHA / 256.0f;
        smooth_precision_ = alpha * m.precision + (1 - alpha) * smooth_precision_;
        smooth_recall_ = alpha * m.recall + (1 - alpha) * smooth_recall_;
        smooth_f1_ = alpha * m.f1 + (1 - alpha) * smooth_f1_;
        smooth_mcc_ = alpha * m.mcc + (1 - alpha) * smooth_mcc_;

        /* 步骤 6：根据指标调整参数 */
        bool adjusted = adjust_parameters();

        /* 步骤 7：同步到内核 */
        if (adjusted) {
            sync_to_kernel();
        }

        return adjusted;
    }

    /* --------------------------------------------------------------------------
     * 访问器方法
     * -------------------------------------------------------------------------- */
    int dead_zone() const { return current_dead_zone_; }
    int sample_boost() const { return current_sample_boost_; }
    float sample_boost_factor() const { return current_sample_boost_ / 100.0f; }

    float precision() const { return smooth_precision_; }
    float recall() const { return smooth_recall_; }
    float f1() const { return smooth_f1_; }
    float mcc() const { return smooth_mcc_; }

    void set_enabled(bool enabled) { enabled_ = enabled; }
    bool is_enabled() const { return enabled_; }

    /* --------------------------------------------------------------------------
     * 诊断信息
     * -------------------------------------------------------------------------- */
    struct DiagInfo {
        int dead_zone;
        int sample_boost;
        float precision;
        float recall;
        float f1;
        float mcc;
        uint64_t total_tp;
        uint64_t total_fp;
        uint64_t total_fn;
        uint64_t total_tn;
    };

    DiagInfo get_diag_info() const {
        return {
            current_dead_zone_,
            current_sample_boost_,
            smooth_precision_,
            smooth_recall_,
            smooth_f1_,
            smooth_mcc_,
            last_tp_,
            last_fp_,
            last_fn_,
            last_tn_
        };
    }

private:
    /* Map 文件描述符 */
    int stats_map_fd_;
    int dynamic_ctrl_map_fd_;

    /* 当前控制参数 */
    int current_dead_zone_;
    int current_sample_boost_;

    /* 平滑后的性能指标 */
    float smooth_precision_;
    float smooth_recall_;
    float smooth_f1_;
    float smooth_mcc_;

    /* 上次统计快照 */
    uint64_t last_tp_, last_fp_, last_fn_, last_tn_;
    uint64_t last_update_ns_;

    /* 启用标志 */
    bool enabled_;

    /* --------------------------------------------------------------------------
     * 内部数据结构
     * -------------------------------------------------------------------------- */
    struct Metrics {
        float precision;   /* 精确率：TP / (TP + FP) */
        float recall;      /* 召回率：TP / (TP + FN) */
        float specificity; /* 特异性：TN / (TN + FP) */
        float f1;          /* F1 分数：2 × P × R / (P + R) */
        float mcc;         /* Matthews 相关系数 */
    };

    /* --------------------------------------------------------------------------
     * 从内核读取混淆矩阵
     *
     * 注意：bpf_percpu_u64_lookup_sum 返回 0 表示成功，-1 表示失败。
     * 如果读取失败，对应值会被初始化为 0。
     * -------------------------------------------------------------------------- */
    bool read_confusion_matrix(uint64_t& tp, uint64_t& fp, uint64_t& fn, uint64_t& tn) {
        if (stats_map_fd_ < 0) return false;

        /* 初始化为 0，防止读取失败时使用垃圾值 */
        tp = fp = fn = tn = 0;

        int key;
        int ret = 0;

        key = STAT_DEBUG_TP;
        if (bpf_percpu_u64_lookup_sum(stats_map_fd_, &key, &tp) != 0) {
            tp = 0;
            ret = -1;
        }

        key = STAT_DEBUG_FP;
        if (bpf_percpu_u64_lookup_sum(stats_map_fd_, &key, &fp) != 0) {
            fp = 0;
            ret = -1;
        }

        key = STAT_DEBUG_FN;
        if (bpf_percpu_u64_lookup_sum(stats_map_fd_, &key, &fn) != 0) {
            fn = 0;
            ret = -1;
        }

        key = STAT_DEBUG_TN;
        if (bpf_percpu_u64_lookup_sum(stats_map_fd_, &key, &tn) != 0) {
            tn = 0;
            ret = -1;
        }

        /* 即使部分读取失败也返回 true，让调用方使用默认值 */
        (void)ret;  /* 静默警告，暂不使用 ret */
        return true;
    }

    /* --------------------------------------------------------------------------
     * 计算性能指标
     *
     * 核心公式：
     *   精确率 = TP / (TP + FP)           正预测中的正确率
     *   召回率 = TP / (TP + FN)           实际正例的覆盖率
     *   特异性 = TN / (TN + FP)           实际负例的识别率
     *   F1     = 2 × P × R / (P + R)      精确率和召回率的调和平均
     *   MCC    = (TP×TN - FP×FN) / sqrt((TP+FP)(TP+FN)(TN+FP)(TN+FN))
     *
     * MCC 的优势：
     *   - 取值范围 [-1, 1]，0 表示随机猜测
     *   - 同时考虑四个象限，适合类别不平衡
     *   - 对 FP 和 FN 同等敏感
     * -------------------------------------------------------------------------- */
    Metrics compute_metrics(uint64_t tp, uint64_t fp, uint64_t fn, uint64_t tn) {
        Metrics m;

        /* 精确率 */
        if (tp + fp > 0) {
            m.precision = static_cast<float>(tp) / (tp + fp);
        } else {
            m.precision = 0.5f;  /* 无预测时默认 50% */
        }

        /* 召回率 */
        if (tp + fn > 0) {
            m.recall = static_cast<float>(tp) / (tp + fn);
        } else {
            m.recall = 0.5f;
        }

        /* 特异性 */
        if (tn + fp > 0) {
            m.specificity = static_cast<float>(tn) / (tn + fp);
        } else {
            m.specificity = 0.5f;
        }

        /* F1 分数 */
        if (m.precision + m.recall > 0) {
            m.f1 = 2.0f * m.precision * m.recall / (m.precision + m.recall);
        } else {
            m.f1 = 0.0f;
        }

        /* MCC（Matthews Correlation Coefficient）
         *
         * MCC = (TP×TN - FP×FN) / sqrt((TP+FP)(TP+FN)(TN+FP)(TN+FN))
         *
         * 使用 double 避免溢出，然后转回 float。
         *
         * 边界情况处理：
         *   - 分母为 0：四项乘积中至少一项为 0，返回 0
         *   - 分子为 0：TP×TN = FP×FN，模型无区分能力，返回 0
         *   - 结果超出 [-1, 1]：理论上不可能，但 clamp 保护
         */
        double d_tp = tp, d_fp = fp, d_fn = fn, d_tn = tn;
        double numerator = d_tp * d_tn - d_fp * d_fn;
        double denominator = std::sqrt(
            (d_tp + d_fp) * (d_tp + d_fn) * (d_tn + d_fp) * (d_tn + d_fn)
        );

        if (denominator > 1e-10) {
            double mcc_raw = numerator / denominator;
            /* 理论上 MCC ∈ [-1, 1]，但浮点误差可能导致微小越界 */
            m.mcc = static_cast<float>(std::clamp(mcc_raw, -1.0, 1.0));
        } else {
            m.mcc = 0.0f;
        }

        return m;
    }

    /* --------------------------------------------------------------------------
     * adjust_parameters - 根据指标调整控制参数
     *
     * 调整策略（基于精确率-召回率权衡）：
     *
     * ┌─────────────────────────────────────────────────────────────────────┐
     * │  场景          │ 精确率 │ 召回率 │ 阈值调整    │ 采样调整           │
     * ├─────────────────────────────────────────────────────────────────────┤
     * │ 误报严重       │  < 10% │  任意  │ +5 提高阈值 │ 降低正样本采样     │
     * │ 误报较多       │  < 30% │  任意  │ +2         │ 略微降低           │
     * │ 漏报严重       │  任意  │  < 20% │ -5 降低阈值 │ 增加正样本采样     │
     * │ 漏报较多       │  任意  │  < 40% │ -2         │ 略微增加           │
     * │ 平衡良好       │  > 30% │  > 40% │ 趋向默认值  │ 趋向 100%          │
     * └─────────────────────────────────────────────────────────────────────┘
     *
     * 附加规则：
     *   - 精确率优先：误报会触发不必要的动作，代价更高
     *   - 当两者冲突时（精确率低但召回率也低），优先处理精确率
     *   - 使用 MCC 作为综合健康度指标，MCC < 0.1 时加大调整幅度
     * -------------------------------------------------------------------------- */
    bool adjust_parameters() {
        int old_dead_zone = current_dead_zone_;
        int old_sample_boost = current_sample_boost_;

        /* 阈值调整量 */
        int threshold_delta = 0;
        /* 采样调整量 */
        int sample_delta = 0;

        /* MCC 健康度系数：MCC 越低，调整越激进 */
        float aggressiveness = 1.0f;
        if (smooth_mcc_ < 0.1f) {
            aggressiveness = 2.0f;  /* MCC 很低，加大调整 */
        } else if (smooth_mcc_ < 0.3f) {
            aggressiveness = 1.5f;
        }

        /* ---------- 精确率分析（误报控制）---------- */
        bool precision_adjusted = false;
        if (smooth_precision_ < 0.10f) {
            /* 精确率极低：严重误报，大幅提高阈值 */
            threshold_delta = static_cast<int>(5 * aggressiveness);
            sample_delta = -30;  /* 大幅降低正样本采样 */
            precision_adjusted = true;
        } else if (smooth_precision_ < 0.30f) {
            /* 精确率低：较多误报 */
            threshold_delta = static_cast<int>(2 * aggressiveness);
            sample_delta = -15;
            precision_adjusted = true;
        }

        /* ---------- 召回率分析（漏报控制）---------- */
        /*
         * 修复逻辑覆盖 Bug：
         *   - 精确率极低（< 0.10）时，优先处理精确率，跳过召回率调整
         *   - 精确率较低（0.10~0.30）时，两者都有问题，取折中方案
         *   - 精确率正常（>= 0.30）时，只考虑召回率
         */
        if (smooth_precision_ >= 0.10f && !precision_adjusted) {
            /* 精确率正常时，完全由召回率主导 */
            if (smooth_recall_ < 0.20f) {
                threshold_delta = static_cast<int>(-5 * aggressiveness);
                sample_delta = 50;
            } else if (smooth_recall_ < 0.40f) {
                threshold_delta = static_cast<int>(-2 * aggressiveness);
                sample_delta = 25;
            }
        } else if (smooth_precision_ >= 0.10f && precision_adjusted) {
            /* 精确率较低但不是极低，且召回率也低时，取折中 */
            if (smooth_recall_ < 0.20f) {
                /* 两者都有问题：阈值调整折中（取平均），采样取较大变化 */
                threshold_delta = (threshold_delta + static_cast<int>(-5 * aggressiveness)) / 2;
                sample_delta = std::max(sample_delta, 50);  /* 优先学习正样本 */
            } else if (smooth_recall_ < 0.40f) {
                threshold_delta = (threshold_delta + static_cast<int>(-2 * aggressiveness)) / 2;
                sample_delta = std::max(sample_delta, 25);
            }
        }

        /* ---------- 平衡状态：趋向默认值 ---------- */
        if (smooth_precision_ >= 0.30f && smooth_recall_ >= 0.40f) {
            /* 指标健康，缓慢趋向默认值 */
            if (current_dead_zone_ > DYNAMIC_DEAD_ZONE_DEFAULT) {
                threshold_delta = -1;
            } else if (current_dead_zone_ < DYNAMIC_DEAD_ZONE_DEFAULT) {
                threshold_delta = 1;
            }

            if (current_sample_boost_ > DYNAMIC_SAMPLE_BOOST_DEFAULT) {
                sample_delta = -5;
            } else if (current_sample_boost_ < DYNAMIC_SAMPLE_BOOST_DEFAULT) {
                sample_delta = 5;
            }
        }

        /* ---------- 应用调整（带边界保护）---------- */
        current_dead_zone_ = std::clamp(
            current_dead_zone_ + threshold_delta,
            DYNAMIC_DEAD_ZONE_MIN,
            DYNAMIC_DEAD_ZONE_MAX
        );

        current_sample_boost_ = std::clamp(
            current_sample_boost_ + sample_delta,
            DYNAMIC_SAMPLE_BOOST_MIN,
            DYNAMIC_SAMPLE_BOOST_MAX
        );

        /* 返回是否发生变化 */
        return (current_dead_zone_ != old_dead_zone) ||
               (current_sample_boost_ != old_sample_boost);
    }

    /* --------------------------------------------------------------------------
     * sync_to_kernel - 将动态参数同步到内核 Map
     * -------------------------------------------------------------------------- */
    void sync_to_kernel() {
        if (dynamic_ctrl_map_fd_ < 0) return;

        struct dynamic_ctrl_config cfg;
        cfg.dead_zone = current_dead_zone_;
        cfg.sample_boost_pct = current_sample_boost_;
        cfg.current_precision_pct = static_cast<int>(smooth_precision_ * 100);
        cfg.current_recall_pct = static_cast<int>(smooth_recall_ * 100);
        cfg.current_f1_pct = static_cast<int>(smooth_f1_ * 100);
        cfg.current_mcc_pct = static_cast<int>(smooth_mcc_ * 100);
        cfg.reserved[0] = 0;
        cfg.reserved[1] = 0;

        int key = DYNAMIC_CTRL_MAP_KEY;
        bpf_map_update_elem(dynamic_ctrl_map_fd_, &key, &cfg, BPF_ANY);
    }
};

#endif  /* __CONFUSION_MATRIX_CONTROLLER_H__ */


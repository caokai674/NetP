/*
 * Dashboard.h - NetPredictor 实时监控仪表盘
 *
 * 本文件实现了一个类似 htop/bpftop 风格的终端实时监控界面，用于展示
 * NetPredictor 系统的运行状态。采用 ANSI 转义序列技术实现无闪烁刷新。
 *
 * 设计理念：
 *
 *   在传统的命令行程序中，输出信息通常是"追加式"的，新内容不断向下滚动。
 *   但对于实时监控场景，我们需要"原地刷新"——在固定位置更新数据，就像
 *   汽车仪表盘一样。本模块借鉴了 htop、bpftop 等经典工具的设计思路。
 *
 * 核心技术：
 *
 *   1. ANSI 转义序列
 *      终端模拟器（如 xterm、gnome-terminal）支持一套标准的控制字符，
 *      称为 ANSI 转义序列。通过发送特定的字符组合，可以控制光标位置、
 *      清除屏幕内容、设置文字颜色等。例如：
 *        - "\033[2J"    清除整个屏幕
 *        - "\033[H"     将光标移动到左上角 (1,1)
 *        - "\033[8;1H"  将光标移动到第 8 行第 1 列
 *        - "\033[?25l"  隐藏光标（避免闪烁）
 *        - "\033[?25h"  显示光标
 *        - "\033[32m"   设置文字为绿色
 *        - "\033[0m"    重置所有属性
 *
 *   2. 原子变量与线程安全
 *      仪表盘运行在独立的渲染线程中，而统计数据由主线程和 eBPF 回调更新。
 *      使用 std::atomic 原子变量确保多线程环境下的数据一致性，无需加锁。
 *
 *   3. 速率计算
 *      通过记录上一次采样时的计数值和时间戳，计算两次采样之间的差值，
 *      从而得到每秒处理的数据包数（pps）和训练样本数（tps）。
 *
 * 显示内容：
 *
 *   - 系统状态：预热模式/运行模式、运行时长
 *   - 流量统计：总包数、TCP/UDP 流数、处理速率
 *   - AI 统计：训练样本数、推理次数、高风险预测数
 *   - 优化效率：快速路径比例、机械门控比例
 *   - 动作统计：QoS 提权次数、克隆次数、拦截次数
 *   - 异常事件：丢包事件、门控误判、熔断触发
 *   - 探测状态：置信度、拥塞指数
 *   - 自适应门控：阶段、阈值、误判率
 *
 * 许可证: GNU Affero General Public License v3.0 或更高版本
 */

#ifndef DASHBOARD_H
#define DASHBOARD_H

#include <iostream>
#include <iomanip>
#include <sstream>
#include <vector>
#include <atomic>
#include <chrono>
#include <thread>
#include <string>
#include <cstring>
#include <array>
#include <bpf/bpf.h>
#include "../common.h"
#include "BpfStats.h"

/* --------------------------------------------------------------------------
 * MetricHistory - 环形缓冲区：存储 30 秒历史数据（1Hz 采样）
 * -------------------------------------------------------------------------- */
struct MetricHistory {
    static constexpr int SIZE = 30;
    std::array<float, SIZE> values{};
    int write_pos = 0;
    float sum = 0;
    float peak = 0;
    int count = 0;

    void push(float val) {
        sum -= values[write_pos];
        values[write_pos] = val;
        sum += val;
        write_pos = (write_pos + 1) % SIZE;
        if (count < SIZE) count++;
        peak = std::max(peak, val);
    }

    float avg() const { return count > 0 ? sum / count : 0; }
    float current() const {
        int pos = (write_pos - 1 + SIZE) % SIZE;
        return values[pos];
    }
};

/* --------------------------------------------------------------------------
 * ExperimentData - 实验模式数据
 * -------------------------------------------------------------------------- */
struct ExperimentData {
    MetricHistory rtt_ms;
    MetricHistory throughput_mbps;
    MetricHistory loss_rate_pct;

    enum Phase { BASELINE, TREATMENT, RECOVERY };
    Phase phase = BASELINE;

    struct Snapshot {
        float rtt_avg = 0;
        float throughput_avg = 0;
        float loss_rate_avg = 0;
    } baseline;

    void save_baseline() {
        baseline.rtt_avg = rtt_ms.avg();
        baseline.throughput_avg = throughput_mbps.avg();
        baseline.loss_rate_avg = loss_rate_pct.avg();
    }
};

/* --------------------------------------------------------------------------
 * DebugStats - 调试模式统计数据
 * --------------------------------------------------------------------------
 *
 * 仅在 --debug 模式下收集，用于评估预测准确性和监控神经网络状态。
 * 采用懒收集策略：非 debug 模式下零开销。
 */
struct DebugStats {
    /* 预测准确性统计（混淆矩阵）*/
    std::atomic<uint64_t> true_positive{0};   /* 预测高风险且实际丢包 */
    std::atomic<uint64_t> false_positive{0};  /* 预测高风险但无丢包 */
    std::atomic<uint64_t> true_negative{0};   /* 预测低风险且无丢包 */
    std::atomic<uint64_t> false_negative{0};  /* 预测低风险但实际丢包 */

    /* 神经网络状态（最近一次训练）*/
    std::atomic<int> last_prediction{0};      /* 最近预测值 (×100 缩放) */
    std::atomic<int> last_target{0};          /* 最近目标值 (×100 缩放) */
    std::atomic<int> last_gradient{0};        /* 最近梯度大小 (×10000 缩放) */

    /* 最近样本特征（7维，×100 缩放存储）*/
    std::array<std::atomic<int>, INPUT_DIM> last_input{};

    /* 活跃流统计 */
    std::atomic<uint32_t> active_tcp_flows{0};
    std::atomic<uint32_t> active_udp_flows{0};

    DebugStats() {
        for (auto& v : last_input) v.store(0, std::memory_order_relaxed);
    }
};

/* --------------------------------------------------------------------------
 * Dashboard 类 - 实时监控仪表盘
 * --------------------------------------------------------------------------
 *
 * 本类封装了终端仪表盘的全部功能，包括：
 *   - 统计计数器的存储（原子变量）
 *   - 后台渲染线程的管理
 *   - 界面布局与绘制
 *   - 速率计算与数字格式化
 *
 * 使用方式：
 *   1. 创建 Dashboard 对象，传入网卡名和统计 Map 文件描述符
 *   2. 调用 start() 启动后台渲染线程
 *   3. 在主线程中更新各个原子计数器
 *   4. 程序退出前调用 stop() 停止渲染
 */

class Dashboard {
public:
    /* 输出模式枚举 */
    enum class OutputMode {
        SILENT,     /* 静默模式：仅启动/关闭消息 */
        MINIMAL,    /* 最小模式：单行状态 */
        STANDARD,   /* 标准模式：优化后的仪表盘 */
        DETAILED,   /* 详细模式：标准 + 性能指标 */
        DEBUG,      /* 调试模式：详细 + 混淆矩阵 */
        EXPERIMENT  /* 实验模式：聚焦核心指标 + 趋势图 */
    };

    /*
     * 刷新间隔常量
     *
     * 控制仪表盘的更新频率。1000 毫秒（1 秒）是一个平衡点：
     * 太快会增加 CPU 开销，太慢则无法及时反映系统状态变化。
     */
    static constexpr int REFRESH_INTERVAL_MS = 1000;

    /* ----------------------------------------------------------------------
     * 统计计数器（原子变量）
     * ----------------------------------------------------------------------
     *
     * 使用 std::atomic 确保多线程环境下的数据一致性。这些计数器由主线程
     * 的 eBPF 回调函数更新，由渲染线程读取显示。原子操作保证了读写的
     * 原子性，无需使用互斥锁。
     */
    std::atomic<uint64_t> train_count{0};          /* 累计训练样本数 */
    std::atomic<uint64_t> loss_events{0};          /* 检测到的真实丢包事件数 */
    std::atomic<uint64_t> high_risk_events{0};     /* AI 预测为高风险的次数 */
    std::atomic<uint64_t> low_confidence_skips{0}; /* 因置信度过低而跳过训练的次数 */
    std::atomic<uint64_t> label_stale_skips{0};    /* 因网络剧变导致标签过时跳过训练 */
    std::atomic<uint64_t> gating_misses{0};        /* 机械门控误判次数（漏报） */
    std::atomic<uint64_t> clone_blocked{0};        /* 克隆操作被三层防线拦截的次数 */
    std::atomic<uint64_t> fuse_triggers{0};        /* 熔断机制触发次数 */

    /* UDP 门控统计（用于分开显示 TCP/UDP 的门控效率）*/
    std::atomic<uint64_t> gating_fast_udp{0};      /* UDP 走机械快速路径的次数 */
    std::atomic<uint64_t> gating_slow_udp{0};      /* UDP 走 AI 慢速路径的次数 */

    /* ----------------------------------------------------------------------
     * 系统状态标志
     * ----------------------------------------------------------------------
     *
     * 这些布尔和整数标志反映系统的当前运行状态，用于界面显示和逻辑判断。
     */
    std::atomic<bool> warmup_mode{true};    /* 是否处于预热模式（收集初始样本） */
    std::atomic<int> warmup_progress{0};    /* 预热进度百分比（0-100） */
    std::atomic<bool> fuse_active{false};   /* 熔断是否激活（克隆功能被禁用） */
    std::atomic<bool> running{false};       /* 渲染线程是否正在运行 */

    /* ----------------------------------------------------------------------
     * 侧信道探测状态
     * ----------------------------------------------------------------------
     *
     * 用于 UDP 流的间接拥塞感知。由于 UDP 协议没有 ACK 反馈机制，
     * 我们通过 TCP/ICMP 探测来间接获取网络拥塞信息。
     */
    std::atomic<int> probe_confidence{0};   /* 探测置信度（0-100%） */
    std::atomic<int> probe_congestion{0};   /* 探测到的拥塞指数（0-100%） */
    std::string probe_target;               /* 当前探测目标地址 */

    /* ----------------------------------------------------------------------
     * 自适应门控状态
     * ----------------------------------------------------------------------
     *
     * 机械门控的阈值不是固定的，而是根据实际误判率动态调整。
     * 系统启动后经历三个阶段：
     *   - SILENT (0)：静默期，只收集数据不调整
     *   - OBSERVE (1)：观察期，计算误判率基准
     *   - ADAPTIVE (2)：自适应期，根据误判率调整阈值
     */
    std::atomic<int> adaptive_threshold{5};       /* 当前自适应阈值 */
    std::atomic<int> adaptive_phase{0};           /* 当前阶段（0/1/2） */
    std::atomic<int> adaptive_miss_rate_pct{0};   /* 当前误判率（乘以 100 存储） */
    std::atomic<int> adaptive_target_low_pct{0};  /* 目标误判率区间下限 */
    std::atomic<int> adaptive_target_high_pct{0}; /* 目标误判率区间上限 */

    /* ----------------------------------------------------------------------
     * 混淆矩阵动态控制器状态
     *
     * 综合利用 TP/FP/FN/TN 四象限数据动态调整：
     *   - 决策阈值（dead_zone）：控制内核态触发灵敏度
     *   - 采样增强（sample_boost）：控制训练数据平衡
     * ---------------------------------------------------------------------- */
    std::atomic<int> cm_dead_zone{30};           /* 当前动态死区阈值 */
    std::atomic<int> cm_sample_boost{100};       /* 当前采样增强百分比 */
    std::atomic<int> cm_precision_pct{0};        /* 当前精确率×100 */
    std::atomic<int> cm_recall_pct{0};           /* 当前召回率×100 */
    std::atomic<int> cm_f1_pct{0};               /* 当前 F1×100 */
    std::atomic<int> cm_mcc_pct{0};              /* 当前 MCC×100（-100~100）*/

    /* ----------------------------------------------------------------------
     * 调试模式数据（仅 --debug 启用时有效）
     * ---------------------------------------------------------------------- */
    DebugStats* debug_stats{nullptr};             /* 调试统计数据指针 */

    /* ----------------------------------------------------------------------
     * TC 队列统计结构
     *
     * 存储从 TC (Traffic Control) 队列读取的统计数据，用于整合展示
     * 内核态 eBPF 统计和网络队列效果，建立完整的因果链
     * ---------------------------------------------------------------------- */
    struct TCQueueStats {
        uint64_t backlog_bytes = 0;      /* 队列积压字节数 */
        uint64_t backlog_packets = 0;    /* 队列积压包数 */
        uint64_t drops = 0;              /* 累计丢包数 */
        uint64_t overlimits = 0;         /* 超限次数 */
        uint64_t high_pkts = 0;          /* 高优先级包数（DSCP模式）*/
        uint64_t high_drops = 0;         /* 高优先级丢包数 */
        uint64_t low_pkts = 0;           /* 低优先级包数 */
        uint64_t low_drops = 0;          /* 低优先级丢包数 */
        bool has_dscp_stats = false;     /* 是否有DSCP统计 */
    };

    TCQueueStats tc_stats_;              /* TC队列统计数据 */
    uint64_t last_tc_drops_ = 0;         /* 上次TC丢包数（用于计算速率）*/

private:
    /* ----------------------------------------------------------------------
     * 私有成员变量
     * ---------------------------------------------------------------------- */
    std::string ifname_;                                  /* 监控的网卡名称 */
    std::chrono::steady_clock::time_point start_time_;    /* 程序启动时间戳 */
    int stats_map_fd_ = -1;                               /* 内核统计 Map 的文件描述符 */
    std::thread render_thread_;                           /* 后台渲染线程对象 */
    int last_panel_lines_ = 0;                            /* 上次渲染的面板行数 */
    bool first_render_ = true;                            /* 是否首次渲染 */
    OutputMode output_mode_ = OutputMode::STANDARD;       /* 当前输出模式 */
    int refresh_interval_ms_ = REFRESH_INTERVAL_MS;       /* 刷新间隔（毫秒）*/
    ExperimentData* experiment_data_{nullptr};            /* 实验模式数据 */

    /*
     * 速率计算所需的历史数据
     *
     * 为了计算每秒处理速率（pps/tps），需要记录上一次采样时的计数值。
     * 速率 = (当前值 - 上次值) / 时间间隔
     */
    uint64_t last_packets_ = 0;                           /* 上次采样时的包计数 */
    uint64_t last_train_ = 0;                             /* 上次采样时的训练计数 */
    std::chrono::steady_clock::time_point last_update_;   /* 上次采样的时间戳 */

    /* 面板宽度常量（不含边框字符） */
    static constexpr int PANEL_INNER_WIDTH = 53;

public:
    /* ----------------------------------------------------------------------
     * 构造函数
     * ----------------------------------------------------------------------
     *
     * 初始化仪表盘对象，记录启动时间作为运行时长计算的基准。
     *
     * 参数：
     *   ifname       - 要监控的网卡名称（如 "eth0"）
     *   stats_map_fd - 内核统计 Map 的文件描述符，用于读取 eBPF 统计数据
     */
    Dashboard(const std::string& ifname, int stats_map_fd)
        : ifname_(ifname), stats_map_fd_(stats_map_fd) {
        start_time_ = std::chrono::steady_clock::now();
        last_update_ = start_time_;
    }

    /*
     * 析构函数
     *
     * 确保渲染线程被正确停止，避免资源泄漏。
     */
    ~Dashboard() {
        stop();
        if (debug_stats) {
            delete debug_stats;
            debug_stats = nullptr;
        }
        if (experiment_data_) {
            delete experiment_data_;
            experiment_data_ = nullptr;
        }
    }

    /* 设置输出模式 */
    void set_mode(OutputMode mode) {
        output_mode_ = mode;
        switch (mode) {
            case OutputMode::SILENT:
                refresh_interval_ms_ = 0;
                break;
            case OutputMode::MINIMAL:
                refresh_interval_ms_ = 5000;
                break;
            default:
                refresh_interval_ms_ = 500;
                break;
        }
    }

    /*
     * start - 启动后台渲染线程
     *
     * 创建一个独立的线程来执行周期性的界面刷新。主线程可以继续处理
     * eBPF 事件，而渲染线程负责定时更新显示内容。
     */
    void start() {
        first_render_ = true;
        last_panel_lines_ = 0;
        running = true;
        render_thread_ = std::thread(&Dashboard::render_loop, this);
    }

    /*
     * stop - 停止渲染线程
     *
     * 设置停止标志并等待渲染线程结束。同时恢复终端光标的显示，
     * 确保程序退出后终端状态正常。
     */
    void stop() {
        running = false;
        if (render_thread_.joinable()) {
            render_thread_.join();
        }
        /* 恢复光标显示 */
        std::cout << "\033[?25h" << std::flush;
    }

    /*
     * enable_debug - 启用调试模式
     *
     * 分配调试统计数据结构。采用懒分配策略：
     * 只有在显式调用此方法时才分配内存，非 debug 模式零开销。
     */
    void enable_debug() {
        if (!debug_stats) {
            debug_stats = new DebugStats();
        }
    }

    /*
     * get_debug_stats - 获取调试统计指针
     *
     * 返回调试统计数据指针，用于主线程更新统计信息。
     * 如果未启用调试模式，返回 nullptr。
     */
    DebugStats* get_debug_stats() const {
        return debug_stats;
    }

    /*
     * enable_experiment_mode - 启用实验模式
     *
     * 分配实验数据结构并切换到 EXPERIMENT 输出模式
     */
    void enable_experiment_mode() {
        if (!experiment_data_) {
            experiment_data_ = new ExperimentData();
        }
        output_mode_ = OutputMode::EXPERIMENT;
    }

    /*
     * set_experiment_phase - 设置实验阶段
     *
     * 切换实验阶段，从 BASELINE 切换到 TREATMENT 时自动保存基线数据
     */
    void set_experiment_phase(ExperimentData::Phase phase) {
        if (!experiment_data_) return;

        if (phase == ExperimentData::TREATMENT &&
            experiment_data_->phase == ExperimentData::BASELINE) {
            experiment_data_->save_baseline();
        }

        experiment_data_->phase = phase;
    }

    /*
     * get_phase_name - 获取当前阶段名称
     *
     * 返回当前实验阶段的字符串表示
     */
    const char* get_phase_name() const {
        if (!experiment_data_) return "N/A";
        switch (experiment_data_->phase) {
            case ExperimentData::BASELINE: return "BASELINE";
            case ExperimentData::TREATMENT: return "TREATMENT";
            case ExperimentData::RECOVERY: return "RECOVERY";
            default: return "UNKNOWN";
        }
    }

    /*
     * print_banner - 打印启动横幅
     *
     * 在程序启动时显示一个美观的欢迎界面，包含项目名称和基本配置信息。
     * 使用 Unicode 制表符绘制边框，提升视觉效果。
     *
     * ANSI 转义序列说明：
     *   \033[2J - 清除整个屏幕
     *   \033[H  - 将光标移动到左上角 (1,1) 位置
     */
    static void print_banner(const std::string& ifname) {
        std::cout << "\033[2J\033[H";
        std::cout << "╔═══════════════════════════════════════════════════╗\n";
        std::cout << "║         NetPredictor · Kernel AI Engine           ║\n";
        std::cout << "╠═══════════════════════════════════════════════════╣\n";
        std::cout << "║  Interface: " << std::left << std::setw(38) << ifname << "║\n";
        std::cout << "║  Mode: TCP White-box + UDP Probe-Assisted         ║\n";
        std::cout << "╚═══════════════════════════════════════════════════╝\n";
        std::cout << std::flush;
    }

    /*
     * print_init_step - 打印初始化步骤状态
     *
     * 在系统初始化过程中，逐步显示各个组件的加载状态。
     * 使用勾号或叉号直观地表示成功或失败。
     */
    static void print_init_step(const char* msg, bool success = true) {
        std::cout << (success ? " ✓ " : " ✗ ") << msg << "\n" << std::flush;
    }

    /*
     * print_error - 打印错误信息
     *
     * 以红色高亮显示错误信息，便于用户快速识别问题。
     * 使用 ANSI 颜色代码：\033[31m 设置红色，\033[0m 重置颜色。
     */
    static void print_error(const char* msg) {
        std::cout << " ✗ \033[31m" << msg << "\033[0m\n" << std::flush;
    }

private:
    /* ----------------------------------------------------------------------
     * render_loop - 渲染循环主函数
     * ----------------------------------------------------------------------
     *
     * 在后台线程中持续运行，按照设定的刷新间隔周期性地更新界面。
     * 首先隐藏光标以避免闪烁，然后进入循环直到 running 标志被清除。
     */
    void render_loop() {
        /* Silent 模式不启动渲染 */
        if (output_mode_ == OutputMode::SILENT) {
            return;
        }

        /* 非 Silent 模式隐藏光标 */
        if (output_mode_ != OutputMode::MINIMAL) {
            std::cout << "\033[?25l" << std::flush;
        }

        while (running) {
            render_frame();
            if (refresh_interval_ms_ > 0) {
                std::this_thread::sleep_for(std::chrono::milliseconds(refresh_interval_ms_));
            }
        }
    }

    /* ----------------------------------------------------------------------
     * render_frame - 渲染单帧界面
     * ----------------------------------------------------------------------
     *
     * 绘制仪表盘的一帧内容。主要步骤：
     *   1. 计算运行时长和时间间隔
     *   2. 从内核 Map 读取统计数据
     *   3. 计算处理速率（pps/tps）
     *   4. 计算优化效率指标
     *   5. 格式化并输出各个显示区域
     *
     * 使用 ANSI 转义序列实现"原地刷新"：
     *   - \033[N;1H 将光标移动到第 N 行（跳过 banner 和初始化消息）
     *   - \033[J    清除从当前位置到屏幕末尾的内容
     */
    void render_frame() {
        /* 根据输出模式调用对应的渲染函数 */
        switch (output_mode_) {
            case OutputMode::SILENT:
                return;
            case OutputMode::MINIMAL:
                render_minimal();
                return;
            case OutputMode::STANDARD:
                render_standard();
                return;
            case OutputMode::DETAILED:
                render_detailed();
                return;
            case OutputMode::DEBUG:
                render_debug();
                return;
            case OutputMode::EXPERIMENT:
                render_experiment();
                return;
        }
    }

    /* Minimal 模式渲染：单行状态 */
    void render_minimal() {
        auto now = std::chrono::steady_clock::now();
        auto uptime = std::chrono::duration_cast<std::chrono::seconds>(now - start_time_).count();

        uint64_t packets = read_stat(0);
        uint64_t tcp_flows = read_stat(1);
        uint64_t udp_flows = read_stat(2);
        uint64_t train = train_count.load();
        uint64_t high_risk = high_risk_events.load();

        int hours = uptime / 3600;
        int mins = (uptime % 3600) / 60;
        int secs = uptime % 60;

        printf("\r[NetPredictor] %02d:%02d:%02d | FullPath: %s | ProtoHit: %lu | Train: %lu | Risk: %lu%%",
               hours, mins, secs,
               format_number(packets).c_str(),
               tcp_flows + udp_flows,
               train,
               high_risk * 100 / (train > 0 ? train : 1));
        fflush(stdout);
    }

    /* Standard 模式渲染：优化后的仪表盘 */
    void render_standard() {
        auto now = std::chrono::steady_clock::now();
        auto uptime = std::chrono::duration_cast<std::chrono::seconds>(now - start_time_).count();
        auto delta_time = std::chrono::duration_cast<std::chrono::milliseconds>(now - last_update_).count();

        /* 从内核统计 Map 读取各项计数器 */
        uint64_t packets = 0, tcp_flows = 0, udp_flows = 0;
        uint64_t predicted = 0, high_risk = 0, qos_applied = 0;
        uint64_t real_loss = 0, clones_sent = 0, clones_blocked = 0;
        uint64_t fast_skip = 0, small_skip = 0, full_path = 0;
        uint64_t gating_fast = 0, gating_slow = 0;
        uint64_t gating_fast_udp = 0, gating_slow_udp = 0;

        /*
         * 统计项索引与 core.bpf.c 中的 STAT_* 宏定义对应：
         *   0  - STAT_PACKETS      完整路径处理包数
         *   1  - STAT_TCP_FLOWS    完整路径中的 TCP 包计数
         *   2  - STAT_UDP_FLOWS    完整路径中的 UDP 包计数
         *   3  - STAT_PREDICTED    AI 推理次数
         *   4  - STAT_HIGH_RISK    高风险判定次数
         *   5  - STAT_QOS_APPLIED  QoS 提权次数
         *   6  - STAT_REAL_LOSS    真实丢包检测次数
         *   7  - STAT_CLONE_SENT   克隆包发送次数
         *   8  - STAT_CLONE_BLOCKED 克隆被拦截次数
         *   9  - STAT_FAST_PATH_SKIP 快速路径跳过次数
         *   10 - STAT_SMALL_PKT_SKIP 小包跳过次数
         *   11 - STAT_FULL_PATH_COUNT 完整路径处理次数
         *   20 - STAT_GATING_FAST_PATH 门控快速路径次数
         *   21 - STAT_GATING_SLOW_PATH 门控慢速路径次数
         */
        if (stats_map_fd_ >= 0) {
            read_stat(0, packets);
            read_stat(1, tcp_flows);
            read_stat(2, udp_flows);
            read_stat(3, predicted);
            read_stat(4, high_risk);
            read_stat(5, qos_applied);
            read_stat(6, real_loss);
            read_stat(7, clones_sent);
            read_stat(8, clones_blocked);
            read_stat(9, fast_skip);
            read_stat(10, small_skip);
            read_stat(11, full_path);
            read_stat(20, gating_fast);
            read_stat(21, gating_slow);
            read_stat(22, gating_fast_udp);
            read_stat(23, gating_slow_udp);
        }

        /*
         * 速率计算
         *
         * 通过比较当前计数值与上次采样时的计数值，除以时间间隔，
         * 得到每秒处理的数据包数（pps）和训练样本数（tps）。
         */
        uint64_t current_train = train_count.load();
        double pps = 0, tps = 0;
        if (delta_time > 0) {
            pps = (packets - last_packets_) * 1000.0 / delta_time;
            tps = (current_train - last_train_) * 1000.0 / delta_time;
        }
        last_packets_ = packets;
        last_train_ = current_train;
        last_update_ = now;

        /*
         * 优化效率计算
         *
         * fast_ratio：快速路径比例，反映有多少包跳过了完整处理流程
         * tcp_gating_ratio / udp_gating_ratio：门控效率，分别反映 TCP/UDP 的快速路径比例
         *
         * 这些指标越高，说明系统的 CPU 开销越低。
         */
        uint64_t total_path = fast_skip + small_skip + full_path;
        double fast_ratio = total_path > 0 ? (fast_skip + small_skip) * 100.0 / total_path : 0;

        /* 格式化运行时间为 HH:MM:SS 格式 */
        int hours = uptime / 3600;
        int mins = (uptime % 3600) / 60;
        int secs = uptime % 60;

        /*
         * 界面渲染
         *
         * 使用向量收集所有要显示的行，然后一次性输出。
         * 通过光标向上移动来实现"原地刷新"效果。
         */
        std::vector<std::string> lines;
        std::ostringstream oss;

        /* 状态区域边框 */
        lines.push_back("┌─────────────────────────────────────────────────────┐");

        /* 模式指示：预热模式显示进度条，运行模式显示运行时长 */
        if (warmup_mode.load()) {
            int prog = warmup_progress.load();
            oss.str(""); oss.clear();
            oss << "│ \033[33m>\033[0m WARMUP   Progress: ";
            std::string bar = "[";
            int filled = prog * 20 / 100;
            for (int i = 0; i < 20; i++) bar += (i < filled) ? "=" : "-";
            bar += "]";
            oss << bar << " " << std::setw(3) << prog << "%    │";
            lines.push_back(oss.str());
        } else {
            oss.str(""); oss.clear();
            oss << "│ \033[32mo\033[0m  RUNNING  Uptime: "
                << std::setfill('0') << std::setw(2) << hours << ":"
                << std::setw(2) << mins << ":" << std::setw(2) << secs << std::setfill(' ')
                << "                        │";
            lines.push_back(oss.str());
        }

        lines.push_back("├─────────────────────────────────────────────────────┤");

        /* 流量统计区域 */
        oss.str(""); oss.clear();
        oss << " Traffic   Full-Path: " << std::setw(8) << format_number(packets)
            << "  (" << std::setw(6) << std::fixed << std::setprecision(0) << pps << " pps)";
        lines.push_back(make_padded_line(oss.str()));

        oss.str(""); oss.clear();
        oss << "           Proto Hit TCP " << std::setw(5) << tcp_flows
            << "  UDP " << std::setw(5) << udp_flows;
        lines.push_back(make_padded_line(oss.str()));

        lines.push_back("├─────────────────────────────────────────────────────┤");

        /* AI 统计区域 */
        oss.str(""); oss.clear();
        oss << " AI        Train: " << std::setw(8) << format_number(current_train)
            << "  (" << std::setw(4) << std::fixed << std::setprecision(1) << tps << " tps)";
        lines.push_back(make_padded_line(oss.str()));

        oss.str(""); oss.clear();
        oss << "           Predict: " << std::setw(8) << format_number(predicted)
            << "  High-Risk: " << std::setw(8) << high_risk;
        lines.push_back(make_padded_line(oss.str()));

        lines.push_back("├─────────────────────────────────────────────────────┤");

        /* 优化效率区域 */
        double tcp_gating_ratio = (gating_fast + gating_slow) > 0 ?
            gating_fast * 100.0 / (gating_fast + gating_slow) : 0;
        double udp_gating_ratio = (gating_fast_udp + gating_slow_udp) > 0 ?
            gating_fast_udp * 100.0 / (gating_fast_udp + gating_slow_udp) : 0;

        oss.str(""); oss.clear();
        oss << " Optim     Fast-Path: " << std::setw(5) << std::fixed << std::setprecision(1)
            << fast_ratio << "%";
        lines.push_back(make_padded_line(oss.str()));

        oss.str(""); oss.clear();
        oss << "           Gating TCP: " << std::setw(5) << std::fixed << std::setprecision(1)
            << tcp_gating_ratio << "%  UDP: " << std::setw(5) << udp_gating_ratio << "%";
        lines.push_back(make_padded_line(oss.str()));

        /* 动作统计区域 */
        oss.str(""); oss.clear();
        oss << " Action    QoS: " << std::setw(6) << qos_applied
            << "  Clone: " << std::setw(6) << clones_sent
            << "  Block: " << std::setw(5) << clones_blocked;
        lines.push_back(make_padded_line(oss.str()));

        lines.push_back("├─────────────────────────────────────────────────────┤");

        /* 异常事件区域 */
        uint64_t loss = loss_events.load();
        uint64_t gmiss = gating_misses.load();
        uint64_t fuse = fuse_triggers.load();

        oss.str(""); oss.clear();
        oss << " Events    Loss: " << std::setw(5) << loss
            << "  Gating-Miss: " << std::setw(5) << gmiss
            << "  Fuse: " << std::setw(3) << fuse;
        lines.push_back(make_padded_line(oss.str()));

        /* 熔断状态警告 */
        if (fuse_active.load()) {
            lines.push_back("│           \033[31m!! FUSE ACTIVE - Cloning Disabled\033[0m       │");
        }

        lines.push_back("├─────────────────────────────────────────────────────┤");

        /* 侧信道探测状态区域 */
        int conf = probe_confidence.load();
        oss.str(""); oss.clear();
        oss << " Probe     Conf: " << std::setw(3) << conf << "%"
            << "  Congestion: " << std::setw(3) << probe_congestion.load() << "%";
        lines.push_back(make_padded_line(oss.str()));

        lines.push_back("├─────────────────────────────────────────────────────┤");

        /* 自适应门控状态区域 */
        int phase = adaptive_phase.load();
        const char* phase_str = (phase == 0) ? "SILENT" : (phase == 1) ? "OBSERVE" : "ADAPT ";
        int thresh = adaptive_threshold.load();
        double miss_rate = adaptive_miss_rate_pct.load() / 100.0;

        oss.str(""); oss.clear();
        oss << " Gating    " << phase_str
            << "  Thresh: " << std::setw(2) << thresh
            << "  Miss: " << std::setw(5) << std::fixed << std::setprecision(1) << miss_rate << "%";
        lines.push_back(make_padded_line(oss.str()));

        if (phase == 2) {
            double target_low = adaptive_target_low_pct.load() / 100.0;
            double target_high = adaptive_target_high_pct.load() / 100.0;
            oss.str(""); oss.clear();
            oss << "           Target: [" << std::setw(4) << std::fixed << std::setprecision(1)
                << target_low << "% - " << std::setw(4) << target_high << "%]";
            lines.push_back(make_padded_line(oss.str()));
        }

        lines.push_back("├─────────────────────────────────────────────────────┤");

        /* 混淆矩阵动态控制器状态区域 */
        int dead_zone = cm_dead_zone.load();
        int sample_boost = cm_sample_boost.load();
        int prec = cm_precision_pct.load();
        int rec = cm_recall_pct.load();

        oss.str(""); oss.clear();
        oss << " CM Ctrl   DeadZone: " << std::setw(2) << dead_zone
            << "  Boost: " << std::setw(3) << sample_boost << "%";
        lines.push_back(make_padded_line(oss.str()));

        oss.str(""); oss.clear();
        int mcc = cm_mcc_pct.load();
        oss << "           P:" << std::setw(3) << prec
            << "% R:" << std::setw(3) << rec
            << "% F1:" << std::setw(3) << cm_f1_pct.load()
            << "% MCC:" << std::setw(4) << mcc << "%";
        lines.push_back(make_padded_line(oss.str()));

        /* TC队列统计面板 */
        read_tc_stats();
        lines.push_back("├─────────────────────────────────────────────────────┤");
        lines.push_back("│ \033[36m[TC Queue]\033[0m                                         │");

        oss.str(""); oss.clear();
        oss << " Queue     Backlog: " << std::setw(5) << tc_stats_.backlog_packets
            << " pkts  Drops: " << std::setw(6) << tc_stats_.drops;
        lines.push_back(make_padded_line(oss.str()));

        if (tc_stats_.has_dscp_stats) {
            uint64_t total_pkts = tc_stats_.high_pkts + tc_stats_.low_pkts;
            double high_ratio = total_pkts > 0 ? tc_stats_.high_pkts * 100.0 / total_pkts : 0;

            oss.str(""); oss.clear();
            oss << " DSCP      High: " << std::setw(7) << format_number(tc_stats_.high_pkts)
                << "  Low: " << std::setw(7) << format_number(tc_stats_.low_pkts)
                << " (" << std::setw(4) << std::fixed << std::setprecision(1) << high_ratio << "%)";
            lines.push_back(make_padded_line(oss.str()));

            if (tc_stats_.high_drops > 0 || tc_stats_.low_drops > 0) {
                oss.str(""); oss.clear();
                oss << "           H-Drop: " << std::setw(5) << tc_stats_.high_drops
                    << "  L-Drop: " << std::setw(5) << tc_stats_.low_drops;
                lines.push_back(make_padded_line(oss.str()));
            }
        }

        /* 调试面板（仅 debug 模式显示）*/
        if (debug_stats) {
            lines.push_back("├─────────────────────────────────────────────────────┤");
            lines.push_back("│ \033[33m[DEBUG]\033[0m                                             │");

            /* 准确性统计（从内核 Map 读取）*/
            uint64_t tp = 0, fp = 0, tn = 0, fn = 0;
            if (stats_map_fd_ >= 0) {
                read_stat(STAT_DEBUG_TP, tp);
                read_stat(STAT_DEBUG_FP, fp);
                read_stat(STAT_DEBUG_TN, tn);
                read_stat(STAT_DEBUG_FN, fn);
            }

            float precision = (tp + fp > 0) ? tp * 100.0f / (tp + fp) : 0.0f;
            float recall = (tp + fn > 0) ? tp * 100.0f / (tp + fn) : 0.0f;
            float f1 = (precision + recall > 0) ? 2 * precision * recall / (precision + recall) : 0.0f;

            oss.str(""); oss.clear();
            oss << " Accuracy  Prec: " << std::setw(5) << std::fixed << std::setprecision(1) << precision
                << "%  Recall: " << std::setw(5) << recall << "%";
            lines.push_back(make_padded_line(oss.str()));

            oss.str(""); oss.clear();
            oss << "           F1: " << std::setw(5) << std::fixed << std::setprecision(1) << f1
                << "%  TP:" << std::setw(4) << tp << " FP:" << std::setw(4) << fp;
            lines.push_back(make_padded_line(oss.str()));

            oss.str(""); oss.clear();
            oss << "                 TN:" << std::setw(4) << tn << " FN:" << std::setw(4) << fn;
            lines.push_back(make_padded_line(oss.str()));

            lines.push_back("├─────────────────────────────────────────────────────┤");

            /* 最近样本信息（从用户态收集）*/
            float last_pred = debug_stats->last_prediction.load(std::memory_order_relaxed) / 100.0f;
            float last_tgt = debug_stats->last_target.load(std::memory_order_relaxed) / 100.0f;
            float last_grad = debug_stats->last_gradient.load(std::memory_order_relaxed) / 10000.0f;

            oss.str(""); oss.clear();
            oss << " Last      Pred: " << std::setw(5) << std::fixed << std::setprecision(1) << last_pred
                << "%  Target: " << std::setw(5) << last_tgt << "%";
            lines.push_back(make_padded_line(oss.str()));

            oss.str(""); oss.clear();
            oss << "           Grad: " << std::setw(8) << std::fixed << std::setprecision(4) << last_grad;
            lines.push_back(make_padded_line(oss.str()));

            /* 最近输入特征 */
            oss.str(""); oss.clear();
            oss << " Features  D0:" << std::setw(4) << debug_stats->last_input[0].load(std::memory_order_relaxed) / 100.0f
                << " D1:" << std::setw(4) << debug_stats->last_input[1].load(std::memory_order_relaxed) / 100.0f
                << " D2:" << std::setw(4) << debug_stats->last_input[2].load(std::memory_order_relaxed) / 100.0f;
            lines.push_back(make_padded_line(oss.str()));

            oss.str(""); oss.clear();
            oss << "           D3:" << std::setw(4) << debug_stats->last_input[3].load(std::memory_order_relaxed) / 100.0f
                << " D4:" << std::setw(4) << debug_stats->last_input[4].load(std::memory_order_relaxed) / 100.0f
                << " D5:" << std::setw(4) << debug_stats->last_input[5].load(std::memory_order_relaxed) / 100.0f;
            lines.push_back(make_padded_line(oss.str()));

            oss.str(""); oss.clear();
            oss << "           D6:" << std::setw(4) << debug_stats->last_input[6].load(std::memory_order_relaxed) / 100.0f;
            lines.push_back(make_padded_line(oss.str()));

            lines.push_back("├─────────────────────────────────────────────────────┤");

            /* 样本计数（从用户态收集）*/
            oss.str(""); oss.clear();
            oss << " Samples   TCP: " << std::setw(5) << debug_stats->active_tcp_flows.load(std::memory_order_relaxed)
                << "  UDP: " << std::setw(5) << debug_stats->active_udp_flows.load(std::memory_order_relaxed);
            lines.push_back(make_padded_line(oss.str()));
        }

        lines.push_back("└─────────────────────────────────────────────────────┘");
        lines.push_back("  Press Ctrl+C to stop");

        /* 计算本次渲染的行数 */
        int current_lines = lines.size();

        /*
         * 光标控制：
         * - 首次渲染：先移动到新行，清除屏幕剩余部分，然后输出面板
         * - 后续渲染：先向上移动到面板顶部，清除旧内容，再逐行覆盖
         */
        if (first_render_) {
            /* 首次渲染：移动到新行，清除从当前位置到屏幕末尾的内容 */
            std::cout << "\n\033[J";
        } else if (last_panel_lines_ > 0) {
            /* 后续渲染：向上移动到面板顶部 */
            std::cout << "\033[" << last_panel_lines_ << "A";
            /* 移动到行首 */
            std::cout << "\r";
            /* 清除从当前位置到屏幕末尾的内容（处理行数变化的情况）*/
            std::cout << "\033[J";
        }

        /* 逐行输出，每行后清除行尾残留字符 */
        for (const auto& line : lines) {
            std::cout << line << "\033[K\n";
        }
        std::cout << std::flush;

        /* 更新状态 */
        first_render_ = false;
        last_panel_lines_ = current_lines;
    }

    /* Detailed 模式渲染：Standard + 性能指标 */
    void render_detailed() {
        auto now = std::chrono::steady_clock::now();
        auto uptime = std::chrono::duration_cast<std::chrono::seconds>(now - start_time_).count();
        auto delta_time = std::chrono::duration_cast<std::chrono::milliseconds>(now - last_update_).count();

        uint64_t packets = 0, tcp_flows = 0, udp_flows = 0;
        uint64_t predicted = 0, high_risk = 0, qos_applied = 0;
        uint64_t real_loss = 0, clones_sent = 0, clones_blocked = 0;
        uint64_t fast_skip = 0, small_skip = 0, full_path = 0;
        uint64_t gating_fast = 0, gating_slow = 0;
        uint64_t gating_fast_udp = 0, gating_slow_udp = 0;

        if (stats_map_fd_ >= 0) {
            read_stat(0, packets);
            read_stat(1, tcp_flows);
            read_stat(2, udp_flows);
            read_stat(3, predicted);
            read_stat(4, high_risk);
            read_stat(5, qos_applied);
            read_stat(6, real_loss);
            read_stat(7, clones_sent);
            read_stat(8, clones_blocked);
            read_stat(9, fast_skip);
            read_stat(10, small_skip);
            read_stat(11, full_path);
            read_stat(20, gating_fast);
            read_stat(21, gating_slow);
            read_stat(22, gating_fast_udp);
            read_stat(23, gating_slow_udp);
        }

        uint64_t current_train = train_count.load();
        double pps = 0, tps = 0;
        if (delta_time > 0) {
            pps = (packets - last_packets_) * 1000.0 / delta_time;
            tps = (current_train - last_train_) * 1000.0 / delta_time;
        }
        last_packets_ = packets;
        last_train_ = current_train;
        last_update_ = now;

        uint64_t total_path = fast_skip + small_skip + full_path;
        double fast_ratio = total_path > 0 ? (fast_skip + small_skip) * 100.0 / total_path : 0;

        int hours = uptime / 3600;
        int mins = (uptime % 3600) / 60;
        int secs = uptime % 60;

        std::vector<std::string> lines;
        std::ostringstream oss;

        lines.push_back("┌─────────────────────────────────────────────────────┐");

        if (warmup_mode.load()) {
            int prog = warmup_progress.load();
            oss.str(""); oss.clear();
            oss << "│ \\033[33m>\\033[0m WARMUP   Progress: ";
            std::string bar = "[";
            int filled = prog * 20 / 100;
            for (int i = 0; i < 20; i++) bar += (i < filled) ? "=" : "-";
            bar += "]";
            oss << bar << " " << std::setw(3) << prog << "%    │";
            lines.push_back(oss.str());
        } else {
            oss.str(""); oss.clear();
            oss << "│ \\033[32mo\\033[0m  RUNNING  Uptime: "
                << std::setfill('0') << std::setw(2) << hours << ":"
                << std::setw(2) << mins << ":" << std::setw(2) << secs << std::setfill(' ')
                << "                        │";
            lines.push_back(oss.str());
        }

        lines.push_back("├─────────────────────────────────────────────────────┤");

        oss.str(""); oss.clear();
        oss << " Traffic   Full-Path: " << std::setw(8) << format_number(packets)
            << "  (" << std::setw(6) << std::fixed << std::setprecision(0) << pps << " pps)";
        lines.push_back(make_padded_line(oss.str()));

        oss.str(""); oss.clear();
        oss << "           Proto Hit TCP " << std::setw(5) << tcp_flows
            << "  UDP " << std::setw(5) << udp_flows;
        lines.push_back(make_padded_line(oss.str()));

        lines.push_back("├─────────────────────────────────────────────────────┤");

        oss.str(""); oss.clear();
        oss << " AI        Train: " << std::setw(8) << format_number(current_train)
            << "  (" << std::setw(4) << std::fixed << std::setprecision(1) << tps << " tps)";
        lines.push_back(make_padded_line(oss.str()));

        oss.str(""); oss.clear();
        oss << "           Predict: " << std::setw(8) << format_number(predicted)
            << "  High-Risk: " << std::setw(8) << high_risk;
        lines.push_back(make_padded_line(oss.str()));

        lines.push_back("├─────────────────────────────────────────────────────┤");

        double tcp_gating_ratio = (gating_fast + gating_slow) > 0 ?
            gating_fast * 100.0 / (gating_fast + gating_slow) : 0;
        double udp_gating_ratio = (gating_fast_udp + gating_slow_udp) > 0 ?
            gating_fast_udp * 100.0 / (gating_fast_udp + gating_slow_udp) : 0;

        oss.str(""); oss.clear();
        oss << " Optim     Fast-Path: " << std::setw(5) << std::fixed << std::setprecision(1)
            << fast_ratio << "%";
        lines.push_back(make_padded_line(oss.str()));

        oss.str(""); oss.clear();
        oss << "           Gating TCP: " << std::setw(5) << std::fixed << std::setprecision(1)
            << tcp_gating_ratio << "%  UDP: " << std::setw(5) << udp_gating_ratio << "%";
        lines.push_back(make_padded_line(oss.str()));

        oss.str(""); oss.clear();
        oss << " Action    QoS: " << std::setw(6) << qos_applied
            << "  Clone: " << std::setw(6) << clones_sent
            << "  Block: " << std::setw(5) << clones_blocked;
        lines.push_back(make_padded_line(oss.str()));

        lines.push_back("├─────────────────────────────────────────────────────┤");

        uint64_t loss = loss_events.load();
        uint64_t gmiss = gating_misses.load();
        uint64_t fuse = fuse_triggers.load();

        oss.str(""); oss.clear();
        oss << " Events    Loss: " << std::setw(5) << loss
            << "  Gating-Miss: " << std::setw(5) << gmiss
            << "  Fuse: " << std::setw(3) << fuse;
        lines.push_back(make_padded_line(oss.str()));

        if (fuse_active.load()) {
            lines.push_back("│           \\033[31m!! FUSE ACTIVE - Cloning Disabled\\033[0m       │");
        }

        lines.push_back("├─────────────────────────────────────────────────────┤");

        int conf = probe_confidence.load();
        oss.str(""); oss.clear();
        oss << " Probe     Conf: " << std::setw(3) << conf << "%"
            << "  Congestion: " << std::setw(3) << probe_congestion.load() << "%";
        lines.push_back(make_padded_line(oss.str()));

        lines.push_back("├─────────────────────────────────────────────────────┤");

        int phase = adaptive_phase.load();
        const char* phase_str = (phase == 0) ? "SILENT" : (phase == 1) ? "OBSERVE" : "ADAPT ";
        int thresh = adaptive_threshold.load();
        double miss_rate = adaptive_miss_rate_pct.load() / 100.0;

        oss.str(""); oss.clear();
        oss << " Gating    " << phase_str
            << "  Thresh: " << std::setw(2) << thresh
            << "  Miss: " << std::setw(5) << std::fixed << std::setprecision(1) << miss_rate << "%";
        lines.push_back(make_padded_line(oss.str()));

        if (phase == 2) {
            double target_low = adaptive_target_low_pct.load() / 100.0;
            double target_high = adaptive_target_high_pct.load() / 100.0;
            oss.str(""); oss.clear();
            oss << "           Target: [" << std::setw(4) << std::fixed << std::setprecision(1)
                << target_low << "% - " << std::setw(4) << target_high << "%]";
            lines.push_back(make_padded_line(oss.str()));
        }

        lines.push_back("├─────────────────────────────────────────────────────┤");

        int dead_zone = cm_dead_zone.load();
        int sample_boost = cm_sample_boost.load();
        int prec = cm_precision_pct.load();
        int rec = cm_recall_pct.load();

        oss.str(""); oss.clear();
        oss << " CM Ctrl   DeadZone: " << std::setw(2) << dead_zone
            << "  Boost: " << std::setw(3) << sample_boost << "%";
        lines.push_back(make_padded_line(oss.str()));

        oss.str(""); oss.clear();
        int mcc = cm_mcc_pct.load();
        oss << "           P:" << std::setw(3) << prec
            << "% R:" << std::setw(3) << rec
            << "% F1:" << std::setw(3) << cm_f1_pct.load()
            << "% MCC:" << std::setw(4) << mcc << "%";
        lines.push_back(make_padded_line(oss.str()));

        lines.push_back("├─────────────────────────────────────────────────────┤");

        /* TC队列统计面板 */
        read_tc_stats();
        lines.push_back("│ \033[36m[TC Queue]\033[0m                                         │");

        oss.str(""); oss.clear();
        oss << " Queue     Backlog: " << std::setw(5) << tc_stats_.backlog_packets
            << " pkts  Drops: " << std::setw(6) << tc_stats_.drops;
        lines.push_back(make_padded_line(oss.str()));

        if (tc_stats_.has_dscp_stats) {
            uint64_t total_pkts = tc_stats_.high_pkts + tc_stats_.low_pkts;
            double high_ratio = total_pkts > 0 ? tc_stats_.high_pkts * 100.0 / total_pkts : 0;

            oss.str(""); oss.clear();
            oss << " DSCP      High: " << std::setw(7) << format_number(tc_stats_.high_pkts)
                << "  Low: " << std::setw(7) << format_number(tc_stats_.low_pkts)
                << " (" << std::setw(4) << std::fixed << std::setprecision(1) << high_ratio << "%)";
            lines.push_back(make_padded_line(oss.str()));

            if (tc_stats_.high_drops > 0 || tc_stats_.low_drops > 0) {
                oss.str(""); oss.clear();
                oss << "           H-Drop: " << std::setw(5) << tc_stats_.high_drops
                    << "  L-Drop: " << std::setw(5) << tc_stats_.low_drops;
                lines.push_back(make_padded_line(oss.str()));
            }
        }

        lines.push_back("├─────────────────────────────────────────────────────┤");

        oss.str(""); oss.clear();
        oss << " Gating    TCP Fast: " << std::setw(6) << gating_fast
            << "  Slow: " << std::setw(5) << gating_slow
            << "  (" << std::setw(4) << std::fixed << std::setprecision(1) << tcp_gating_ratio << "%)";
        lines.push_back(make_padded_line(oss.str()));

        oss.str(""); oss.clear();
        oss << "           UDP Fast: " << std::setw(6) << gating_fast_udp
            << "  Slow: " << std::setw(5) << gating_slow_udp
            << "  (" << std::setw(4) << std::fixed << std::setprecision(1) << udp_gating_ratio << "%)";
        lines.push_back(make_padded_line(oss.str()));

        lines.push_back("└─────────────────────────────────────────────────────┘");
        lines.push_back("  Press Ctrl+C to stop");

        int current_lines = lines.size();

        if (first_render_) {
            std::cout << "\\n\\033[J";
        } else if (last_panel_lines_ > 0) {
            std::cout << "\\033[" << last_panel_lines_ << "A";
            std::cout << "\\r";
            std::cout << "\\033[J";
        }

        for (const auto& line : lines) {
            std::cout << line << "\\033[K\\n";
        }
        std::cout << std::flush;

        first_render_ = false;
        last_panel_lines_ = current_lines;
    }

    /* Debug 模式渲染：Detailed + 混淆矩阵 */
    void render_debug() {
        auto now = std::chrono::steady_clock::now();
        auto uptime = std::chrono::duration_cast<std::chrono::seconds>(now - start_time_).count();
        auto delta_time = std::chrono::duration_cast<std::chrono::milliseconds>(now - last_update_).count();

        uint64_t packets = 0, tcp_flows = 0, udp_flows = 0;
        uint64_t predicted = 0, high_risk = 0, qos_applied = 0;
        uint64_t real_loss = 0, clones_sent = 0, clones_blocked = 0;
        uint64_t fast_skip = 0, small_skip = 0, full_path = 0;
        uint64_t gating_fast = 0, gating_slow = 0;
        uint64_t gating_fast_udp = 0, gating_slow_udp = 0;

        if (stats_map_fd_ >= 0) {
            read_stat(0, packets);
            read_stat(1, tcp_flows);
            read_stat(2, udp_flows);
            read_stat(3, predicted);
            read_stat(4, high_risk);
            read_stat(5, qos_applied);
            read_stat(6, real_loss);
            read_stat(7, clones_sent);
            read_stat(8, clones_blocked);
            read_stat(9, fast_skip);
            read_stat(10, small_skip);
            read_stat(11, full_path);
            read_stat(20, gating_fast);
            read_stat(21, gating_slow);
            read_stat(22, gating_fast_udp);
            read_stat(23, gating_slow_udp);
        }

        uint64_t current_train = train_count.load();
        double pps = 0, tps = 0;
        if (delta_time > 0) {
            pps = (packets - last_packets_) * 1000.0 / delta_time;
            tps = (current_train - last_train_) * 1000.0 / delta_time;
        }
        last_packets_ = packets;
        last_train_ = current_train;
        last_update_ = now;

        uint64_t total_path = fast_skip + small_skip + full_path;
        double fast_ratio = total_path > 0 ? (fast_skip + small_skip) * 100.0 / total_path : 0;

        int hours = uptime / 3600;
        int mins = (uptime % 3600) / 60;
        int secs = uptime % 60;

        std::vector<std::string> lines;
        std::ostringstream oss;

        lines.push_back("┌─────────────────────────────────────────────────────┐");

        if (warmup_mode.load()) {
            int prog = warmup_progress.load();
            oss.str(""); oss.clear();
            oss << "│ \\033[33m>\\033[0m WARMUP   Progress: ";
            std::string bar = "[";
            int filled = prog * 20 / 100;
            for (int i = 0; i < 20; i++) bar += (i < filled) ? "=" : "-";
            bar += "]";
            oss << bar << " " << std::setw(3) << prog << "%    │";
            lines.push_back(oss.str());
        } else {
            oss.str(""); oss.clear();
            oss << "│ \\033[32mo\\033[0m  RUNNING  Uptime: "
                << std::setfill('0') << std::setw(2) << hours << ":"
                << std::setw(2) << mins << ":" << std::setw(2) << secs << std::setfill(' ')
                << "                        │";
            lines.push_back(oss.str());
        }

        lines.push_back("├─────────────────────────────────────────────────────┤");

        oss.str(""); oss.clear();
        oss << " Traffic   Full-Path: " << std::setw(8) << format_number(packets)
            << "  (" << std::setw(6) << std::fixed << std::setprecision(0) << pps << " pps)";
        lines.push_back(make_padded_line(oss.str()));

        oss.str(""); oss.clear();
        oss << "           Proto Hit TCP " << std::setw(5) << tcp_flows
            << "  UDP " << std::setw(5) << udp_flows;
        lines.push_back(make_padded_line(oss.str()));

        lines.push_back("├─────────────────────────────────────────────────────┤");

        oss.str(""); oss.clear();
        oss << " AI        Train: " << std::setw(8) << format_number(current_train)
            << "  (" << std::setw(4) << std::fixed << std::setprecision(1) << tps << " tps)";
        lines.push_back(make_padded_line(oss.str()));

        oss.str(""); oss.clear();
        oss << "           Predict: " << std::setw(8) << format_number(predicted)
            << "  High-Risk: " << std::setw(8) << high_risk;
        lines.push_back(make_padded_line(oss.str()));

        lines.push_back("├─────────────────────────────────────────────────────┤");

        double tcp_gating_ratio = (gating_fast + gating_slow) > 0 ?
            gating_fast * 100.0 / (gating_fast + gating_slow) : 0;
        double udp_gating_ratio = (gating_fast_udp + gating_slow_udp) > 0 ?
            gating_fast_udp * 100.0 / (gating_fast_udp + gating_slow_udp) : 0;

        oss.str(""); oss.clear();
        oss << " Optim     Fast-Path: " << std::setw(5) << std::fixed << std::setprecision(1)
            << fast_ratio << "%";
        lines.push_back(make_padded_line(oss.str()));

        oss.str(""); oss.clear();
        oss << "           Gating TCP: " << std::setw(5) << std::fixed << std::setprecision(1)
            << tcp_gating_ratio << "%  UDP: " << std::setw(5) << udp_gating_ratio << "%";
        lines.push_back(make_padded_line(oss.str()));

        oss.str(""); oss.clear();
        oss << " Action    QoS: " << std::setw(6) << qos_applied
            << "  Clone: " << std::setw(6) << clones_sent
            << "  Block: " << std::setw(5) << clones_blocked;
        lines.push_back(make_padded_line(oss.str()));

        lines.push_back("├─────────────────────────────────────────────────────┤");

        uint64_t loss = loss_events.load();
        uint64_t gmiss = gating_misses.load();
        uint64_t fuse = fuse_triggers.load();

        oss.str(""); oss.clear();
        oss << " Events    Loss: " << std::setw(5) << loss
            << "  Gating-Miss: " << std::setw(5) << gmiss
            << "  Fuse: " << std::setw(3) << fuse;
        lines.push_back(make_padded_line(oss.str()));

        if (fuse_active.load()) {
            lines.push_back("│           \\033[31m!! FUSE ACTIVE - Cloning Disabled\\033[0m       │");
        }

        lines.push_back("├─────────────────────────────────────────────────────┤");

        int conf = probe_confidence.load();
        oss.str(""); oss.clear();
        oss << " Probe     Conf: " << std::setw(3) << conf << "%"
            << "  Congestion: " << std::setw(3) << probe_congestion.load() << "%";
        lines.push_back(make_padded_line(oss.str()));

        lines.push_back("├─────────────────────────────────────────────────────┤");

        int phase = adaptive_phase.load();
        const char* phase_str = (phase == 0) ? "SILENT" : (phase == 1) ? "OBSERVE" : "ADAPT ";
        int thresh = adaptive_threshold.load();
        double miss_rate = adaptive_miss_rate_pct.load() / 100.0;

        oss.str(""); oss.clear();
        oss << " Gating    " << phase_str
            << "  Thresh: " << std::setw(2) << thresh
            << "  Miss: " << std::setw(5) << std::fixed << std::setprecision(1) << miss_rate << "%";
        lines.push_back(make_padded_line(oss.str()));

        if (phase == 2) {
            double target_low = adaptive_target_low_pct.load() / 100.0;
            double target_high = adaptive_target_high_pct.load() / 100.0;
            oss.str(""); oss.clear();
            oss << "           Target: [" << std::setw(4) << std::fixed << std::setprecision(1)
                << target_low << "% - " << std::setw(4) << target_high << "%]";
            lines.push_back(make_padded_line(oss.str()));
        }

        lines.push_back("├─────────────────────────────────────────────────────┤");

        int dead_zone = cm_dead_zone.load();
        int sample_boost = cm_sample_boost.load();
        int prec = cm_precision_pct.load();
        int rec = cm_recall_pct.load();

        oss.str(""); oss.clear();
        oss << " CM Ctrl   DeadZone: " << std::setw(2) << dead_zone
            << "  Boost: " << std::setw(3) << sample_boost << "%";
        lines.push_back(make_padded_line(oss.str()));

        oss.str(""); oss.clear();
        int mcc = cm_mcc_pct.load();
        oss << "           P:" << std::setw(3) << prec
            << "% R:" << std::setw(3) << rec
            << "% F1:" << std::setw(3) << cm_f1_pct.load()
            << "% MCC:" << std::setw(4) << mcc << "%";
        lines.push_back(make_padded_line(oss.str()));

        lines.push_back("├─────────────────────────────────────────────────────┤");

        /* TC队列统计面板 */
        read_tc_stats();
        lines.push_back("│ \033[36m[TC Queue]\033[0m                                         │");

        oss.str(""); oss.clear();
        oss << " Queue     Backlog: " << std::setw(5) << tc_stats_.backlog_packets
            << " pkts  Drops: " << std::setw(6) << tc_stats_.drops;
        lines.push_back(make_padded_line(oss.str()));

        if (tc_stats_.has_dscp_stats) {
            uint64_t total_pkts = tc_stats_.high_pkts + tc_stats_.low_pkts;
            double high_ratio = total_pkts > 0 ? tc_stats_.high_pkts * 100.0 / total_pkts : 0;

            oss.str(""); oss.clear();
            oss << " DSCP      High: " << std::setw(7) << format_number(tc_stats_.high_pkts)
                << "  Low: " << std::setw(7) << format_number(tc_stats_.low_pkts)
                << " (" << std::setw(4) << std::fixed << std::setprecision(1) << high_ratio << "%)";
            lines.push_back(make_padded_line(oss.str()));

            if (tc_stats_.high_drops > 0 || tc_stats_.low_drops > 0) {
                oss.str(""); oss.clear();
                oss << "           H-Drop: " << std::setw(5) << tc_stats_.high_drops
                    << "  L-Drop: " << std::setw(5) << tc_stats_.low_drops;
                lines.push_back(make_padded_line(oss.str()));
            }
        }

        lines.push_back("├─────────────────────────────────────────────────────┤");

        oss.str(""); oss.clear();
        oss << " Gating    TCP Fast: " << std::setw(6) << gating_fast
            << "  Slow: " << std::setw(5) << gating_slow
            << "  (" << std::setw(4) << std::fixed << std::setprecision(1) << tcp_gating_ratio << "%)";
        lines.push_back(make_padded_line(oss.str()));

        oss.str(""); oss.clear();
        oss << "           UDP Fast: " << std::setw(6) << gating_fast_udp
            << "  Slow: " << std::setw(5) << gating_slow_udp
            << "  (" << std::setw(4) << std::fixed << std::setprecision(1) << udp_gating_ratio << "%)";
        lines.push_back(make_padded_line(oss.str()));

        lines.push_back("├─────────────────────────────────────────────────────┤");

        uint64_t tp = 0, fp = 0, tn = 0, fn = 0;
        if (stats_map_fd_ >= 0) {
            read_stat(26, tp);
            read_stat(27, fp);
            read_stat(28, tn);
            read_stat(29, fn);
        }

        uint64_t total = tp + fp + tn + fn;
        double accuracy = total > 0 ? (tp + tn) * 100.0 / total : 0;
        double precision = (tp + fp) > 0 ? tp * 100.0 / (tp + fp) : 0;
        double recall = (tp + fn) > 0 ? tp * 100.0 / (tp + fn) : 0;
        double f1 = (precision + recall) > 0 ? 2 * precision * recall / (precision + recall) : 0;

        lines.push_back(make_padded_line(" Debug     Confusion Matrix"));

        oss.str(""); oss.clear();
        oss << "           TP: " << std::setw(4) << tp << "  FP: " << std::setw(4) << fp;
        lines.push_back(make_padded_line(oss.str()));

        oss.str(""); oss.clear();
        oss << "           TN: " << std::setw(4) << tn << "  FN: " << std::setw(4) << fn;
        lines.push_back(make_padded_line(oss.str()));

        oss.str(""); oss.clear();
        oss << " Metrics   Acc: " << std::setw(5) << std::fixed << std::setprecision(1) << accuracy << "%"
            << "  Prec: " << std::setw(5) << precision << "%";
        lines.push_back(make_padded_line(oss.str()));

        oss.str(""); oss.clear();
        oss << "           Recall: " << std::setw(5) << recall << "%"
            << "  F1: " << std::setw(5) << f1 << "%";
        lines.push_back(make_padded_line(oss.str()));

        lines.push_back("└─────────────────────────────────────────────────────┘");
        lines.push_back("  Press Ctrl+C to stop");

        int current_lines = lines.size();

        if (first_render_) {
            std::cout << "\\n\\033[J";
        } else if (last_panel_lines_ > 0) {
            std::cout << "\\033[" << last_panel_lines_ << "A";
            std::cout << "\\r";
            std::cout << "\\033[J";
        }

        for (const auto& line : lines) {
            std::cout << line << "\\033[K\\n";
        }
        std::cout << std::flush;

        first_render_ = false;
        last_panel_lines_ = current_lines;
    }

    /*
     * render_experiment - 实验模式渲染
     *
     * 聚焦核心网络性能指标，提供趋势可视化和基线对比
     */
    void render_experiment() {
        if (!experiment_data_) return;

        auto now = std::chrono::steady_clock::now();
        auto uptime = std::chrono::duration_cast<std::chrono::seconds>(now - start_time_).count();

        /* 从内核读取原始数据 */
        uint64_t rtt_sum = 0, rtt_count = 0;
        uint64_t tp_sum = 0, tp_count = 0;
        uint64_t packets = 0, loss = 0;

        if (stats_map_fd_ >= 0) {
            read_stat(30, rtt_sum);
            read_stat(31, rtt_count);
            read_stat(32, tp_sum);
            read_stat(33, tp_count);
            read_stat(STAT_PACKETS, packets);
            read_stat(STAT_REAL_LOSS, loss);
        }

        /* 计算当前指标 */
        float rtt_ms = rtt_count > 0 ? (rtt_sum / (float)rtt_count) / 1000.0f : 0;
        float tp_mbps = tp_count > 0 ? (tp_sum / (float)tp_count) / 1000.0f : 0;
        float loss_pct = packets > 0 ? (loss * 100.0f) / packets : 0;

        /* 更新历史数据 */
        experiment_data_->rtt_ms.push(rtt_ms);
        experiment_data_->throughput_mbps.push(tp_mbps);
        experiment_data_->loss_rate_pct.push(loss_pct);

        /* 格式化运行时间 */
        int hours = uptime / 3600;
        int mins = (uptime % 3600) / 60;
        int secs = uptime % 60;

        /* 阶段名称 */
        const char* phase_name = "UNKNOWN";
        switch (experiment_data_->phase) {
            case ExperimentData::BASELINE: phase_name = "BASELINE"; break;
            case ExperimentData::TREATMENT: phase_name = "TREATMENT"; break;
            case ExperimentData::RECOVERY: phase_name = "RECOVERY"; break;
        }

        std::vector<std::string> lines;
        std::ostringstream oss;

        /* 标题栏 */
        lines.push_back("┌─────────────────────────────────────────────────────┐");
        oss << "│ [EXPERIMENT] Phase: " << std::setw(10) << std::left << phase_name
            << " Uptime: " << std::setfill('0') << std::setw(2) << hours << ":"
            << std::setw(2) << mins << ":" << std::setw(2) << secs << std::setfill(' ') << " │";
        lines.push_back(oss.str());

        lines.push_back("├─────────────────────────────────────────────────────┤");
        lines.push_back("│ Network Metrics (Current / Avg / Peak)              │");

        /* RTT 行 */
        oss.str(""); oss.clear();
        oss << "│  RTT:       " << std::setw(5) << std::fixed << std::setprecision(1) << rtt_ms << "ms /"
            << std::setw(5) << experiment_data_->rtt_ms.avg() << "ms /"
            << std::setw(5) << experiment_data_->rtt_ms.peak << "ms  "
            << render_sparkline(experiment_data_->rtt_ms) << " │";
        lines.push_back(oss.str());

        /* 吞吐量行 */
        oss.str(""); oss.clear();
        oss << "│  Throughput:" << std::setw(4) << std::fixed << std::setprecision(0) << tp_mbps << "Mbps/"
            << std::setw(4) << experiment_data_->throughput_mbps.avg() << "Mbps/"
            << std::setw(4) << experiment_data_->throughput_mbps.peak << "Mbps "
            << render_sparkline(experiment_data_->throughput_mbps) << " │";
        lines.push_back(oss.str());

        /* 丢包率行 */
        oss.str(""); oss.clear();
        oss << "│  Loss Rate: " << std::setw(4) << std::fixed << std::setprecision(1) << loss_pct << "% /"
            << std::setw(4) << experiment_data_->loss_rate_pct.avg() << "% /"
            << std::setw(4) << experiment_data_->loss_rate_pct.peak << "%  "
            << render_sparkline(experiment_data_->loss_rate_pct) << " │";
        lines.push_back(oss.str());

        lines.push_back("├─────────────────────────────────────────────────────┤");

        /* AI 性能区域 */
        uint64_t predicted = 0, high_risk = 0;
        uint64_t qos = 0, clone = 0, block = 0;
        uint64_t gating_fast = 0, gating_slow = 0;

        if (stats_map_fd_ >= 0) {
            read_stat(STAT_PREDICTED, predicted);
            read_stat(STAT_HIGH_RISK, high_risk);
            read_stat(STAT_QOS_APPLIED, qos);
            read_stat(STAT_CLONE_SENT, clone);
            read_stat(STAT_CLONE_BLOCKED, block);
            read_stat(STAT_GATING_FAST_PATH, gating_fast);
            read_stat(STAT_GATING_SLOW_PATH, gating_slow);
            if (gating_fast == 0 && gating_slow == 0) {
                read_stat(STAT_GATING_FAST_PATH_LEGACY, gating_fast);
                read_stat(STAT_GATING_SLOW_PATH_LEGACY, gating_slow);
            }
        }

        float high_risk_pct = predicted > 0 ? (high_risk * 100.0f) / predicted : 0;
        float gating_pct = (gating_fast + gating_slow) > 0 ?
            (gating_fast * 100.0f) / (gating_fast + gating_slow) : 0;

        lines.push_back("│ AI Performance                                      │");
        oss.str(""); oss.clear();
        oss << "│  Predictions: " << std::setw(6) << format_number(predicted)
            << "  High-Risk: " << std::setw(5) << high_risk << " ("
            << std::setw(4) << std::fixed << std::setprecision(1) << high_risk_pct << "%)     │";
        lines.push_back(oss.str());

        oss.str(""); oss.clear();
        oss << "│  Actions:     QoS: " << std::setw(5) << qos
            << "  Clone: " << std::setw(4) << clone
            << "  Block: " << std::setw(3) << block << "       │";
        lines.push_back(oss.str());

        oss.str(""); oss.clear();
        oss << "│  Gating:      Fast: " << std::setw(5) << std::fixed << std::setprecision(1)
            << gating_pct << "%  Slow: " << std::setw(5) << (100 - gating_pct) << "%            │";
        lines.push_back(oss.str());

        /* 基线对比区域 */
        if (experiment_data_->phase != ExperimentData::BASELINE) {
            lines.push_back("├─────────────────────────────────────────────────────┤");
            lines.push_back("│ Experiment Stats (vs Baseline)                      │");

            float loss_change = experiment_data_->baseline.loss_rate_avg > 0 ?
                ((experiment_data_->baseline.loss_rate_avg - experiment_data_->loss_rate_pct.avg()) /
                 experiment_data_->baseline.loss_rate_avg) * 100.0f : 0;

            float rtt_change = experiment_data_->baseline.rtt_avg > 0 ?
                ((experiment_data_->baseline.rtt_avg - experiment_data_->rtt_ms.avg()) /
                 experiment_data_->baseline.rtt_avg) * 100.0f : 0;

            float tp_change = experiment_data_->baseline.throughput_avg > 0 ?
                ((experiment_data_->throughput_mbps.avg() - experiment_data_->baseline.throughput_avg) /
                 experiment_data_->baseline.throughput_avg) * 100.0f : 0;

            oss.str(""); oss.clear();
            oss << "│  Loss Reduction:  " << std::setw(6) << std::showpos << std::fixed << std::setprecision(1)
                << loss_change << "% " << (loss_change > 0 ? "↓" : "↑") << std::noshowpos << "                          │";
            lines.push_back(oss.str());

            oss.str(""); oss.clear();
            oss << "│  RTT Improvement: " << std::setw(6) << std::showpos << std::fixed << std::setprecision(1)
                << rtt_change << "% " << (rtt_change > 0 ? "↓" : "↑") << std::noshowpos << "                          │";
            lines.push_back(oss.str());

            oss.str(""); oss.clear();
            oss << "│  Throughput Gain: " << std::setw(6) << std::showpos << std::fixed << std::setprecision(1)
                << tp_change << "% " << (tp_change > 0 ? "↑" : "↓") << std::noshowpos << "                          │";
            lines.push_back(oss.str());
        }

        lines.push_back("└─────────────────────────────────────────────────────┘");
        lines.push_back("  [B]aseline [T]reatment [R]ecovery  Ctrl+C to stop");

        /* 渲染输出 */
        int current_lines = lines.size();

        if (first_render_) {
            std::cout << "\n\033[J";
        } else if (last_panel_lines_ > 0) {
            std::cout << "\033[" << last_panel_lines_ << "A\r\033[J";
        }

        for (const auto& line : lines) {
            std::cout << line << "\033[K\n";
        }
        std::cout << std::flush;

        first_render_ = false;
        last_panel_lines_ = current_lines;
    }

    /*
     * make_padded_line - 生成填充到固定宽度的行
     *
     * 自动计算需要填充的空格数，确保每行右边框对齐
     */
    std::string make_padded_line(const std::string& content) {
        /*
         * 仪表盘动态内容当前都是 ASCII 指标文本。
         * 这里在拼接边框前主动截断超宽内容，避免终端自动换行后破坏
         * 后续基于行数的光标回退逻辑。
         */
        std::string fitted = content;
        if (fitted.length() > PANEL_INNER_WIDTH) {
            if (PANEL_INNER_WIDTH > 3) {
                fitted = fitted.substr(0, PANEL_INNER_WIDTH - 3) + "...";
            } else {
                fitted = fitted.substr(0, PANEL_INNER_WIDTH);
            }
        }

        int content_len = fitted.length();
        int padding = PANEL_INNER_WIDTH - content_len;
        if (padding < 0) padding = 0;
        return "│" + fitted + std::string(padding, ' ') + "│";
    }

    /*
     * render_sparkline - 渲染 ASCII 趋势图
     *
     * 使用 Unicode 块字符绘制迷你趋势图
     */
    std::string render_sparkline(const MetricHistory& hist, int width = 12) {
        if (hist.count == 0) return std::string(width, ' ');

        float min_val = hist.values[0], max_val = hist.values[0];
        for (int i = 0; i < hist.count; i++) {
            min_val = std::min(min_val, hist.values[i]);
            max_val = std::max(max_val, hist.values[i]);
        }

        float range = max_val - min_val;
        if (range < 0.001f) {
            std::string result;
            for (int i = 0; i < width; i++) result += "▄";
            return result;
        }

        const char* blocks[] = {"▁", "▂", "▃", "▄", "▅", "▆", "▇", "█"};
        std::string result;
        int step = std::max(1, hist.count / width);

        for (int i = 0; i < width && i * step < hist.count; i++) {
            float val = hist.values[i * step];
            int level = (int)((val - min_val) / range * 7);
            level = std::max(0, std::min(level, 7));
            result += blocks[level];
        }

        return result;
    }

    /*
     * read_stat - 从内核统计 Map 读取单个计数器
     *
     * 读取指定索引的 per-CPU 统计值并在用户态求和。
     * 这是用户态与内核态之间数据交换的标准方式。
     */
    void read_stat(uint32_t key, uint64_t& value) {
        bpf_percpu_u64_lookup_sum(stats_map_fd_, &key, &value);
    }

    uint64_t read_stat(uint32_t key) {
        uint64_t value = 0;
        bpf_percpu_u64_lookup_sum(stats_map_fd_, &key, &value);
        return value;
    }

    /*
     * render_progress_bar - 渲染文本进度条
     *
     * 使用 Unicode 方块字符绘制进度条，直观显示预热进度。
     * █ 表示已完成部分，░ 表示未完成部分。
     *
     * 参数：
     *   percent - 进度百分比（0-100）
     *   width   - 进度条宽度（字符数）
     */
    void render_progress_bar(int percent, int width) {
        int filled = percent * width / 100;
        std::cout << "[";
        for (int i = 0; i < width; i++) {
            if (i < filled) std::cout << "█";
            else std::cout << "░";
        }
        std::cout << "]";
    }

    /*
     * read_tc_stats - 读取TC队列统计数据
     *
     * 执行tc命令读取队列统计，支持标准HTB模式和IFB模式
     */
    void read_tc_stats() {
        tc_stats_ = TCQueueStats();

        FILE* fp = popen("tc qdisc show dev ifb0 2>/dev/null | grep -q htb && echo 'ifb'", "r");
        if (fp) {
            char buf[16] = {0};
            if (fgets(buf, sizeof(buf), fp) && strstr(buf, "ifb")) {
                pclose(fp);
                read_tc_stats_ifb();
                return;
            }
            pclose(fp);
        }

        std::string cmd = "tc -s qdisc show dev " + ifname_ + " 2>/dev/null";
        fp = popen(cmd.c_str(), "r");
        if (!fp) return;

        char line[256];
        while (fgets(line, sizeof(line), fp)) {
            if (strstr(line, "backlog")) {
                sscanf(line, " backlog %lub %lup", &tc_stats_.backlog_bytes, &tc_stats_.backlog_packets);
            }
            if (strstr(line, "dropped")) {
                sscanf(line, " dropped %lu, overlimits %lu", &tc_stats_.drops, &tc_stats_.overlimits);
            }
        }
        pclose(fp);
    }

    /*
     * read_tc_stats_ifb - 读取IFB模式的TC统计
     */
    void read_tc_stats_ifb() {
        tc_stats_.has_dscp_stats = true;

        FILE* fp = popen("tc -s class show dev ifb0 classid 1:1 2>/dev/null", "r");
        if (fp) {
            char line[256];
            while (fgets(line, sizeof(line), fp)) {
                if (strstr(line, "Sent") && strstr(line, "bytes")) {
                    sscanf(line, " Sent %*u bytes %lu pkt", &tc_stats_.high_pkts);
                }
                if (strstr(line, "dropped")) {
                    sscanf(line, " dropped %lu", &tc_stats_.high_drops);
                }
            }
            pclose(fp);
        }

        fp = popen("tc -s class show dev ifb0 classid 1:2 2>/dev/null", "r");
        if (fp) {
            char line[256];
            while (fgets(line, sizeof(line), fp)) {
                if (strstr(line, "Sent") && strstr(line, "bytes")) {
                    sscanf(line, " Sent %*u bytes %lu pkt", &tc_stats_.low_pkts);
                }
                if (strstr(line, "dropped")) {
                    sscanf(line, " dropped %lu", &tc_stats_.low_drops);
                }
            }
            pclose(fp);
        }

        fp = popen("tc -s qdisc show dev ifb0 2>/dev/null", "r");
        if (fp) {
            char line[256];
            int current_qdisc = 0;
            while (fgets(line, sizeof(line), fp)) {
                if (strncmp(line, "qdisc ", 6) == 0) {
                    if (strstr(line, " 10:")) {
                        current_qdisc = 10;
                    } else if (strstr(line, " 20:")) {
                        current_qdisc = 20;
                    } else {
                        current_qdisc = 0;
                    }
                    continue;
                }

                if (current_qdisc != 0 && strstr(line, " backlog ")) {
                    uint64_t backlog_bytes = 0;
                    uint64_t backlog_packets = 0;
                    if (sscanf(line, " backlog %lub %lup", &backlog_bytes, &backlog_packets) == 2) {
                        tc_stats_.backlog_bytes += backlog_bytes;
                        tc_stats_.backlog_packets += backlog_packets;
                    }
                }

                if (current_qdisc != 0 && strstr(line, "dropped")) {
                    uint64_t qdisc_drops = 0;
                    if (sscanf(line, " Sent %*u bytes %*u pkt (dropped %lu,", &qdisc_drops) == 1) {
                        if (current_qdisc == 10 && qdisc_drops > tc_stats_.high_drops) {
                            tc_stats_.high_drops = qdisc_drops;
                        } else if (current_qdisc == 20 && qdisc_drops > tc_stats_.low_drops) {
                            tc_stats_.low_drops = qdisc_drops;
                        }
                    }
                }
            }
            pclose(fp);
        }

        tc_stats_.drops = tc_stats_.high_drops + tc_stats_.low_drops;
    }

    /*
     * format_number - 格式化大数字为人类可读形式
     *
     * 将大数字转换为带单位后缀的简短形式，便于在有限空间内显示。
     * 例如：1234567 → "1.2M"，1234 → "1.2K"
     *
     * 单位说明：
     *   K - 千（10^3）
     *   M - 百万（10^6）
     *   G - 十亿（10^9）
     */
    static std::string format_number(uint64_t n) {
        if (n >= 1000000000) {
            return std::to_string(n / 1000000000) + "." +
                   std::to_string((n % 1000000000) / 100000000) + "G";
        } else if (n >= 1000000) {
            return std::to_string(n / 1000000) + "." +
                   std::to_string((n % 1000000) / 100000) + "M";
        } else if (n >= 1000) {
            return std::to_string(n / 1000) + "." +
                   std::to_string((n % 1000) / 100) + "K";
        }
        return std::to_string(n);
    }
};

#endif /* DASHBOARD_H */

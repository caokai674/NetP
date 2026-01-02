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
#include <atomic>
#include <chrono>
#include <thread>
#include <string>
#include <cstring>
#include <bpf/bpf.h>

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

private:
    /* ----------------------------------------------------------------------
     * 私有成员变量
     * ---------------------------------------------------------------------- */
    std::string ifname_;                                  /* 监控的网卡名称 */
    std::chrono::steady_clock::time_point start_time_;    /* 程序启动时间戳 */
    int stats_map_fd_ = -1;                               /* 内核统计 Map 的文件描述符 */
    std::thread render_thread_;                           /* 后台渲染线程对象 */

    /*
     * 速率计算所需的历史数据
     *
     * 为了计算每秒处理速率（pps/tps），需要记录上一次采样时的计数值。
     * 速率 = (当前值 - 上次值) / 时间间隔
     */
    uint64_t last_packets_ = 0;                           /* 上次采样时的包计数 */
    uint64_t last_train_ = 0;                             /* 上次采样时的训练计数 */
    std::chrono::steady_clock::time_point last_update_;   /* 上次采样的时间戳 */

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
    }

    /*
     * start - 启动后台渲染线程
     *
     * 创建一个独立的线程来执行周期性的界面刷新。主线程可以继续处理
     * eBPF 事件，而渲染线程负责定时更新显示内容。
     */
    void start() {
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
        std::cout << "║     NetPredictor V-Max+ · Kernel AI Engine        ║\n";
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
        /* 隐藏光标，避免刷新时的视觉干扰 */
        std::cout << "\033[?25l" << std::flush;

        while (running) {
            render_frame();
            std::this_thread::sleep_for(std::chrono::milliseconds(REFRESH_INTERVAL_MS));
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
     *   - \033[8;1H 将光标移动到第 8 行（跳过 banner）
     *   - \033[J    清除从当前位置到屏幕末尾的内容
     */
    void render_frame() {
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
         *   0  - STAT_PACKETS      总包数
         *   1  - STAT_TCP_FLOWS    TCP 流计数
         *   2  - STAT_UDP_FLOWS    UDP 流计数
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
         * 使用 ANSI 转义序列将光标移动到固定位置，然后清除旧内容并绘制新内容。
         * 这样可以实现"原地刷新"效果，避免屏幕滚动。
         */
        std::cout << "\033[8;1H";  /* 移动光标到第 8 行第 1 列 */
        std::cout << "\033[J";     /* 清除从当前位置到屏幕末尾 */

        /* 状态区域边框 */
        std::cout << "┌─────────────────────────────────────────────────────┐\n";

        /* 模式指示：预热模式显示进度条，运行模式显示运行时长 */
        if (warmup_mode.load()) {
            int prog = warmup_progress.load();
            std::cout << "│ \033[33m▶ WARMUP\033[0m  Progress: ";
            render_progress_bar(prog, 20);
            std::cout << " " << std::setw(3) << prog << "%";
            std::cout << std::setw(10) << "" << "│\n";
        } else {
            std::cout << "│ \033[32m● RUNNING\033[0m  Uptime: "
                      << std::setfill('0') << std::setw(2) << hours << ":"
                      << std::setw(2) << mins << ":"
                      << std::setw(2) << secs << std::setfill(' ')
                      << std::setw(23) << "" << "│\n";
        }

        std::cout << "├─────────────────────────────────────────────────────┤\n";

        /* 流量统计区域 */
        std::cout << "│ \033[36mTraffic\033[0m   Packets: " << std::setw(10) << format_number(packets)
                  << "  (" << std::setw(6) << std::fixed << std::setprecision(0) << pps << " pps)  │\n";
        std::cout << "│           Flows:   TCP " << std::setw(5) << tcp_flows
                  << "  UDP " << std::setw(5) << udp_flows << std::setw(11) << "" << "│\n";

        std::cout << "├─────────────────────────────────────────────────────┤\n";

        /* AI 统计区域 */
        std::cout << "│ \033[35mAI\033[0m        Train: " << std::setw(8) << format_number(current_train)
                  << "  (" << std::setw(4) << std::fixed << std::setprecision(1) << tps << " tps)     │\n";
        std::cout << "│           Predict: " << std::setw(8) << format_number(predicted)
                  << "  High-Risk: " << std::setw(6) << high_risk << "    │\n";

        std::cout << "├─────────────────────────────────────────────────────┤\n";

        /* 优化效率区域（分开显示 TCP/UDP 门控效率）*/
        double tcp_gating_ratio = (gating_fast + gating_slow) > 0 ?
            gating_fast * 100.0 / (gating_fast + gating_slow) : 0;
        double udp_gating_ratio = (gating_fast_udp + gating_slow_udp) > 0 ?
            gating_fast_udp * 100.0 / (gating_fast_udp + gating_slow_udp) : 0;

        std::cout << "│ \033[34mOptim\033[0m     Fast-Path: " << std::setw(5) << std::fixed << std::setprecision(1)
                  << fast_ratio << "%                       │\n";
        std::cout << "│           Gating TCP: " << std::setw(5) << tcp_gating_ratio << "%"
                  << "  UDP: " << std::setw(5) << udp_gating_ratio << "%       │\n";

        /* 动作统计区域 */
        std::cout << "│ \033[33mAction\033[0m    QoS: " << std::setw(6) << qos_applied
                  << "  Clone: " << std::setw(6) << clones_sent
                  << "  Block: " << std::setw(4) << clones_blocked << " │\n";

        std::cout << "├─────────────────────────────────────────────────────┤\n";

        /* 异常事件区域（聚合显示关键异常指标） */
        uint64_t loss = loss_events.load();
        uint64_t gmiss = gating_misses.load();
        uint64_t fuse = fuse_triggers.load();

        std::cout << "│ \033[31mEvents\033[0m    Loss: " << std::setw(5) << loss
                  << "  Gating-Miss: " << std::setw(4) << gmiss
                  << "  Fuse: " << std::setw(2) << fuse << "  │\n";

        /* 熔断状态警告（仅在熔断激活时显示） */
        if (fuse_active.load()) {
            std::cout << "│           \033[31m⚠ FUSE ACTIVE - Cloning Disabled\033[0m        │\n";
        }

        /* 侧信道探测状态区域 */
        int conf = probe_confidence.load();
        std::cout << "├─────────────────────────────────────────────────────┤\n";
        std::cout << "│ \033[32mProbe\033[0m     Conf: " << std::setw(3) << conf << "%"
                  << "  Congestion: " << std::setw(3) << probe_congestion.load() << "%"
                  << std::setw(13) << "" << "│\n";

        /* 自适应门控状态区域 */
        int phase = adaptive_phase.load();
        const char* phase_str = (phase == 0) ? "SILENT" : (phase == 1) ? "OBSERVE" : "ADAPT";
        const char* phase_color = (phase == 0) ? "\033[33m" : (phase == 1) ? "\033[36m" : "\033[32m";
        int thresh = adaptive_threshold.load();
        double miss_rate = adaptive_miss_rate_pct.load() / 100.0;
        double target_low = adaptive_target_low_pct.load() / 100.0;
        double target_high = adaptive_target_high_pct.load() / 100.0;

        std::cout << "├─────────────────────────────────────────────────────┤\n";
        std::cout << "│ \033[35mGating\033[0m    " << phase_color << std::setw(7) << phase_str << "\033[0m"
                  << "  Thresh: " << std::setw(2) << thresh
                  << "  Miss: " << std::setw(4) << std::fixed << std::setprecision(1) << miss_rate << "%"
                  << "      │\n";
        if (phase == 2) {
            std::cout << "│           Target: [" << std::setw(4) << std::fixed << std::setprecision(1) << target_low
                      << "% - " << std::setw(4) << target_high << "%]"
                      << std::setw(16) << "" << "│\n";
        }

        std::cout << "└─────────────────────────────────────────────────────┘\n";
        std::cout << "  Press Ctrl+C to stop" << std::flush;
    }

    /*
     * read_stat - 从内核统计 Map 读取单个计数器
     *
     * 通过 bpf_map_lookup_elem 系统调用读取指定索引的统计值。
     * 这是用户态与内核态之间数据交换的标准方式。
     */
    void read_stat(uint32_t key, uint64_t& value) {
        bpf_map_lookup_elem(stats_map_fd_, &key, &value);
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

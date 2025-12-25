/*
 * Dashboard.h - NetPredictor 简洁仪表盘
 *
 * 功能: 类似 htop/bpftop 的周期性刷新界面
 * 特性:
 *   - ANSI 转义序列实现清屏刷新
 *   - 异常事件聚合统计
 *   - 紧凑的单屏显示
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

// ============================================================================
// Dashboard 类 - 仪表盘显示器
// ============================================================================

class Dashboard {
public:
    // 刷新间隔 (毫秒)
    static constexpr int REFRESH_INTERVAL_MS = 1000;

    // 统计计数器 (原子变量，线程安全)
    std::atomic<uint64_t> train_count{0};          // 训练样本数
    std::atomic<uint64_t> loss_events{0};          // 丢包事件数
    std::atomic<uint64_t> high_risk_events{0};     // 高风险预测数
    std::atomic<uint64_t> low_confidence_skips{0}; // 低置信度跳过数
    std::atomic<uint64_t> gating_misses{0};        // 门控误判数
    std::atomic<uint64_t> clone_blocked{0};        // 克隆被拦截数
    std::atomic<uint64_t> fuse_triggers{0};        // 熔断触发数

    // 状态标志
    std::atomic<bool> warmup_mode{true};
    std::atomic<int> warmup_progress{0};
    std::atomic<bool> fuse_active{false};
    std::atomic<bool> running{false};

    // 探测状态
    std::atomic<int> probe_confidence{0};
    std::atomic<int> probe_congestion{0};
    std::string probe_target;

private:
    std::string ifname_;
    std::chrono::steady_clock::time_point start_time_;
    int stats_map_fd_ = -1;
    std::thread render_thread_;

    // 上一次的统计值 (用于计算速率)
    uint64_t last_packets_ = 0;
    uint64_t last_train_ = 0;
    std::chrono::steady_clock::time_point last_update_;

public:
    Dashboard(const std::string& ifname, int stats_map_fd)
        : ifname_(ifname), stats_map_fd_(stats_map_fd) {
        start_time_ = std::chrono::steady_clock::now();
        last_update_ = start_time_;
    }

    ~Dashboard() {
        stop();
    }

    // 启动后台渲染线程
    void start() {
        running = true;
        render_thread_ = std::thread(&Dashboard::render_loop, this);
    }

    // 停止渲染
    void stop() {
        running = false;
        if (render_thread_.joinable()) {
            render_thread_.join();
        }
        // 恢复光标
        std::cout << "\033[?25h" << std::flush;
    }

    // 打印简洁的启动 banner
    static void print_banner(const std::string& ifname) {
        std::cout << "\033[2J\033[H";  // 清屏并移动光标到左上角
        std::cout << "╔═══════════════════════════════════════════════════╗\n";
        std::cout << "║     NetPredictor V-Max+ · Kernel AI Engine        ║\n";
        std::cout << "╠═══════════════════════════════════════════════════╣\n";
        std::cout << "║  Interface: " << std::left << std::setw(38) << ifname << "║\n";
        std::cout << "║  Mode: TCP White-box + UDP Probe-Assisted         ║\n";
        std::cout << "╚═══════════════════════════════════════════════════╝\n";
        std::cout << std::flush;
    }

    // 打印简洁的初始化状态
    static void print_init_step(const char* msg, bool success = true) {
        std::cout << (success ? " ✓ " : " ✗ ") << msg << "\n" << std::flush;
    }

    // 打印错误信息
    static void print_error(const char* msg) {
        std::cout << " ✗ \033[31m" << msg << "\033[0m\n" << std::flush;
    }

private:
    // 渲染循环
    void render_loop() {
        // 隐藏光标
        std::cout << "\033[?25l" << std::flush;

        while (running) {
            render_frame();
            std::this_thread::sleep_for(std::chrono::milliseconds(REFRESH_INTERVAL_MS));
        }
    }

    // 渲染一帧
    void render_frame() {
        auto now = std::chrono::steady_clock::now();
        auto uptime = std::chrono::duration_cast<std::chrono::seconds>(now - start_time_).count();
        auto delta_time = std::chrono::duration_cast<std::chrono::milliseconds>(now - last_update_).count();

        // 读取内核统计
        uint64_t packets = 0, tcp_flows = 0, udp_flows = 0;
        uint64_t predicted = 0, high_risk = 0, qos_applied = 0;
        uint64_t real_loss = 0, clones_sent = 0, clones_blocked = 0;
        uint64_t fast_skip = 0, small_skip = 0, full_path = 0;
        uint64_t gating_fast = 0, gating_slow = 0;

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
        }

        // 计算速率 (pps)
        uint64_t current_train = train_count.load();
        double pps = 0, tps = 0;
        if (delta_time > 0) {
            pps = (packets - last_packets_) * 1000.0 / delta_time;
            tps = (current_train - last_train_) * 1000.0 / delta_time;
        }
        last_packets_ = packets;
        last_train_ = current_train;
        last_update_ = now;

        // 计算效率
        uint64_t total_path = fast_skip + small_skip + full_path;
        double fast_ratio = total_path > 0 ? (fast_skip + small_skip) * 100.0 / total_path : 0;
        uint64_t gating_total = gating_fast + gating_slow;
        double gating_ratio = gating_total > 0 ? gating_fast * 100.0 / gating_total : 0;

        // 格式化运行时间
        int hours = uptime / 3600;
        int mins = (uptime % 3600) / 60;
        int secs = uptime % 60;

        // 开始渲染 - 移动到固定位置
        std::cout << "\033[8;1H";  // 移动到第8行
        std::cout << "\033[J";     // 清除从此行开始的所有内容

        // 状态行
        std::cout << "┌─────────────────────────────────────────────────────┐\n";

        // 模式指示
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

        // 流量统计
        std::cout << "│ \033[36mTraffic\033[0m   Packets: " << std::setw(10) << format_number(packets)
                  << "  (" << std::setw(6) << std::fixed << std::setprecision(0) << pps << " pps)  │\n";
        std::cout << "│           Flows:   TCP " << std::setw(5) << tcp_flows
                  << "  UDP " << std::setw(5) << udp_flows << std::setw(11) << "" << "│\n";

        std::cout << "├─────────────────────────────────────────────────────┤\n";

        // AI 统计
        std::cout << "│ \033[35mAI\033[0m        Train: " << std::setw(8) << format_number(current_train)
                  << "  (" << std::setw(4) << std::fixed << std::setprecision(1) << tps << " tps)     │\n";
        std::cout << "│           Predict: " << std::setw(8) << format_number(predicted)
                  << "  High-Risk: " << std::setw(6) << high_risk << "    │\n";

        std::cout << "├─────────────────────────────────────────────────────┤\n";

        // 优化效率
        std::cout << "│ \033[34mOptim\033[0m     Fast-Path: " << std::setw(5) << std::fixed << std::setprecision(1)
                  << fast_ratio << "%";
        std::cout << "    Gating: " << std::setw(5) << gating_ratio << "%       │\n";

        // 动作统计
        std::cout << "│ \033[33mAction\033[0m    QoS: " << std::setw(6) << qos_applied
                  << "  Clone: " << std::setw(6) << clones_sent
                  << "  Block: " << std::setw(4) << clones_blocked << " │\n";

        std::cout << "├─────────────────────────────────────────────────────┤\n";

        // 异常事件 (聚合显示)
        uint64_t loss = loss_events.load();
        uint64_t gmiss = gating_misses.load();
        uint64_t fuse = fuse_triggers.load();

        std::cout << "│ \033[31mEvents\033[0m    Loss: " << std::setw(5) << loss
                  << "  Gating-Miss: " << std::setw(4) << gmiss
                  << "  Fuse: " << std::setw(2) << fuse << "  │\n";

        // 熔断状态
        if (fuse_active.load()) {
            std::cout << "│           \033[31m⚠ FUSE ACTIVE - Cloning Disabled\033[0m        │\n";
        }

        // 探测状态 (如果有)
        int conf = probe_confidence.load();
        if (conf > 0) {
            std::cout << "├─────────────────────────────────────────────────────┤\n";
            std::cout << "│ \033[32mProbe\033[0m     Conf: " << std::setw(3) << conf << "%"
                      << "  Congestion: " << std::setw(3) << probe_congestion.load() << "%"
                      << std::setw(13) << "" << "│\n";
        }

        std::cout << "└─────────────────────────────────────────────────────┘\n";
        std::cout << "  Press Ctrl+C to stop" << std::flush;
    }

    // 读取统计值
    void read_stat(uint32_t key, uint64_t& value) {
        bpf_map_lookup_elem(stats_map_fd_, &key, &value);
    }

    // 渲染进度条
    void render_progress_bar(int percent, int width) {
        int filled = percent * width / 100;
        std::cout << "[";
        for (int i = 0; i < width; i++) {
            if (i < filled) std::cout << "█";
            else std::cout << "░";
        }
        std::cout << "]";
    }

    // 格式化大数字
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

#endif // DASHBOARD_H

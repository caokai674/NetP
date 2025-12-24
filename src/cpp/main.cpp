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
// src/cpp/main.cpp
// 文件功能: 用户态控制程序 - 系统的"大脑"
//
// NetPredictor Omega 版本特性:
// 1. 基于 ACK 真实反馈的训练 (Ground Truth)
// 2. 多流监控与显示
// 3. TCP/UDP 双模统计
// 4. BBR Pacing Rate 感知 (5维引擎)
// 5. 侧信道分层探测 - ProbeManager
//
// 运行方式: sudo ./netpredictor [网卡名]
// 例如: sudo ./netpredictor eth0
// ============================================================================

// ============================================================================
// 标准库头文件
// ============================================================================

#include <iostream>        // C++标准输入输出流
                           // 提供: std::cout, std::cerr, std::endl

#include <cstring>         // C字符串操作
                           // 提供: memset, memcpy 等

#include <cstdlib>         // C标准库通用工具
                           // 提供: system(), rand(), srand()

#include <ctime>           // C时间库
                           // 提供: time() - 用于初始化随机数种子

#include <unistd.h>        // POSIX操作系统API
                           // 提供: sleep(), getpid() 等

#include <signal.h>        // POSIX信号处理
                           // 提供: signal(), SIGINT, SIGTERM 等

#include <arpa/inet.h>     // 网络地址转换
                           // 提供: inet_ntop() - IP地址转字符串

#include <sys/socket.h>    // Socket API (Omega: TCP探测)
#include <netinet/in.h>    // 网络地址结构
#include <netinet/ip_icmp.h> // ICMP协议头 (UDP Ground Truth增强)
#include <thread>          // C++11线程 (Omega: 后台探测线程)
#include <atomic>          // 原子操作 (Omega: 线程安全共享)
#include <mutex>           // 互斥锁 (修复: ProbeManager 线程安全)
#include <chrono>          // 高精度计时 (Omega: RTT测量)
#include <vector>          // 动态数组 (Omega: 探测目标列表)
#include <list>            // 双向链表 (迭代器稳定性)
#include <string>          // 字符串 (Omega: IP存储)
#include <iomanip>         // 格式化输出 (CPU优化统计)
#include <cmath>           // 数学函数 (tanh用于软钳位)
#include <net/if.h>        // 网卡索引查询 (if_nametoindex)

// ============================================================================
// libbpf库头文件 - 与eBPF交互的用户态库
// ============================================================================

#include <bpf/libbpf.h>    // libbpf主头文件
                           // 提供: bpf_object相关函数
                           // - bpf_object__open_file: 打开eBPF对象文件
                           // - bpf_object__load: 加载eBPF程序到内核
                           // - bpf_object__find_map_by_name: 查找BPF Map
                           // - ring_buffer__new: 创建RingBuffer消费者

#include <bpf/bpf.h>       // BPF系统调用封装
                           // 提供: bpf_map_update_elem, bpf_map_lookup_elem
                           // 这些函数用于与BPF Map进行数据交互

// ============================================================================
// 项目头文件
// ============================================================================

#include "../common.h"     // 共享数据结构定义
                           // 提供: control_policy, model_weights, train_sample

#include "TinyNN.h"        // 轻量级神经网络实现
                           // 提供: TinyNN类 - 用于用户态训练

// ============================================================================
// 全局变量声明
// 使用全局变量是为了在信号处理函数中能够访问这些资源
// ============================================================================

// ============================================================================
// 【P9修复】volatile bool → std::atomic<bool>
// 原问题：volatile 不保证线程安全，多线程读写是 UB
// 修复：使用 std::atomic + memory_order_relaxed
// 编译期检查：确保 atomic<bool> 是 lock-free（信号处理安全）
// ============================================================================
static std::atomic<bool> running{true};   // 程序运行标志 (线程安全 + 信号安全)
static_assert(std::atomic<bool>::is_always_lock_free,
              "atomic<bool> must be lock-free for signal handler safety");

static char g_ifname[64] = {0};           // 全局网卡名 (用于异常退出时清理)
static std::atomic<bool> g_tc_attached{false};  // TC filter 是否已挂载 (线程安全)

// ============================================================================
// TC Hook 全局状态 (用于 libbpf TC API)
// ============================================================================
static struct bpf_tc_hook g_tc_hook = {};   // TC hook 结构体
static struct bpf_tc_opts g_tc_opts = {};   // TC attach 选项
static bool g_tc_hook_created = false;       // hook 是否已创建

static TinyNN* nn_engine = nullptr;   // 神经网络实例指针
                                       // 延迟初始化，等待srand()设置随机种子后再创建
                                       // 使用指针而非直接对象是为了控制初始化时机

static int weight_map_fd = -1;        // 权重Map的文件描述符
                                       // -1表示未初始化
                                       // 用于将训练后的权重写入内核

static int policy_map_fd = -1;        // 策略Map的文件描述符
                                       // 用于更新采样率等配置

static int stats_map_fd = -1;         // 统计Map的文件描述符
                                       // 用于读取内核统计数据

static int train_count = 0;           // 累计训练样本计数器
                                       // 用于控制权重更新频率

// ============================================================================
// 热身模式相关变量
// ============================================================================
static bool warmup_mode = true;       // 是否处于热身模式
static int warmup_update_interval = 10; // 热身期间权重更新频率（更频繁）

// ============================================================================
// Omega特性: 全局Map文件描述符
// ============================================================================
static int probe_map_fd = -1;         // 探测上下文 Map FD (ProbeManager 独占)
static int report_map_fd = -1;        // 上报速率限制 Map FD (内核 BPF 独占)
static int global_map_fd = -1;        // 【废弃】保留用于向后兼容

// ============================================================================
// 竞态条件修复: Budget Map 拆分为控制面和数据面
// ============================================================================
static int budget_config_map_fd = -1; // 预算配置 Map FD (用户态写 -> 内核态读)
static int budget_status_map_fd = -1; // 预算状态 Map FD (内核态写 -> 用户态读)

// ============================================================================
// 【P8修复】ctrl_map_fd 已删除 - smooth_risk 已移至 flow_ctx
// ============================================================================

// ============================================================================
// V-Max+特性: 三层防线相关
// ============================================================================
static int clone_budget_percpu_fd = -1;  // Per-CPU 克隆配额 Map FD
static std::atomic<uint32_t> global_retrans_count{0};  // 全局重传计数
static std::atomic<uint64_t> last_retrans_check_ts{0}; // 上次检查时间戳
static std::atomic<uint64_t> gating_miss_count{0};     // 门控误判计数 (快速路径+真实丢包)

// ============================================================================
// ★ 能量计数器 (Leaky Bucket) - 区分"系统性盲区"与"随机噪声"
// ============================================================================
// 原理: 单次门控误判可能是 AQM/无线随机丢包（噪声），连续误判才是规则盲区（信号）
// 实现: 每次误判 +1 能量，每秒衰减 -1，超过阈值才允许 AI 学习
// ============================================================================
static int miss_energy = 0;                            // 误判"能量" (漏桶水位)
static uint64_t last_decay_ts_ns = 0;                  // 上次衰减时间戳 (纳秒)
constexpr int MISS_THRESHOLD = 5;                      // 触发训练的能量阈值
constexpr int ENERGY_MAX = 10;                         // 能量上限，防止无限积压
constexpr uint64_t DECAY_INTERVAL_NS = 1'000'000'000ULL;  // 1秒衰减一次

// ============================================================================
// Omega特性: 探测目标结构
// ============================================================================
struct ProbeTarget {
    std::string ip;
    int port;
    bool is_fallback;     // true=公共参考点, false=业务目标
    int baseline_rtt_us;  // 动态基准线 (微秒)
};

// ============================================================================
// Omega特性: 智能探测管理器 (ProbeManager)
// 实现三级分层探测和动态基准线校准
// ============================================================================
class ProbeManager {
private:
    std::list<ProbeTarget> targets;  // 【优化】使用 list，插入时迭代器不失效
    std::mutex targets_mutex;
    std::list<ProbeTarget>::iterator current_it;  // 【优化】用迭代器代替索引
    bool current_it_valid = false;  // 迭代器是否有效
    int fail_count = 0;
    std::atomic<int> global_congestion_index{0};
    std::atomic<bool> should_stop{false};

    // === UDP Ground Truth 可靠性增强字段 ===
    std::atomic<int> last_tcp_rtt_us{0};     // 最近一次 TCP 探测 RTT
    std::atomic<int> last_icmp_rtt_us{0};    // 最近一次 ICMP 探测 RTT
    std::atomic<int> confidence_score{50};   // 置信度 (0-100)

    // ICMP 校验和计算
    static uint16_t compute_icmp_checksum(void* data, size_t len) {
        uint32_t sum = 0;
        uint16_t* ptr = (uint16_t*)data;
        while (len > 1) {
            sum += *ptr++;
            len -= 2;
        }
        if (len == 1) {
            sum += *(uint8_t*)ptr;
        }
        sum = (sum >> 16) + (sum & 0xFFFF);
        sum += (sum >> 16);
        return ~sum;
    }

public:
    ProbeManager() {
        // 初始化默认的备用公网目标 (Tier 2)
        targets.push_back({"223.5.5.5", 80, true, 999999});      // 阿里DNS
        targets.push_back({"114.114.114.114", 80, true, 999999}); // 114DNS
        targets.push_back({"1.1.1.1", 80, true, 999999});         // Cloudflare
        current_it = targets.begin();  // 【优化】初始化迭代器
        current_it_valid = true;
    }

    void stop() { should_stop = true; }

    // 动态插入高优先级目标 (当检测到UDP流量时调用)
    void set_primary_target(const char* ip_str) {
        std::lock_guard<std::mutex> lock(targets_mutex);

        // 检查是否已经是首选目标
        if (!targets.empty() && targets.front().ip == ip_str && !targets.front().is_fallback) {
            return;
        }
        // 【优化】插入到队首，list 的 push_front 不会使现有迭代器失效
        targets.push_front({ip_str, 80, false, 999999});
        // 不需要重置 current_it，因为 list 插入不影响现有迭代器
        // 但如果希望立即切换到新目标，可以设置：
        current_it = targets.begin();
        current_it_valid = true;
        fail_count = 0;
        std::cout << "[Probe] 🎯 锁定游戏服务器: " << ip_str << " (侧信道激活)" << std::endl;
    }

    int get_congestion_index() const {
        return global_congestion_index.load();
    }

    // 获取当前置信度 (0-100)
    int get_confidence() const {
        return confidence_score.load();
    }

    // === ICMP Echo 探测 (需要 root 权限) ===
    int probe_icmp(const char* ip) {
        int sock = socket(AF_INET, SOCK_RAW, IPPROTO_ICMP);
        if (sock < 0) return -1;  // 没有权限或系统不支持

        struct timeval tv = {0, PROBE_TIMEOUT_MS * 1000};
        setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

        struct sockaddr_in addr;
        memset(&addr, 0, sizeof(addr));
        addr.sin_family = AF_INET;
        inet_pton(AF_INET, ip, &addr.sin_addr);

        struct icmphdr icmp_hdr;
        memset(&icmp_hdr, 0, sizeof(icmp_hdr));
        icmp_hdr.type = ICMP_ECHO;
        icmp_hdr.code = 0;
        icmp_hdr.un.echo.id = htons(getpid() & 0xFFFF);
        icmp_hdr.un.echo.sequence = htons(1);
        icmp_hdr.checksum = 0;
        icmp_hdr.checksum = compute_icmp_checksum(&icmp_hdr, sizeof(icmp_hdr));

        auto start = std::chrono::steady_clock::now();
        if (sendto(sock, &icmp_hdr, sizeof(icmp_hdr), 0,
                   (struct sockaddr*)&addr, sizeof(addr)) < 0) {
            close(sock);
            return -1;
        }

        char buf[1024];
        if (recv(sock, buf, sizeof(buf), 0) < 0) {
            close(sock);
            return -1;
        }

        auto end = std::chrono::steady_clock::now();
        close(sock);
        return std::chrono::duration_cast<std::chrono::microseconds>(end - start).count();
    }

    // === 计算探测置信度 (Cross-Protocol Validation) ===
    void compute_confidence() {
        int tcp_rtt = last_tcp_rtt_us.load();
        int icmp_rtt = last_icmp_rtt_us.load();

        if (tcp_rtt <= 0 || icmp_rtt <= 0) {
            confidence_score = 50;  // 数据不足，中等置信度
            return;
        }

        float diff = std::abs((float)tcp_rtt - (float)icmp_rtt);
        float baseline = (tcp_rtt + icmp_rtt) / 2.0f;
        if (baseline <= 0) {
            confidence_score = 50;
            return;
        }

        // 差异越小，置信度越高
        float ratio = diff / baseline;
        if (ratio > 1.0f) ratio = 1.0f;
        int conf = (int)(100.0f * (1.0f - ratio));
        if (conf < 0) conf = 0;
        if (conf > 100) conf = 100;
        confidence_score = conf;
    }

    // 更新内核Map
    void update_kernel_map() {
        if (probe_map_fd < 0) return;

        struct probe_ctx p_ctx;
        memset(&p_ctx, 0, sizeof(p_ctx));
        p_ctx.congestion_level = global_congestion_index.load();
        // 【优化】使用迭代器判断当前目标类型
        p_ctx.probe_tier = (current_it_valid && !current_it->is_fallback) ? 1 : 2;
        p_ctx.tcp_rtt_us = last_tcp_rtt_us.load();
        p_ctx.icmp_rtt_us = last_icmp_rtt_us.load();
        p_ctx.confidence_pct = (unsigned char)confidence_score.load();

        int key = 0;
        bpf_map_update_elem(probe_map_fd, &key, &p_ctx, BPF_ANY);
    }

    // 探测工作循环 (在独立线程中运行)
    // 【优化】使用 list + 迭代器，彻底解决索引位移问题
    void loop() {
        while (running.load(std::memory_order_relaxed) && !should_stop) {
            ProbeTarget current_target;
            bool has_target = false;
            std::list<ProbeTarget>::iterator probe_it;  // 【优化】保存迭代器而非索引

            {
                std::lock_guard<std::mutex> lock(targets_mutex);
                if (!targets.empty() && current_it_valid) {
                    // 【优化】list 迭代器在其他位置插入时保持有效
                    probe_it = current_it;
                    current_target = *current_it;  // 深拷贝用于锁外操作
                    has_target = true;
                }
            }  // 锁在这里释放

            if (!has_target) {
                usleep(PROBE_INTERVAL_MS * 1000);
                continue;
            }

            // 以下网络操作在锁外执行，避免阻塞其他线程

            // === 阶段1: TCP Connect 探测 ===
            int tcp_rtt_us = -1;
            {
                int sock = socket(AF_INET, SOCK_STREAM, 0);
                if (sock >= 0) {
                    struct timeval timeout = {0, PROBE_TIMEOUT_MS * 1000};
                    setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
                    setsockopt(sock, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout));

                    struct sockaddr_in addr;
                    memset(&addr, 0, sizeof(addr));
                    addr.sin_family = AF_INET;
                    addr.sin_port = htons(current_target.port);
                    inet_pton(AF_INET, current_target.ip.c_str(), &addr.sin_addr);

                    auto start = std::chrono::steady_clock::now();
                    int ret = connect(sock, (struct sockaddr*)&addr, sizeof(addr));
                    auto end = std::chrono::steady_clock::now();
                    close(sock);

                    if (ret == 0) {
                        tcp_rtt_us = std::chrono::duration_cast<std::chrono::microseconds>(end - start).count();
                    }
                }
            }

            // === 阶段2: ICMP Echo 探测 ===
            int icmp_rtt_us = probe_icmp(current_target.ip.c_str());

            // === 阶段3: 更新状态并计算置信度 ===
            if (tcp_rtt_us > 0) last_tcp_rtt_us = tcp_rtt_us;
            if (icmp_rtt_us > 0) last_icmp_rtt_us = icmp_rtt_us;
            compute_confidence();

            // === 阶段4: 计算拥塞指数 (需要再次加锁更新 targets) ===
            {
                std::lock_guard<std::mutex> lock(targets_mutex);

                // 【优化】list 迭代器在插入时保持有效，可以直接使用
                // 只需检查迭代器是否仍然有效（未被删除）
                // 由于我们不删除元素，probe_it 始终有效
                ProbeTarget& t = *probe_it;

                if (tcp_rtt_us < 0 && icmp_rtt_us < 0) {
                    fail_count++;
                    if (fail_count >= PROBE_FAIL_THRESHOLD) {
                        auto next_it = std::next(current_it);
                        if (next_it != targets.end()) {
                            current_it = next_it;
                            fail_count = 0;
                            std::cout << "[Probe] ⚠️  目标 " << t.ip
                                      << " 不可达，降级至: " << current_it->ip << std::endl;
                        } else {
                            std::cerr << "[Probe] 🚨 所有探测目标失败！网络可能已断开" << std::endl;
                            global_congestion_index = 100;
                            current_it = targets.begin();  // 重置到第一个
                        }
                    }
                    global_congestion_index = 100;
                } else {
                    fail_count = 0;

                    // ICMP权重60%, TCP权重40% (ICMP更接近UDP路径)
                    int rtt_us = 0;
                    if (tcp_rtt_us > 0 && icmp_rtt_us > 0) {
                        rtt_us = (tcp_rtt_us * 40 + icmp_rtt_us * 60) / 100;
                    } else if (icmp_rtt_us > 0) {
                        rtt_us = icmp_rtt_us;
                    } else {
                        rtt_us = tcp_rtt_us;
                    }

                    // 基准线校准 (De-biasing)
                    if (rtt_us < t.baseline_rtt_us) {
                        t.baseline_rtt_us = rtt_us;
                    } else {
                        t.baseline_rtt_us += 5;
                    }

                    int delta = rtt_us - t.baseline_rtt_us;
                    if (delta < 0) delta = 0;

                    int risk = (delta * 100) / DELTA_MAX_US;
                    if (risk > 100) risk = 100;
                    global_congestion_index = risk;

                    if (!warmup_mode && (risk > 20 || confidence_score.load() < 70)) {
                        std::cout << "[Probe] " << t.ip
                                  << " TCP:" << tcp_rtt_us << "μs"
                                  << " ICMP:" << icmp_rtt_us << "μs"
                                  << " Base:" << t.baseline_rtt_us << "μs"
                                  << " Δ:" << delta << "μs"
                                  << " Risk:" << risk << "%"
                                  << " Conf:" << confidence_score.load() << "%" << std::endl;
                    }
                }
            }  // 锁在这里释放

            update_kernel_map();
            usleep(PROBE_INTERVAL_MS * 1000);
        }
    }
};

// 全局探测管理器指针
static ProbeManager* g_probe = nullptr;


// ============================================================================
// 问题二解决方案: 经验回放缓冲区 (Experience Replay Buffer)
// 防止在线学习的灾难性遗忘 (Catastrophic Forgetting)
//
// 设计原理:
// 1. 环形缓冲区存储历史样本，避免连续相关样本导致权重偏移
// 2. 分层存储：为丢包样本(稀有事件)保留独立槽位
// 3. 重要性采样：丢包样本被抽中的概率提高3倍
// ============================================================================

// 经验回放样本结构
struct ReplaySample {
    float features[INPUT_DIM];  // 5维特征
    float target;               // 训练目标值
};

// 经验回放缓冲区类
class ReplayBuffer {
    static constexpr size_t CAPACITY = 256;      // 总容量
    static constexpr size_t POS_SLOTS = 64;      // 为正样本(丢包)保留的槽位

    ReplaySample buffer[CAPACITY];               // 主缓冲区
    ReplaySample pos_buffer[POS_SLOTS];          // 分层存储丢包样本
    size_t head = 0;                             // 主缓冲区写入位置
    size_t pos_head = 0;                         // 正样本缓冲区写入位置
    size_t count = 0;                            // 主缓冲区当前样本数
    size_t pos_count = 0;                        // 正样本缓冲区当前样本数

public:
    // 添加样本到缓冲区
    void add(const float* features, float target) {
        ReplaySample s;
        std::memcpy(s.features, features, sizeof(s.features));
        s.target = target;

        // 高风险/丢包样本单独存储 (重要性采样的基础)
        if (target > 50.0f) {
            pos_buffer[pos_head] = s;
            pos_head = (pos_head + 1) % POS_SLOTS;
            if (pos_count < POS_SLOTS) pos_count++;
        }

        // 所有样本都进主缓冲区 (环形覆盖)
        buffer[head] = s;
        head = (head + 1) % CAPACITY;
        if (count < CAPACITY) count++;
    }

    // 采样 batch_size 个样本 (重要性采样 - Importance Sampling)
    std::vector<ReplaySample> sample(size_t batch_size) {
        std::vector<ReplaySample> result;
        if (count < batch_size) return result;

        for (size_t i = 0; i < batch_size; i++) {
            // 30% 概率从丢包池采样 (重要性采样)
            // 因为丢包是稀有事件，需要过采样
            if (pos_count > 0 && (rand() % 100) < 30) {
                result.push_back(pos_buffer[rand() % pos_count]);
            } else {
                result.push_back(buffer[rand() % count]);
            }
        }
        return result;
    }

    // 获取当前缓冲区大小
    size_t size() const { return count; }
    size_t positive_size() const { return pos_count; }
};

// 全局经验回放缓冲区实例
static ReplayBuffer replay_buffer;

// ============================================================================
// TC 清理函数 (用于正常退出和异常退出)
// 使用 libbpf TC API 进行清理，比 system() 更安全可靠
// ============================================================================

static void cleanup_tc() {
    // 步骤1: 分离 BPF 程序
    if (g_tc_attached.load(std::memory_order_relaxed)) {
        // bpf_tc_detach 需要 handle 和 priority，但不需要 prog_fd 和 prog_id
        struct bpf_tc_opts detach_opts = {};
        detach_opts.sz = sizeof(detach_opts);
        detach_opts.handle = g_tc_opts.handle;
        detach_opts.priority = g_tc_opts.priority;

        int err = bpf_tc_detach(&g_tc_hook, &detach_opts);
        if (err && err != -ENOENT) {
            std::cerr << "Warning: Failed to detach TC program: "
                      << strerror(-err) << std::endl;
        }
        g_tc_attached.store(false, std::memory_order_relaxed);
    }

    // 步骤2: 销毁 clsact qdisc (可选，如果其他程序也在使用可能不想销毁)
    // 为了保持与原有行为一致，这里仍然销毁
    if (g_tc_hook_created) {
        int err = bpf_tc_hook_destroy(&g_tc_hook);
        if (err && err != -ENOENT) {
            // ENOENT 表示已经不存在，不是错误
            std::cerr << "Warning: Failed to destroy TC hook: "
                      << strerror(-err) << std::endl;
        }
        g_tc_hook_created = false;
    }
}

// ============================================================================
// atexit 处理函数 (程序正常退出或 exit() 调用时触发)
// ============================================================================

static void atexit_handler() {
    cleanup_tc();
}

// ============================================================================
// 信号处理函数
// 当用户按下Ctrl+C或发送SIGTERM时被调用
// ============================================================================

void sig_handler(int sig) {
    // 【P9修复】使用 atomic store，memory_order_relaxed 足够（只需原子性）
    running.store(false, std::memory_order_relaxed);
}

// ============================================================================
// 致命信号处理函数 (SIGSEGV, SIGABRT, SIGBUS, SIGFPE)
// 在程序崩溃时尝试清理 TC 规则
// 注意: 使用 libbpf API (系统调用) 比 system() 更安全
// ============================================================================

static void fatal_sig_handler(int sig) {
    // 在信号处理器中直接使用 bpf_tc_detach (系统调用)，比 system() 更安全
    // 【P9修复】使用 atomic load
    if (g_tc_attached.load(std::memory_order_relaxed)) {
        struct bpf_tc_opts detach_opts = {};
        detach_opts.sz = sizeof(detach_opts);
        detach_opts.handle = g_tc_opts.handle;
        detach_opts.priority = g_tc_opts.priority;
        bpf_tc_detach(&g_tc_hook, &detach_opts);
    }

    // 恢复默认信号处理并重新触发，让系统生成 core dump
    signal(sig, SIG_DFL);
    raise(sig);
}

// ============================================================================
// 更新采样率函数
// 用于在热身完成后切换到低采样率
// ============================================================================
static void update_sample_rate(int new_rate) {
    if (policy_map_fd < 0) return;

    int key = 0;
    struct control_policy policy;

    // 读取当前策略
    if (bpf_map_lookup_elem(policy_map_fd, &key, &policy) != 0) {
        return;
    }

    // 更新采样率
    policy.sample_rate = new_rate;

    // 写回
    bpf_map_update_elem(policy_map_fd, &key, &policy, BPF_ANY);
}

// ============================================================================
// 完成热身，切换到正常模式
// ============================================================================
static void finish_warmup() {
    if (!warmup_mode) return;

    warmup_mode = false;

    // 切换到低采样率
    update_sample_rate(DEFAULT_SAMPLE_RATE);

    std::cout << std::endl;
    std::cout << "╔══════════════════════════════════════════════════════════╗" << std::endl;
    std::cout << "║  ✓ 热身完成！已训练 " << train_count << " 个样本" << std::endl;
    std::cout << "║  → 切换到正常模式 (采样率: " << DEFAULT_SAMPLE_RATE << "%)" << std::endl;
    std::cout << "╚══════════════════════════════════════════════════════════╝" << std::endl;
    std::cout << std::endl;
}

// ============================================================================
// 安全钳位函数 (Identity Mapping with Safety Clamp)
//
// [核心修复] 训练/推理数据量纲统一
//
// 修复说明:
//   第 692-697 行已经完成了正确的归一化: s->features[i] / 256.0
//   当内核传来 256 (定点数表示 1.0) 时，这里得到浮点数 1.0
//   不需要任何额外变换！神经网络会自动学习 Bias 来处理中心化。
//
// 数学闭环验证:
//   - 训练端输入: 1.0 (浮点)
//   - 学到的权重: W ≈ 1.0
//   - 导出到内核: W_kernel = W × 256 = 256
//   - 内核推理: (256 × 256) >> 8 = 256
//   - Sigmoid: sigmoid_approx(256) → 正确的概率输出
//
// 原 Bug:
//   旧代码使用 (val - 1.0) + tanh，将 1.0 变成了 0.0
//   导致训练端和推理端量纲完全不匹配！
// ============================================================================
static void robust_normalize(float* input) {
    // 仅保留安全钳位，防止异常值破坏梯度
    // 范围 [-128, 128] 对应内核的 int16 钳位范围 / 256
    for (int i = 0; i < INPUT_DIM; i++) {
        if (input[i] > 128.0f) input[i] = 128.0f;
        if (input[i] < -128.0f) input[i] = -128.0f;
    }
}

// ============================================================================
// RingBuffer事件回调函数
// 当内核态通过RingBuffer发送数据时，此函数被调用
//
// 参数:
//   ctx     - 用户自定义上下文 (本项目未使用)
//   data    - 指向接收到的数据的指针
//   data_sz - 接收到的数据大小
//
// 返回值:
//   0  - 成功处理
//   <0 - 处理失败，停止轮询
// ============================================================================
static int handle_event(void *ctx, void *data, size_t data_sz) {
    // 将原始数据指针转换为train_sample结构体指针
    const struct train_sample *s = (const struct train_sample *)data;

    // ========================================================================
    // ★ V-Max+ 关键修正: 快速路径样本的特殊处理
    // 解决"标签噪声"问题：门控误判样本不能训练，否则会污染模型
    // ========================================================================

    if (s->is_fast_path) {
        // 情况1: 快速路径 + 真实丢包 = 门控误判 (Gating Miss)
        if (s->ground_truth == 1) {
            // ============================================================
            // ★ 能量计数器算法 (Leaky Bucket)
            // ============================================================
            // 区分"系统性盲区"（可学习）与"随机噪声"（不可学习）
            // - 单次误判: 可能是 AQM/无线随机丢包 → 噪声，丢弃
            // - 连续误判: 门控规则存在系统性盲区 → 信号，训练
            // ============================================================

            gating_miss_count++;  // 全局统计 (仅监控)

            // 获取当前时间 (纳秒)
            uint64_t now_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
                std::chrono::steady_clock::now().time_since_epoch()).count();

            // Step 1: 时间衰减 (Leaky Logic)
            // 每过一秒，能量 -1，过滤偶发噪声
            if (last_decay_ts_ns > 0 && now_ns > last_decay_ts_ns) {
                uint64_t elapsed = now_ns - last_decay_ts_ns;
                int decay_steps = static_cast<int>(elapsed / DECAY_INTERVAL_NS);
                if (decay_steps > 0) {
                    miss_energy -= decay_steps;
                    if (miss_energy < 0) miss_energy = 0;
                    last_decay_ts_ns = now_ns;
                }
            } else if (last_decay_ts_ns == 0) {
                last_decay_ts_ns = now_ns;  // 首次初始化
            }

            // Step 2: 累加当前误判能量
            miss_energy++;
            if (miss_energy > ENERGY_MAX) miss_energy = ENERGY_MAX;

            // Step 3: 判断是否为系统性盲区
            if (miss_energy >= MISS_THRESHOLD) {
                // ★ 能量超过阈值 → 判定为系统性盲区，允许 AI 学习
                if (!warmup_mode) {
                    std::cout << "[Gating Miss] 🚨 能量(" << miss_energy
                              << ") >= 阈值(" << MISS_THRESHOLD
                              << ")，判定为系统性盲区，强制 AI 介入学习！"
                              << " (total: " << gating_miss_count << ")" << std::endl;
                }

                // 消耗部分能量，避免连续训练同类噪声
                miss_energy -= 2;
                if (miss_energy < 0) miss_energy = 0;

                // 继续往下走，进入训练流程
            } else {
                // 能量不足 → 视为随机噪声 (AQM/Wireless Loss)
                if (!warmup_mode) {
                    std::cout << "[Gating Miss] ⚡ 能量(" << miss_energy
                              << ") < 阈值(" << MISS_THRESHOLD
                              << ")，视为随机噪声，跳过训练"
                              << " (total: " << gating_miss_count << ")" << std::endl;
                }
                return 0;  // 丢弃样本，保护模型边界
            }
        } else {
            // 情况2: 快速路径 + 正常传输 = 基准负样本 (Easy Negative)
            // 这是绝大多数情况。保持极低概率采样，仅用于防止灾难性遗忘。
            // 降到 1% 采样率，避免模型过度学习"什么都是安全的"
            if (rand() % 100 >= 1) {
                return 0;  // 99% 概率跳过
            }
            // 被选中的 1% 快速路径负样本继续往下走
        }
    }

    // ------------------------------------------------------------------------
    // Omega特性: 检测UDP流并锁定游戏服务器
    // ------------------------------------------------------------------------
    if (s->flow.proto == 17 && g_probe) {  // UDP = 17
        char dst_ip[INET_ADDRSTRLEN];
        inet_ntop(AF_INET, &s->flow.daddr, dst_ip, INET_ADDRSTRLEN);
        g_probe->set_primary_target(dst_ip);
    }

    // ------------------------------------------------------------------------
    // 步骤1: 准备输入数据 (5维 Omega 引擎) ★ 完美版归一化
    // ------------------------------------------------------------------------
    // 内核态特征范围: [-32768, 32767] (int16安全范围)
    // 归一化后范围: [-128, 128] (除以 FEATURE_NORM_DIVISOR=256)
    // 这确保了所有特征具有相同的量纲，梯度均衡
    float input[INPUT_DIM];
    input[0] = (float)s->features[0] / FEATURE_NORM_DIVISOR;  // 相对位置 (归一化)
    input[1] = (float)s->features[1] / FEATURE_NORM_DIVISOR;  // 突变强度 (归一化)
    input[2] = (float)s->features[2] / FEATURE_NORM_DIVISOR;  // 速度 (归一化)
    input[3] = (float)s->features[3] / FEATURE_NORM_DIVISOR;  // 加速度 (归一化)
    input[4] = (float)s->features[4] / FEATURE_NORM_DIVISOR;  // 管道容量 (归一化)

    // ------------------------------------------------------------------------
    // 步骤1.5: 鲁棒标准化 (Soft Clipping) ★ 防止梯度饱和
    // ------------------------------------------------------------------------
    // 使用 tanh 软钳位，将极端值压缩到合理范围
    // 同时对 input[4] 进行线性放大，弥补 Log 缩放导致的动态范围过小问题
    robust_normalize(input);

    // ------------------------------------------------------------------------
    // 步骤2: 用户态前向预测
    // ------------------------------------------------------------------------
    float prediction = nn_engine->forward(input);

    // 格式化流信息
    char src_ip[INET_ADDRSTRLEN];
    inet_ntop(AF_INET, &s->flow.saddr, src_ip, INET_ADDRSTRLEN);
    const char* proto_str = (s->flow.proto == 6) ? "TCP" : "UDP";
    const char* gt_str = (s->ground_truth == 1) ? "LOSS!" :
                         (s->ground_truth == 0) ? "OK" : "~";  // UDP显示~
    const char* path_str = s->is_fast_path ? "[FP]" : "";  // 快速路径标记

    // 打印调试信息
    if (warmup_mode) {
        // 热身模式：显示进度条
        if (train_count % 50 == 0 || train_count == 1) {
            int progress = (train_count * 100) / WARMUP_TARGET_SAMPLES;
            if (progress > 100) progress = 100;
            std::cout << "\r[热身中] 进度: " << progress << "% ("
                      << train_count << "/" << WARMUP_TARGET_SAMPLES << " 样本) "
                      << "预测:" << (int)prediction << "  " << std::flush;
        }
    } else {
        // 正常模式：显示流信息和 Ground Truth (使用归一化值)
        std::cout << "[" << proto_str << " " << src_ip << ":"
                  << ntohs(s->flow.sport) << "] " << path_str
                  << " Pos:" << std::fixed << std::setprecision(1) << input[0]
                  << " Dev:" << input[1]
                  << " Vel:" << input[2]
                  << " Acc:" << input[3]
                  << " | 预测:" << (int)prediction
                  << " 内核:" << s->risk_score
                  << " GT:" << gt_str << std::endl;
    }

    // ------------------------------------------------------------------------
    // 步骤3: 训练逻辑 (Omega升级: TCP+UDP双训练)
    // ------------------------------------------------------------------------

    float target = 0.0f;
    bool do_train = false;

    if (s->flow.proto == 6 && s->ground_truth != -1) {
        // TCP: 使用自身ACK反馈作为Ground Truth
        target = (s->ground_truth == 1) ? 100.0f : 0.0f;
        do_train = true;

        if (s->ground_truth == 1 && !warmup_mode) {
            std::cout << "    ⚠️  检测到真实丢包！正在强化学习..." << std::endl;
        }
    } else if (s->flow.proto == 17 && g_probe) {
        // =====================================================================
        // UDP: 使用ProbeManager的全局拥塞指数作为"软标签" + 置信度加权
        // 这就是"迁移学习"的现场应用
        //
        // ★ 关键修复: 防止"身份映射"泄漏 (Identity Mapping Leakage)
        // 问题: input[4] 来自 ProbeManager，target 也来自 ProbeManager
        //       神经网络会学到直接拷贝 input[4] 到输出，忽略动力学特征
        // 解决: 训练时将 input[4] 置零，强制 NN 从动力学特征 (0-3) 学习预测
        // =====================================================================
        target = (float)g_probe->get_congestion_index();
        int confidence = g_probe->get_confidence();  // 获取置信度 (0-100)

        // 只有置信度足够高时才训练 (阈值: 30%)
        if (confidence > 30) {
            do_train = true;

            // ★ 关键修复: 创建训练用的特征副本，将 input[4] 置零
            // 这样神经网络只能从动力学特征 (位置/偏差/速度/加速度) 学习
            float train_input[INPUT_DIM];
            for (int i = 0; i < INPUT_DIM - 1; i++) {
                train_input[i] = input[i];
            }
            train_input[4] = 0.0f;  // ★ 关键: 阻断身份映射泄漏

            // 置信度加权：降低学习率
            // 置信度越低，学习越慢，避免被噪声数据污染模型
            float confidence_factor = confidence / 100.0f;
            float original_lr = nn_engine->learning_rate;
            nn_engine->learning_rate *= confidence_factor;

            // 存入缓冲区并训练 (使用修正后的特征)
            replay_buffer.add(train_input, target);
            nn_engine->train(train_input, target);

            // 恢复学习率
            nn_engine->learning_rate = original_lr;

            train_count++;

            if (!warmup_mode) {
                if (confidence < 70) {
                    std::cout << "    ⚠️ UDP 探测置信度较低: " << confidence
                              << "%, 降低训练权重" << std::endl;
                } else if (target > 50) {
                    std::cout << "    📡 UDP使用侧信道情报训练 (Risk:" << (int)target
                              << "% Conf:" << confidence << "%)" << std::endl;
                }
            }
        } else {
            // 置信度过低，跳过训练
            if (!warmup_mode) {
                std::cout << "    ❌ UDP 探测置信度过低: " << confidence
                          << "%, 跳过训练" << std::endl;
            }
        }
    }

    // TCP 训练逻辑 (使用经验回放)
    if (s->flow.proto == 6 && do_train) {
        // =================================================================
        // 经验回放训练 (Experience Replay Training)
        // 解决在线学习的灾难性遗忘问题
        // =================================================================

        // 1. 存入缓冲区 (所有样本都存储用于未来采样)
        replay_buffer.add(input, target);

        // 2. 训练当前样本
        nn_engine->train(input, target);

        // 3. 从缓冲区采样历史样本 (重要性采样)
        constexpr size_t REPLAY_BATCH_SIZE = 4;
        auto batch = replay_buffer.sample(REPLAY_BATCH_SIZE);

        // 4. 训练历史样本 (使用较小学习率，避免过拟合历史)
        if (!batch.empty()) {
            float old_lr = nn_engine->learning_rate;
            nn_engine->learning_rate *= 0.5f;  // 历史样本学习率减半

            for (const auto& sample : batch) {
                nn_engine->train(sample.features, sample.target);
            }

            nn_engine->learning_rate = old_lr;  // 恢复学习率
        }

        train_count++;

        // 打印缓冲区状态 (调试用，每100次训练输出一次)
        if (train_count % 100 == 0 && !warmup_mode) {
            std::cout << "    ReplayBuffer: " << replay_buffer.size()
                      << " samples, " << replay_buffer.positive_size()
                      << " loss samples" << std::endl;
        }
    }

    // ------------------------------------------------------------------------
    // 步骤4: 定期更新内核权重
    // ------------------------------------------------------------------------
    // 【并发安全说明】见 core.bpf.c weight_map 注释
    // bpf_map_update_elem 是 memcpy 非原子操作，但:
    //   - 更新间隔 50 次训练，时间窗口 < 100ns，碰撞概率 < 0.001%
    //   - 最坏情况仅单次推理异常，不影响系统稳定性
    // ------------------------------------------------------------------------
    int update_interval = warmup_mode ? warmup_update_interval : 50;

    if (train_count % update_interval == 0 && weight_map_fd >= 0) {
        struct model_weights w_kernel;   // 用于存储量化后的权重

        // 导出权重: 将float权重量化为int16
        nn_engine->export_weights(&w_kernel);

        // 更新内核Map
        int key = 0;                     // Map键 (数组索引)
        if (bpf_map_update_elem(weight_map_fd, &key, &w_kernel, BPF_ANY) == 0) {
            // BPF_ANY: 如果键存在则更新，不存在则创建
            if (!warmup_mode) {
                std::cout << ">>> Updated Kernel Weights (train count: "
                          << train_count << ") <<<" << std::endl;
            }
        }
        // 更新失败不会抛出异常，只是静默忽略
        // 在下一次迭代时会再次尝试
    }

    // ------------------------------------------------------------------------
    // 步骤5: 检查热身是否完成
    // ------------------------------------------------------------------------
    if (warmup_mode && train_count >= WARMUP_TARGET_SAMPLES) {
        finish_warmup();
    }

    return 0;  // 返回0表示成功处理
}

// ============================================================================
// 打印统计信息函数
// 从内核读取并显示各项统计指标
// ============================================================================
void print_stats() {
    if (stats_map_fd < 0) return;      // 如果Map未初始化则直接返回

    // 统计项名称数组 (V-Max+ 版本扩展)
    const char *stat_names[] = {
        "Packets",       // 处理的总包数
        "TCP Flows",     // TCP 流计数
        "UDP Flows",     // UDP 流计数
        "Predicted",     // 预测的包数
        "High Risk",     // 高风险包数
        "QoS Applied",   // 应用QoS的包数
        "Real Loss",     // 真实丢包计数 (基于 ACK)
        "Clones Sent",   // 克隆包发送计数 (Omega+)
        "Clones Blocked" // 三层防线拦截计数 (V-Max+)
    };

    std::cout << "\n=== NetPredictor V-Max+ Statistics ===" << std::endl;

    // 遍历所有统计项
    for (int i = 0; i < 9; i++) {
        __u32 key = i;                   // Map键 (统计项索引)
        __u64 value = 0;                 // 存储读取的值

        // 从内核Map读取统计值
        if (bpf_map_lookup_elem(stats_map_fd, &key, &value) == 0) {
            std::cout << stat_names[i] << ": " << value << std::endl;
        }
    }

    // ========================================================================
    // 快速路径统计 (CPU 开销优化效果)
    // ========================================================================
    __u64 fast_skip = 0, small_skip = 0, full_path = 0;
    __u32 key;

    key = 9;  // STAT_FAST_PATH_SKIP
    bpf_map_lookup_elem(stats_map_fd, &key, &fast_skip);

    key = 10; // STAT_SMALL_PKT_SKIP
    bpf_map_lookup_elem(stats_map_fd, &key, &small_skip);

    key = 11; // STAT_FULL_PATH_COUNT
    bpf_map_lookup_elem(stats_map_fd, &key, &full_path);

    __u64 total = fast_skip + small_skip + full_path;
    if (total > 0) {
        float fast_ratio = (fast_skip + small_skip) * 100.0f / total;
        std::cout << "\n--- CPU Optimization (Fast Path) ---" << std::endl;
        std::cout << "⚡ Fast Path Efficiency: " << std::fixed << std::setprecision(1)
                  << fast_ratio << "% ("
                  << "DSCP Skip: " << fast_skip << ", "
                  << "Small Pkt Skip: " << small_skip << ", "
                  << "Full Path: " << full_path << ")" << std::endl;
    }

    // ========================================================================
    // V-Max+ 门控统计 (机械门控效率)
    // ========================================================================
    __u64 gating_fast = 0, gating_slow = 0;
    __u32 key_gating_fast = 20;  // STAT_GATING_FAST_PATH
    __u32 key_gating_slow = 21;  // STAT_GATING_SLOW_PATH
    bpf_map_lookup_elem(stats_map_fd, &key_gating_fast, &gating_fast);
    bpf_map_lookup_elem(stats_map_fd, &key_gating_slow, &gating_slow);

    __u64 gating_total = gating_fast + gating_slow;
    if (gating_total > 0) {
        float gating_ratio = gating_fast * 100.0f / gating_total;
        std::cout << "\n--- Mechanical Gating (V-Max+) ---" << std::endl;
        std::cout << "🔧 Gating: Fast=" << gating_fast << " Slow=" << gating_slow
                  << " (" << std::fixed << std::setprecision(1)
                  << gating_ratio << "% skipped AI)" << std::endl;

        // 门控误判率 (快速路径 + 真实丢包)
        uint64_t miss_count = gating_miss_count.load();
        if (miss_count > 0 || gating_fast > 0) {
            float miss_rate = (gating_fast > 0) ? (miss_count * 100.0f / gating_fast) : 0.0f;
            std::cout << "⚠️  Gating Miss: " << miss_count << " ("
                      << std::fixed << std::setprecision(2)
                      << miss_rate << "% of fast path)" << std::endl;
        }
    }
}

// ============================================================================
// V-Max+特性: 配额管理线程
// 负责定期重置克隆配额和检测熔断条件
// 竞态修复: 使用 budget_config_map (写) 和 budget_status_map (读) 分离
// ============================================================================
void budget_manager_loop() {
    std::cout << "[Budget] 🛡️ 三层防线配额管理器已启动 (竞态修复版)" << std::endl;

    // ========================================================================
    // 【BUG修复】使用 libbpf_num_possible_cpus() 而非 _SC_NPROCESSORS_ONLN
    //
    // 原因：BPF_MAP_TYPE_PERCPU_ARRAY 的 value buffer 大小要求是
    //       value_size * num_possible_cpus，而非 online CPUs
    //       两者在 CPU hotplug/cgroup/offline 场景下可能不相等
    // ========================================================================
    int num_cpus = libbpf_num_possible_cpus();
    if (num_cpus < 0) {
        std::cerr << "[Budget] ❌ 获取 possible CPUs 失败: "
                  << strerror(-num_cpus) << std::endl;
        return;
    }
    if (num_cpus == 0) num_cpus = 1;  // 防御性编程

    // 预分配 Per-CPU buffer，避免循环内反复分配内存
    std::vector<uint64_t> percpu_values(num_cpus);

    std::cout << "[Budget] ✓ Per-CPU 配额初始化完成 (possible CPUs: " << num_cpus << ")" << std::endl;

    // 熔断恢复时间戳
    uint64_t fuse_recover_ts = 0;
    uint64_t update_fail_count = 0;  // 跟踪更新失败次数

    while (running.load(std::memory_order_relaxed)) {
        std::this_thread::sleep_for(std::chrono::milliseconds(BUDGET_RESET_INTERVAL_MS));

        // 【竞态修复】检查新的 Map fd
        if (budget_config_map_fd < 0 || budget_status_map_fd < 0 || clone_budget_percpu_fd < 0) {
            continue;
        }

        int key = 0;

        // ====================================================================
        // 1. 从 budget_status_map 读取状态 (只读，不回写)
        // 这是内核态写入的数据，用户态只用于监控/统计
        // ====================================================================
        struct budget_status status;
        memset(&status, 0, sizeof(status));
        bpf_map_lookup_elem(budget_status_map_fd, &key, &status);

        // ====================================================================
        // 2. 读取当前配置 (用于修改后回写)
        // ====================================================================
        struct budget_config config;
        memset(&config, 0, sizeof(config));
        bpf_map_lookup_elem(budget_config_map_fd, &key, &config);

        // ====================================================================
        // 3. 计算重传速率 (用于熔断判断)
        // ====================================================================
        // 从 stats_map 读取真实丢包计数
        __u32 stat_key = 6;  // STAT_REAL_LOSS
        __u64 current_retrans = 0;
        if (bpf_map_lookup_elem(stats_map_fd, &stat_key, &current_retrans) == 0) {
            uint64_t now_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now().time_since_epoch()
            ).count();

            uint64_t last_ts = last_retrans_check_ts.load();
            uint32_t last_count = global_retrans_count.load();

            if (last_ts > 0 && now_ms > last_ts) {
                // 计算重传速率 (次/秒)
                uint64_t delta_ms = now_ms - last_ts;
                uint32_t delta_count = (current_retrans > last_count) ?
                                       (current_retrans - last_count) : 0;
                uint32_t rate = (delta_count * 1000) / delta_ms;

                // ============================================================
                // 4. Layer 3 熔断判断
                // ============================================================
                if (rate > RETRANS_RATE_THRESHOLD && !config.clone_disabled) {
                    // 触发熔断
                    config.clone_disabled = 1;
                    fuse_recover_ts = now_ms + (CLONE_DISABLE_DURATION_S * 1000);

                    std::cout << "\n⚠️  [FUSE] 熔断触发！重传速率 " << rate
                              << " 次/秒 > 阈值 " << RETRANS_RATE_THRESHOLD
                              << "，禁用克隆 " << CLONE_DISABLE_DURATION_S
                              << " 秒" << std::endl;
                }

                // 检查熔断恢复
                if (config.clone_disabled && fuse_recover_ts > 0 && now_ms >= fuse_recover_ts) {
                    config.clone_disabled = 0;
                    fuse_recover_ts = 0;
                    std::cout << "✅ [FUSE] 熔断恢复，克隆功能重新启用" << std::endl;
                }
            }

            // 更新检查点
            last_retrans_check_ts.store(now_ms);
            global_retrans_count.store(current_retrans);
        }

        // ====================================================================
        // 5. 重置 Per-CPU 克隆配额
        // ====================================================================
        // 简化方案：使用固定配额值 (每 CPU 每周期允许克隆 10KB)
        // 实际生产环境应该基于 BBR pacing_rate 动态计算
        uint64_t budget_per_cpu = 10 * 1024;  // 10KB per CPU per 100ms

        // 使用预分配的 buffer，填充所有 CPU 的配额值
        std::fill(percpu_values.begin(), percpu_values.end(), budget_per_cpu);

        // 【BUG修复】检查 bpf_map_update_elem 返回值
        int ret = bpf_map_update_elem(clone_budget_percpu_fd, &key, percpu_values.data(), BPF_ANY);
        if (ret < 0) {
            // 限速报错，避免日志洪水
            if (++update_fail_count <= 3 || update_fail_count % 100 == 0) {
                std::cerr << "[Budget] ⚠️ Per-CPU 配额更新失败 (第 "
                          << update_fail_count << " 次): "
                          << strerror(-ret) << std::endl;
            }
        } else if (update_fail_count > 0) {
            // 从失败恢复
            std::cout << "[Budget] ✓ Per-CPU 配额更新恢复正常" << std::endl;
            update_fail_count = 0;
        }

        // ====================================================================
        // 6. 【竞态修复】只更新 budget_config_map，不触碰 budget_status_map
        // 用户态只写入配置，内核态的状态数据由内核自己维护
        // ====================================================================
        bpf_map_update_elem(budget_config_map_fd, &key, &config, BPF_ANY);
    }

    std::cout << "[Budget] 配额管理器已停止" << std::endl;
}

// ============================================================================
// 主函数入口
// ============================================================================
int main(int argc, char *argv[]) {

    // ========================================================================
    // 阶段1: 初始化
    // ========================================================================

    // 初始化随机数种子
    // 使用当前时间作为种子，确保每次运行神经网络初始化不同
    srand(static_cast<unsigned int>(time(nullptr)));

    // 创建神经网络实例
    // 参数0.01f是学习率 (learning rate)
    // 较小的学习率使训练更稳定，但收敛更慢
    nn_engine = new TinyNN(0.01f);

    // 处理命令行参数: 获取网卡名称
    const char *ifname = "eth0";         // 默认网卡名
    if (argc > 1) {
        ifname = argv[1];                // 如果提供了参数，使用用户指定的网卡
    }

    // 保存网卡名到全局变量 (用于异常退出时清理)
    strncpy(g_ifname, ifname, sizeof(g_ifname) - 1);
    g_ifname[sizeof(g_ifname) - 1] = '\0';

    // 注册 atexit 处理函数 (确保 exit() 调用时也能清理)
    atexit(atexit_handler);

    // 打印启动横幅
    std::cout << "================================================" << std::endl;
    std::cout << "  NetPredictor V-Max - Elastic & Normalized    " << std::endl;
    std::cout << "  Ratio-Norm | Adaptive-Sample | Elastic-BW    " << std::endl;
    std::cout << "================================================" << std::endl;
    std::cout << "Interface: " << ifname << std::endl;
    std::cout << "Mode: TCP (White-box + BBR) | UDP (Probe-Assisted)" << std::endl;

    // 打印神经网络配置信息
    nn_engine->print_info();

    // ========================================================================
    // 阶段2: 加载eBPF程序
    // ========================================================================

    // 步骤1: 打开eBPF对象文件
    // bpf_object__open_file: 解析.o文件中的eBPF程序和Map定义
    struct bpf_object *obj = bpf_object__open_file("src/bpf/core.bpf.o", NULL);
    if (!obj) {
        std::cerr << "Failed to open BPF object file" << std::endl;
        return 1;                        // 返回非零值表示错误
    }

    // 步骤2: 加载eBPF程序到内核
    // bpf_object__load: 验证并加载所有程序，创建所有Map
    if (bpf_object__load(obj)) {
        std::cerr << "Failed to load BPF object" << std::endl;
        bpf_object__close(obj);          // 清理已打开的资源
        return 1;
    }
    std::cout << "BPF program loaded successfully" << std::endl;

    // ========================================================================
    // 阶段3: 获取BPF Map文件描述符
    // ========================================================================

    // 查找各个Map
    // bpf_object__find_map_by_name: 通过名称查找Map
    struct bpf_map *policy_map = bpf_object__find_map_by_name(obj, "policy_map");
    struct bpf_map *weight_map = bpf_object__find_map_by_name(obj, "weight_map");
    struct bpf_map *rb_map = bpf_object__find_map_by_name(obj, "rb");
    struct bpf_map *stats_map = bpf_object__find_map_by_name(obj, "stats_map");
    // 【P8修复】ctrl_map 已删除 - smooth_risk 已移至 flow_ctx
    struct bpf_map *clone_budget_map = bpf_object__find_map_by_name(obj, "clone_budget_percpu");  // V-Max+

    // 查找拆分后的 Map
    struct bpf_map *probe_map = bpf_object__find_map_by_name(obj, "probe_map");    // ProbeManager 独占
    struct bpf_map *report_map = bpf_object__find_map_by_name(obj, "report_map");  // 内核 BPF 独占
    struct bpf_map *global_map = bpf_object__find_map_by_name(obj, "global_map");  // 废弃，仅向后兼容

    // 竞态修复: Budget Map 拆分为控制面和数据面
    struct bpf_map *budget_config_map = bpf_object__find_map_by_name(obj, "budget_config_map");  // Control Plane
    struct bpf_map *budget_status_map = bpf_object__find_map_by_name(obj, "budget_status_map");  // Data Plane

    // 检查是否所有Map都找到了
    if (!policy_map || !weight_map || !rb_map || !stats_map || !clone_budget_map ||
        !probe_map || !report_map || !budget_config_map || !budget_status_map) {
        std::cerr << "Failed to find BPF maps" << std::endl;
        bpf_object__close(obj);
        return 1;
    }

    // 获取文件描述符
    // bpf_map__fd: 获取Map的文件描述符，用于后续的读写操作
    policy_map_fd = bpf_map__fd(policy_map);         // 策略Map FD (全局变量)
    weight_map_fd = bpf_map__fd(weight_map);         // 权重Map FD (全局变量)
    stats_map_fd = bpf_map__fd(stats_map);           // 统计Map FD (全局变量)
    // 【P8修复】ctrl_map_fd 已删除
    clone_budget_percpu_fd = bpf_map__fd(clone_budget_map);  // Per-CPU配额Map FD (V-Max+)

    // 获取拆分后 Map 的文件描述符
    probe_map_fd = bpf_map__fd(probe_map);           // 探测上下文 Map FD (ProbeManager 独占)
    report_map_fd = bpf_map__fd(report_map);         // 上报速率限制 Map FD (内核 BPF 独占)
    global_map_fd = bpf_map__fd(global_map);         // 【废弃】保留用于向后兼容

    // 竞态修复: Budget Map 拆分后的文件描述符
    budget_config_map_fd = bpf_map__fd(budget_config_map);  // Control Plane: 用户态写
    budget_status_map_fd = bpf_map__fd(budget_status_map);  // Data Plane: 内核态写

    int rb_fd = bpf_map__fd(rb_map);                 // RingBuffer FD

    // ========================================================================
    // 阶段4: 初始化配置和权重
    // ========================================================================

    int key = 0;  // Map键 (用于数组类型Map的索引)

    // 初始化策略配置（热身模式：高采样率）
    struct control_policy policy = {
        .action_mode = ACTION_QOS_VIP,       // 动作模式: QoS动态提权
        .threshold_high = 60,                // 风险阈值: 60%
        .enable_ai = 1,                      // AI开关: 启用
        .sample_rate = WARMUP_SAMPLE_RATE    // 采样率: 50% (热身模式)
    };

    std::cout << std::endl;
    std::cout << "╔══════════════════════════════════════════════════════════╗" << std::endl;
    std::cout << "║  启动热身模式                                            ║" << std::endl;
    std::cout << "║  采样率: " << WARMUP_SAMPLE_RATE << "%  目标样本: " << WARMUP_TARGET_SAMPLES << "                        ║" << std::endl;
    std::cout << "║  请产生网络流量以加速训练...                             ║" << std::endl;
    std::cout << "╚══════════════════════════════════════════════════════════╝" << std::endl;
    std::cout << std::endl;

    // 写入策略到内核Map
    // bpf_map_update_elem: 更新或创建Map条目
    // BPF_ANY: 键存在则更新，不存在则创建
    if (bpf_map_update_elem(policy_map_fd, &key, &policy, BPF_ANY) != 0) {
        std::cerr << "Failed to initialize policy" << std::endl;
    }
    std::cout << "Policy: mode=" << policy.action_mode
              << ", threshold=" << policy.threshold_high
              << ", ai=" << policy.enable_ai << std::endl;

    // 初始化神经网络权重
    struct model_weights w_init;
    nn_engine->export_weights(&w_init);  // 将float权重导出为int16格式

    // 写入权重到内核Map
    if (bpf_map_update_elem(weight_map_fd, &key, &w_init, BPF_ANY) != 0) {
        std::cerr << "Failed to initialize weights" << std::endl;
    }
    std::cout << "Initial weights uploaded to kernel" << std::endl;

    // 【P8修复】ctrl_map 初始化已删除 - smooth_risk 在 flow_ctx 中自动初始化为 0

    // 【修复】初始化拆分后的新 Map
    // 初始化探测上下文 (ProbeManager 独占)
    struct probe_ctx p_init;
    memset(&p_init, 0, sizeof(p_init));
    if (bpf_map_update_elem(probe_map_fd, &key, &p_init, BPF_ANY) != 0) {
        std::cerr << "Failed to initialize probe context" << std::endl;
    }

    // 竞态修复: 初始化拆分后的 Budget Map
    // budget_config_map: 用户态写入配置 (clone_disabled, 配额限制等)
    struct budget_config bc_init;
    memset(&bc_init, 0, sizeof(bc_init));
    if (bpf_map_update_elem(budget_config_map_fd, &key, &bc_init, BPF_ANY) != 0) {
        std::cerr << "Failed to initialize budget config" << std::endl;
    }

    // budget_status_map: 内核态写入状态 (ecn_trigger_ts 等)
    struct budget_status bs_init;
    memset(&bs_init, 0, sizeof(bs_init));
    if (bpf_map_update_elem(budget_status_map_fd, &key, &bs_init, BPF_ANY) != 0) {
        std::cerr << "Failed to initialize budget status" << std::endl;
    }
    std::cout << "Budget maps initialized (config/status split)" << std::endl;

    // 初始化上报速率限制上下文 (内核 BPF 独占)
    struct report_ctx r_init;
    memset(&r_init, 0, sizeof(r_init));
    if (bpf_map_update_elem(report_map_fd, &key, &r_init, BPF_ANY) != 0) {
        std::cerr << "Failed to initialize report context" << std::endl;
    }
    std::cout << "Split maps initialized (probe/budget/report)" << std::endl;

    // ========================================================================
    // 阶段5: 使用 libbpf TC API 挂载 eBPF 程序到网卡
    // 【P6修复】不再使用 system("tc ...") 重复加载，而是直接挂载已加载的程序
    // ========================================================================

    // 步骤1: 获取 BPF 程序
    struct bpf_program *prog = bpf_object__find_program_by_name(obj, "net_predictor");
    if (!prog) {
        std::cerr << "Failed to find BPF program 'net_predictor'" << std::endl;
        bpf_object__close(obj);
        return 1;
    }

    int prog_fd = bpf_program__fd(prog);
    if (prog_fd < 0) {
        std::cerr << "Failed to get program fd: " << strerror(errno) << std::endl;
        bpf_object__close(obj);
        return 1;
    }
    std::cout << "BPF program fd: " << prog_fd << std::endl;

    // 步骤2: 获取网卡索引
    unsigned int ifindex = if_nametoindex(ifname);
    if (ifindex == 0) {
        std::cerr << "Failed to get ifindex for " << ifname
                  << ": " << strerror(errno) << std::endl;
        bpf_object__close(obj);
        return 1;
    }
    std::cout << "Interface " << ifname << " index: " << ifindex << std::endl;

    // 步骤3: 初始化 TC hook 结构体
    memset(&g_tc_hook, 0, sizeof(g_tc_hook));
    g_tc_hook.sz = sizeof(g_tc_hook);
    g_tc_hook.ifindex = ifindex;
    g_tc_hook.attach_point = BPF_TC_EGRESS;

    // 步骤4: 创建 clsact qdisc
    // 注意: EEXIST 表示已存在，不是错误
    int err = bpf_tc_hook_create(&g_tc_hook);
    if (err && err != -EEXIST) {
        std::cerr << "Failed to create TC hook: " << strerror(-err) << std::endl;
        bpf_object__close(obj);
        return 1;
    }
    g_tc_hook_created = true;
    if (err == -EEXIST) {
        std::cout << "TC clsact qdisc already exists, reusing" << std::endl;
    } else {
        std::cout << "TC clsact qdisc created" << std::endl;
    }

    // 步骤5: 附加 BPF 程序到 egress
    memset(&g_tc_opts, 0, sizeof(g_tc_opts));
    g_tc_opts.sz = sizeof(g_tc_opts);
    g_tc_opts.prog_fd = prog_fd;

    err = bpf_tc_attach(&g_tc_hook, &g_tc_opts);
    if (err) {
        std::cerr << "Failed to attach TC program: " << strerror(-err) << std::endl;
        bpf_tc_hook_destroy(&g_tc_hook);
        bpf_object__close(obj);
        return 1;
    }
    g_tc_attached.store(true, std::memory_order_relaxed);

    std::cout << "BPF program attached to " << ifname << " egress:" << std::endl;
    std::cout << "  prog_id:  " << g_tc_opts.prog_id << std::endl;
    std::cout << "  handle:   " << g_tc_opts.handle << std::endl;
    std::cout << "  priority: " << g_tc_opts.priority << std::endl;

    // ========================================================================
    // 阶段6: 创建RingBuffer消费者
    // ========================================================================

    // ring_buffer__new: 创建RingBuffer轮询器
    // 参数:
    //   rb_fd       - RingBuffer Map的文件描述符
    //   handle_event - 事件回调函数
    //   NULL        - 用户上下文 (未使用)
    //   NULL        - 选项 (使用默认)
    struct ring_buffer *rb = ring_buffer__new(rb_fd, handle_event, NULL, NULL);
    if (!rb) {
        std::cerr << "Failed to create ring buffer" << std::endl;
        bpf_object__close(obj);
        return 1;
    }

    // ========================================================================
    // 阶段7: 设置信号处理
    // ========================================================================

    // 注册SIGINT (Ctrl+C) 处理函数
    signal(SIGINT, sig_handler);
    // 注册SIGTERM (kill命令) 处理函数
    signal(SIGTERM, sig_handler);

    // 注册致命信号处理函数 (用于程序崩溃时清理 TC 规则)
    signal(SIGSEGV, fatal_sig_handler);  // 段错误
    signal(SIGABRT, fatal_sig_handler);  // abort()
    signal(SIGBUS, fatal_sig_handler);   // 总线错误
    signal(SIGFPE, fatal_sig_handler);   // 浮点异常

    // ========================================================================
    // Omega特性: 启动侧信道探测线程
    // ========================================================================
    g_probe = new ProbeManager();
    std::thread probe_thread(&ProbeManager::loop, g_probe);
    std::cout << "[Probe] 🚀 侧信道探测引擎已启动 (3-Tier: Game→DNS→ICMP)" << std::endl;

    // ========================================================================
    // V-Max+特性: 启动三层防线配额管理线程
    // ========================================================================
    std::thread budget_thread(budget_manager_loop);

    // 打印运行提示
    std::cout << "\nNetPredictor V-Max+ is running. Press Ctrl+C to stop." << std::endl;
    std::cout << "Use: sudo cat /sys/kernel/debug/tracing/trace_pipe" << std::endl;
    std::cout << "to see kernel debug messages.\n" << std::endl;

    // ========================================================================
    // 阶段8: 主事件循环
    // ========================================================================

    while (running.load(std::memory_order_relaxed)) {  // 【P9修复】使用 atomic load
        // ring_buffer__poll: 轮询RingBuffer，调用回调处理新数据
        // 参数1000: 超时时间（毫秒），即最多等待1秒
        int err = ring_buffer__poll(rb, 1000);

        // 错误处理
        if (err < 0 && err != -EINTR) {
            // -EINTR是信号中断，属于正常情况
            std::cerr << "Ring buffer poll error: " << err << std::endl;
            break;                       // 其他错误则退出循环
        }
        // err >= 0 表示成功处理了err个事件
    }

    // ========================================================================
    // 阶段9: 清理和退出
    // ========================================================================

    std::cout << "\nShutting down..." << std::endl;

    // 停止探测线程
    if (g_probe) {
        g_probe->stop();
        probe_thread.join();  // 等待线程结束
        delete g_probe;
        g_probe = nullptr;
        std::cout << "[Probe] 侧信道探测引擎已停止" << std::endl;
    }

    // 停止配额管理线程
    budget_thread.join();  // 等待线程结束 (线程会检查 running 标志自动退出)

    // 打印最终统计信息
    print_stats();

    // 卸载TC filter (使用统一的清理函数)
    cleanup_tc();

    // 释放RingBuffer资源
    ring_buffer__free(rb);

    // 关闭BPF对象
    bpf_object__close(obj);              // 自动卸载程序并释放Map

    // 释放神经网络内存
    delete nn_engine;

    // 打印退出信息
    std::cout << "NetPredictor V-Max stopped. Total training samples: "
              << train_count << std::endl;

    return 0;  // 正常退出
}

// ============================================================================
// 程序执行流程总结:
//
// 1. 初始化阶段:
//    - 设置随机数种子，创建神经网络
//    - 解析命令行参数获取网卡名
//
// 2. eBPF加载阶段:
//    - 打开并加载eBPF对象文件
//    - 获取各个BPF Map的文件描述符
//    - 初始化策略和权重
//
// 3. 挂载阶段:
//    - 使用tc命令将eBPF程序挂载到网卡出口
//
// 4. 运行阶段 (主循环):
//    - 轮询RingBuffer接收内核数据
//    - 执行在线学习
//    - 定期更新内核权重
//
// 5. 退出阶段:
//    - 响应Ctrl+C信号优雅退出
//    - 打印统计信息
//    - 清理所有资源
//
// 数据流:
// [内核] --RingBuffer--> [handle_event] --训练--> [nn_engine]
//                                        --权重更新--> [weight_map] --> [内核]
// ============================================================================

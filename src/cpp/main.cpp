/*
 * main.cpp - NetPredictor 用户态控制程序
 *
 * 本文件是 NetPredictor 系统的"大脑"，运行在用户空间，负责：
 *   - 接收内核态 eBPF 程序通过 RingBuffer 发送的训练样本
 *   - 执行神经网络的在线学习（Online Learning）
 *   - 将更新后的权重同步回内核
 *   - 管理侧信道探测（ProbeManager）
 *   - 控制三层防线的配额分配
 *
 * 系统架构概览：
 *
 *   ┌─────────────────────────────────────────────────────────────────────┐
 *   │                        用户态（本文件）                              │
 *   │  ┌─────────────┐  ┌─────────────┐  ┌─────────────┐  ┌───────────┐  │
 *   │  │ TinyNN      │  │ ProbeManager│  │ ReplayBuffer│  │ Dashboard │  │
 *   │  │ 神经网络    │  │ 侧信道探测  │  │ 经验回放    │  │ 实时监控  │  │
 *   │  └──────┬──────┘  └──────┬──────┘  └──────┬──────┘  └───────────┘  │
 *   │         │                │                │                         │
 *   │         ▼                ▼                ▼                         │
 *   │  ┌─────────────────────────────────────────────────────────────┐   │
 *   │  │                    BPF Map 接口层                            │   │
 *   │  │  weight_map  probe_map  budget_config_map  stats_map  ...   │   │
 *   │  └─────────────────────────────────────────────────────────────┘   │
 *   └─────────────────────────────────────────────────────────────────────┘
 *                                    │
 *                                    │ bpf_map_update_elem / bpf_map_lookup_elem
 *                                    ▼
 *   ┌─────────────────────────────────────────────────────────────────────┐
 *   │                        内核态（core.bpf.c）                          │
 *   │  ┌─────────────┐  ┌─────────────┐  ┌─────────────┐                  │
 *   │  │ 特征提取    │  │ 神经网络    │  │ 动作执行    │                  │
 *   │  │ 三线EMA     │→ │ 定点数推理  │→ │ QoS/克隆    │                  │
 *   │  └─────────────┘  └─────────────┘  └─────────────┘                  │
 *   └─────────────────────────────────────────────────────────────────────┘
 *
 * 核心数据流：
 *
 *   1. 训练数据流（内核 → 用户态）：
 *      内核检测到丢包/异常 → RingBuffer → enqueue_train_event()/trainer_loop() → TinyNN.train()
 *
 *   2. 权重同步流（用户态 → 内核）：
 *      TinyNN.export_weights() → ModelPublisher → inactive weight slot → model_state_map
 *
 *   3. 探测数据流（用户态 → 内核）：
 *      ProbeManager.loop() → probe_map → 内核读取全局拥塞态势
 *
 * 运行方式：
 *   sudo ./netpredictor [网卡名]
 *   例如：sudo ./netpredictor eth0
 *
 * 许可证: GNU Affero General Public License v3.0 或更高版本
 */

/* --------------------------------------------------------------------------
 * 标准库头文件
 * -------------------------------------------------------------------------- */

#include <iostream>        /* C++ 标准输入输出流，提供 std::cout, std::cerr */
#include <cstring>         /* C 字符串操作，提供 memset, memcpy 等 */
#include <cstdlib>         /* C 标准库工具，提供 rand(), srand() */
#include <ctime>           /* C 时间库，提供 time() 用于随机数种子 */
#include <unistd.h>        /* POSIX 操作系统 API，提供 sleep(), getpid() */
#include <signal.h>        /* POSIX 信号处理，提供 signal(), SIGINT 等 */
#include <arpa/inet.h>     /* 网络地址转换，提供 inet_ntop() */
#include <sys/socket.h>    /* Socket API，用于 TCP/ICMP 探测 */
#include <netinet/in.h>    /* 网络地址结构定义 */
#include <netinet/ip_icmp.h> /* ICMP 协议头定义 */
#include <thread>          /* C++11 线程库，用于后台探测线程 */
#include <atomic>          /* 原子操作，用于线程安全的共享变量 */
#include <mutex>           /* 互斥锁，用于保护共享数据结构 */
#include <chrono>          /* 高精度计时，用于 RTT 测量 */
#include <vector>          /* 动态数组容器 */
#include <array>           /* 固定容量 SPSC 训练队列 */
#include <memory>          /* 智能指针，提供 std::unique_ptr 自动资源管理 */
#include <list>            /* 双向链表容器，迭代器在插入时保持稳定 */
#include <string>          /* 字符串类 */
#include <iomanip>         /* 格式化输出，提供 setw, setprecision 等 */
#include <fstream>         /* 文件流，提供 ofstream 用于 CSV 输出 */
#include <cmath>           /* 数学函数，提供 abs, min, max 等 */
#include <net/if.h>        /* 网卡接口，提供 if_nametoindex() */
#include <filesystem>      /* 实验日志目录创建 */

/* --------------------------------------------------------------------------
 * libbpf 库头文件
 *
 * libbpf 是 Linux 官方提供的 eBPF 用户态库，用于加载、管理和与 eBPF 程序交互。
 * 相比传统的 bcc 工具链，libbpf 具有更好的性能和可移植性（CO-RE 技术）。
 * -------------------------------------------------------------------------- */

#include <bpf/libbpf.h>    /* libbpf 主头文件，提供 bpf_object 相关函数 */
#include <bpf/bpf.h>       /* BPF 系统调用封装，提供 Map 读写函数 */

/* --------------------------------------------------------------------------
 * 项目头文件
 * -------------------------------------------------------------------------- */

#include "../common.h"     /* 共享数据结构：control_policy, model_weights 等 */
#include "TinyNN.h"        /* 轻量级神经网络：用户态训练和权重导出 */
#include "Dashboard.h"     /* 实时监控仪表盘：类似 htop 的终端界面 */
#include "AdaptiveGating.h" /* 自适应门控控制器：区分系统性盲区与随机噪声 */
#include "ConfusionMatrixController.h"
#include "BpfStats.h" /* 混淆矩阵动态控制器：基于 TP/FP/FN/TN 调整阈值 */
#include "ModelPublisher.h" /* 双缓冲模型权重发布器 */

/* --------------------------------------------------------------------------
 * 全局变量声明
 *
 * 使用全局变量是为了在信号处理函数中能够访问这些资源，实现优雅退出。
 * 所有需要跨线程访问的变量都使用 std::atomic 保证线程安全。
 * -------------------------------------------------------------------------- */

/* 程序运行控制标志 */
static std::atomic<bool> running{true};
static_assert(std::atomic<bool>::is_always_lock_free,
              "atomic<bool> must be lock-free for signal handler safety");

/* 调试模式标志（--debug 启用）*/
static bool g_debug_mode = false;

/* 网卡和 TC 挂载状态 */
static char g_ifname[64] = {0};
static std::atomic<bool> g_tc_attached{false};

/* TC Hook 全局状态（用于 libbpf TC API）*/
static struct bpf_tc_hook g_tc_hook = {};
static struct bpf_tc_opts g_tc_opts = {};
static bool g_tc_hook_created = false;

/* 神经网络实例（延迟初始化，等待随机数种子设置后创建）*/
static std::unique_ptr<TinyNN> nn_engine;
static std::unique_ptr<ModelPublisher> g_model_publisher;

/* 权重文件持久化路径 */
static const char* WEIGHT_FILE_PATH = "/var/netpredictor/weights.bin";

/* BPF Map 文件描述符（-1 表示未初始化）*/
static int weight_map_fd = -1;        /* 带锁双槽权重 Map */
static int model_state_map_fd = -1;   /* 带锁 active slot / generation */
static int policy_map_fd = -1;        /* 策略 Map，用于更新采样率等配置 */
static int stats_map_fd = -1;         /* 统计 Map，用于读取内核统计数据 */

/* 训练状态 */
static std::atomic<int> train_count{0}; /* 累计训练样本计数器（训练线程写，主线程读）*/
static std::atomic<uint64_t> model_publish_attempts{0}; /* 权重发布尝试次数 */
static std::atomic<uint64_t> model_publish_count{0}; /* 成功发布次数 */
static std::atomic<uint64_t> model_publish_failures{0}; /* 权重双缓冲发布失败次数 */

/* 验证实验开关。默认值保持线上运行行为不变。 */
static bool g_ai_enabled = true;
static bool g_online_training_enabled = true;
static int g_publish_interval = 50;
static std::string g_log_dir = "./logs";

/* 热身模式相关变量 */
static std::atomic<bool> warmup_mode{true}; /* 是否处于热身模式（训练线程可切换）*/
static int warmup_update_interval = 10; /* 热身期间权重更新频率（更频繁）*/

/* 拆分后的 BPF Map 文件描述符（控制面与数据面分离设计）*/
static int probe_map_fd = -1;         /* 探测上下文 Map（ProbeManager 独占写入）*/
static int report_map_fd = -1;        /* 上报速率限制 Map（内核 BPF 独占写入）*/
static int global_map_fd = -1;        /* 废弃，保留用于向后兼容 */
static int budget_config_map_fd = -1; /* 预算配置 Map（用户态写 → 内核态读）*/
static int budget_status_map_fd = -1; /* 预算状态 Map（内核态写 → 用户态读）*/
static int dynamic_ctrl_map_fd = -1;  /* 动态控制 Map（用户态写 → 内核态读）*/

/* 三层防线相关状态 */
static int clone_budget_percpu_fd = -1;           /* Per-CPU 克隆配额 Map */
static std::atomic<uint64_t> global_retrans_count{0};  /* 全局重传计数 */
static std::atomic<uint64_t> last_retrans_check_ts{0}; /* 上次检查时间戳 */
static std::atomic<uint64_t> gating_miss_count{0};     /* 门控误判计数 */
static std::atomic<bool> g_ingestion_done{false};       /* RingBuffer 主循环已停止 */
static std::mutex g_adaptive_gating_mutex;              /* 保护跨线程 AdaptiveGating 状态 */

/* Dashboard 仪表盘实例 */
static std::unique_ptr<Dashboard> g_dashboard;

/* CSV 日志文件流 */
static std::ofstream g_csv_file;

/* 实验阶段切换请求标志（信号安全）*/
static std::atomic<int> phase_change_request{0};

/*
 * 自适应门控控制器
 *
 * 替代原来的硬编码参数，实现智能的门控误判处理：
 *   - 每流独立的能量计数器，避免跨流污染
 *   - 基于误判率反馈的自适应阈值调整
 *   - 基于时间聚集度的自适应衰减周期
 *   - 三阶段冷启动策略（静默 → 观察 → 自适应）
 */
static std::unique_ptr<AdaptiveGating::AdaptiveGatingController> g_adaptive_gating;

/*
 * 混淆矩阵动态控制器
 *
 * 利用内核态统计的 TP/FP/FN/TN 四象限数据，综合调整：
 *   - 决策阈值（dead_zone）：控制内核态触发灵敏度
 *   - 采样策略（sample_boost）：控制用户态训练数据平衡
 */
static std::unique_ptr<ConfusionMatrixController> g_cm_controller;

/* --------------------------------------------------------------------------
 * 探测目标结构
 *
 * 用于侧信道探测的目标信息，包含 IP 地址、端口、类型和动态基准线。
 * -------------------------------------------------------------------------- */
struct ProbeTarget {
    std::string ip;           /* 目标 IP 地址 */
    int port;                 /* 目标端口 */
    bool is_fallback;         /* true=公共参考点, false=业务目标 */
    int baseline_rtt_us;      /* 动态基准线（微秒），用于去偏置计算 */
};

/* --------------------------------------------------------------------------
 * 智能探测管理器（ProbeManager）
 *
 * 本类实现了侧信道探测机制，为 UDP 流提供间接的网络拥塞感知能力。
 *
 * 设计背景：
 *   UDP 协议没有 ACK 反馈机制，无法直接感知丢包。但网络拥塞会同时影响
 *   TCP 和 UDP 流量。通过主动发送 TCP/ICMP 探测包，可以间接获取网络
 *   拥塞信息，作为 UDP 流预测的"软标签"。
 *
 * 三级分层探测策略：
 *
 *   Tier 1（同源探测）：探测 UDP 流的目标服务器
 *     - 路径重合度 100%，最准确
 *     - 但目标服务器可能封锁 TCP 端口
 *
 *   Tier 2（公网参考点）：探测阿里 DNS、114 DNS 等公共服务
 *     - 路径部分重合，准确度中等
 *     - 可用性高，作为备用方案
 *
 *   Tier 3（全网报警）：所有探测目标都失败
 *     - 说明本地网络可能存在严重问题
 *     - 将拥塞指数设为最大值
 *
 * 动态基准线校准（De-biasing）：
 *   不同探测目标的 RTT 绝对值差异很大（如阿里 DNS 10ms，美国服务器 200ms）。
 *   为了提取通用的"排队增量"特征，使用差分算法：
 *     Δ = RTT_current - RTT_baseline
 *   基准线会缓慢上升以适应网络变化，快速下降以捕捉改善。
 *
 * 多协议交叉验证：
 *   同时发送 TCP Connect 和 ICMP Echo 双通道探测：
 *   - ICMP 通常与 UDP 共享同一 QoS 队列，更能反映 UDP 链路状态
 *   - 计算置信度：confidence = 100 × (1 - |tcp_rtt - icmp_rtt| / baseline)
 *   - 当两者差异过大时，降低训练权重
 * -------------------------------------------------------------------------- */
class ProbeManager {
private:
    std::list<ProbeTarget> targets;       /* 探测目标列表（使用 list 保证迭代器稳定性）*/
    std::mutex targets_mutex;             /* 保护 targets 的互斥锁 */
    std::list<ProbeTarget>::iterator current_it;  /* 当前探测目标迭代器 */
    bool current_it_valid = false;        /* 迭代器是否有效 */
    int fail_count = 0;                   /* 连续失败计数 */
    std::atomic<int> global_congestion_index{0};  /* 全局拥塞指数（0-100）*/
    std::atomic<bool> should_stop{false}; /* 停止标志 */

    /* 多协议交叉验证字段 */
    std::atomic<int> last_tcp_rtt_us{0};  /* 最近一次 TCP 探测 RTT */
    std::atomic<int> last_icmp_rtt_us{0}; /* 最近一次 ICMP 探测 RTT */
    std::atomic<int> confidence_score{50};/* 置信度（0-100）*/

    /* 标签时效性字段 */
    std::atomic<uint64_t> last_probe_time_us{0};  /* 上次探测完成时间（微秒）*/

    /*
     * compute_icmp_checksum - 计算 ICMP 校验和
     *
     * ICMP 协议要求发送方计算并填充校验和字段。校验和算法是将数据
     * 按 16 位分组求和，然后取反。这是 RFC 792 规定的标准算法。
     */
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
    /*
     * 构造函数 - 初始化默认的备用公网目标（Tier 2）
     *
     * 这些公共 DNS 服务器具有高可用性，作为业务目标不可达时的备用探测点。
     */
    ProbeManager() {
        targets.push_back({"223.5.5.5", 80, true, 999999});      /* 阿里 DNS */
        targets.push_back({"114.114.114.114", 80, true, 999999}); /* 114 DNS */
        targets.push_back({"1.1.1.1", 80, true, 999999});         /* Cloudflare */
        current_it = targets.begin();
        current_it_valid = true;
    }

    void stop() { should_stop = true; }

    /*
     * set_primary_target - 动态插入高优先级探测目标
     *
     * 当检测到 UDP 流量时，将其目标 IP 设为首选探测目标（Tier 1）。
     * 这样可以获得与 UDP 流完全相同路径的拥塞信息。
     */
    void set_primary_target(const char* ip_str) {
        std::lock_guard<std::mutex> lock(targets_mutex);

        /* 检查是否已经是首选目标 */
        if (!targets.empty() && targets.front().ip == ip_str && !targets.front().is_fallback) {
            return;
        }
        /* 插入到队首，list 的 push_front 不会使现有迭代器失效 */
        targets.push_front({ip_str, 80, false, 999999});
        current_it = targets.begin();
        current_it_valid = true;
        fail_count = 0;
    }

    int get_congestion_index() const {
        return global_congestion_index.load();
    }

    int get_confidence() const {
        return confidence_score.load();
    }

    /*
     * get_label_freshness - 获取标签时效性因子
     *
     * 基于指数衰减模型计算探测结果的"新鲜度"。探测完成后时间越久，
     * 结果越可能已过时。时间常数 τ 设为探测间隔，使得一个周期后
     * 新鲜度衰减到约 37%。
     *
     * 返回值：[0.0, 1.0]，1.0 表示刚探测完，0.0 表示极度陈旧
     */
    float get_label_freshness() const {
        using namespace std::chrono;
        auto now_us = duration_cast<microseconds>(
            steady_clock::now().time_since_epoch()).count();
        uint64_t probe_time = last_probe_time_us.load();

        /* 首次调用时探测尚未完成，返回低新鲜度 */
        if (probe_time == 0) return 0.1f;

        float elapsed_ms = (float)(now_us - probe_time) / 1000.0f;
        if (elapsed_ms < 0) elapsed_ms = 0;

        /* 指数衰减：τ = PROBE_INTERVAL_MS */
        return expf(-elapsed_ms / (float)PROBE_INTERVAL_MS);
    }

    /*
     * probe_icmp - ICMP Echo 探测（需要 root 权限）
     *
     * 发送 ICMP Echo Request 并等待 Echo Reply，测量往返时延。
     * ICMP 探测通常与 UDP 共享同一 QoS 队列，比 TCP 更能反映 UDP 链路状态。
     *
     * 返回值：RTT（微秒），失败返回 -1
     */
    int probe_icmp(const char* ip) {
        int sock = socket(AF_INET, SOCK_RAW, IPPROTO_ICMP);
        if (sock < 0) return -1;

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

    /*
     * compute_confidence - 计算探测置信度（多协议交叉验证）
     *
     * 通过比较 TCP 和 ICMP 两种探测的 RTT 差异来评估数据可靠性。
     * 差异越小说明网络状态越稳定，置信度越高。
     */
    void compute_confidence() {
        int tcp_rtt = last_tcp_rtt_us.load();
        int icmp_rtt = last_icmp_rtt_us.load();

        if (tcp_rtt <= 0 || icmp_rtt <= 0) {
            confidence_score = 50;  /* 数据不足，中等置信度 */
            return;
        }

        float diff = std::abs((float)tcp_rtt - (float)icmp_rtt);
        float baseline = (tcp_rtt + icmp_rtt) / 2.0f;
        if (baseline <= 0) {
            confidence_score = 50;
            return;
        }

        /* 差异越小，置信度越高 */
        float ratio = diff / baseline;
        if (ratio > 1.0f) ratio = 1.0f;
        int conf = (int)(100.0f * (1.0f - ratio));
        if (conf < 0) conf = 0;
        if (conf > 100) conf = 100;
        confidence_score = conf;
    }

    /*
     * update_kernel_map - 将探测结果同步到内核 Map
     *
     * 内核态的 UDP 流可以读取此 Map 获取全局拥塞态势。
     */
    void update_kernel_map() {
        if (probe_map_fd < 0) return;

        struct probe_ctx p_ctx;
        memset(&p_ctx, 0, sizeof(p_ctx));
        int tcp_rtt_us = last_tcp_rtt_us.load();
        int icmp_rtt_us = last_icmp_rtt_us.load();
        int probe_rtt_us = 0;
        int baseline_rtt_us = 0;

        if (tcp_rtt_us > 0 && icmp_rtt_us > 0) {
            probe_rtt_us = (tcp_rtt_us * 40 + icmp_rtt_us * 60) / 100;
        } else if (icmp_rtt_us > 0) {
            probe_rtt_us = icmp_rtt_us;
        } else if (tcp_rtt_us > 0) {
            probe_rtt_us = tcp_rtt_us;
        }

        {
            std::lock_guard<std::mutex> lock(targets_mutex);
            if (!targets.empty() && current_it_valid) {
                p_ctx.probe_tier = (current_it_valid && !current_it->is_fallback) ? 1 : 2;
                baseline_rtt_us = current_it->baseline_rtt_us;
            }
        }

        p_ctx.congestion_level = global_congestion_index.load();
        p_ctx.probe_rtt_us = probe_rtt_us > 0 ? (unsigned int)probe_rtt_us : 0;
        p_ctx.baseline_rtt_us = baseline_rtt_us > 0 ? (unsigned int)baseline_rtt_us : 0;
        p_ctx.tcp_rtt_us = tcp_rtt_us > 0 ? (unsigned int)tcp_rtt_us : 0;
        p_ctx.icmp_rtt_us = icmp_rtt_us > 0 ? (unsigned int)icmp_rtt_us : 0;
        p_ctx.confidence_pct = (unsigned char)confidence_score.load();
        p_ctx.last_update = std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count();

        int key = 0;
        bpf_map_update_elem(probe_map_fd, &key, &p_ctx, BPF_ANY);
    }

    /*
     * loop - 探测工作循环（在独立线程中运行）
     *
     * 周期性执行 TCP Connect 和 ICMP Echo 双通道探测，计算拥塞指数。
     * 使用 list + 迭代器设计，保证在动态插入目标时迭代器不失效。
     */
    void loop() {
        while (running.load(std::memory_order_relaxed) && !should_stop) {
            ProbeTarget current_target;
            bool has_target = false;
            std::list<ProbeTarget>::iterator probe_it;

            {
                std::lock_guard<std::mutex> lock(targets_mutex);
                if (!targets.empty() && current_it_valid) {
                    probe_it = current_it;
                    current_target = *current_it;  /* 深拷贝用于锁外操作 */
                    has_target = true;
                }
            }  /* 锁在这里释放 */

            if (!has_target) {
                usleep(PROBE_INTERVAL_MS * 1000);
                continue;
            }

            /* 以下网络操作在锁外执行，避免阻塞其他线程 */

            /* 阶段1: TCP Connect 探测 */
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

            /* 阶段2: ICMP Echo 探测 */
            int icmp_rtt_us = probe_icmp(current_target.ip.c_str());

            /* 阶段3: 更新状态并计算置信度 */
            if (tcp_rtt_us > 0) last_tcp_rtt_us = tcp_rtt_us;
            if (icmp_rtt_us > 0) last_icmp_rtt_us = icmp_rtt_us;
            compute_confidence();

            /* 阶段4: 计算拥塞指数（需要再次加锁更新 targets）*/
            {
                std::lock_guard<std::mutex> lock(targets_mutex);
                ProbeTarget& t = *probe_it;

                if (tcp_rtt_us < 0 && icmp_rtt_us < 0) {
                    /* 探测失败，尝试降级到下一个目标 */
                    fail_count++;
                    if (fail_count >= PROBE_FAIL_THRESHOLD) {
                        auto next_it = std::next(current_it);
                        if (next_it != targets.end()) {
                            current_it = next_it;
                            fail_count = 0;
                        } else {
                            /* 所有目标失败（Tier 3），拉满拥塞指数 */
                            global_congestion_index = 100;
                            current_it = targets.begin();
                        }
                    }
                    global_congestion_index = 100;
                } else {
                    fail_count = 0;

                    /* ICMP 权重 60%, TCP 权重 40%（ICMP 更接近 UDP 路径）*/
                    int rtt_us = 0;
                    if (tcp_rtt_us > 0 && icmp_rtt_us > 0) {
                        rtt_us = (tcp_rtt_us * 40 + icmp_rtt_us * 60) / 100;
                    } else if (icmp_rtt_us > 0) {
                        rtt_us = icmp_rtt_us;
                    } else {
                        rtt_us = tcp_rtt_us;
                    }

                    /* 基准线校准（De-biasing）*/
                    if (rtt_us < t.baseline_rtt_us) {
                        t.baseline_rtt_us = rtt_us;  /* 快速下降 */
                    } else {
                        t.baseline_rtt_us += 5;      /* 缓慢上升 */
                    }

                    /* 计算拥塞指数：排队增量 / 最大增量 × 100 */
                    int delta = rtt_us - t.baseline_rtt_us;
                    if (delta < 0) delta = 0;

                    int risk = (delta * 100) / DELTA_MAX_US;
                    if (risk > 100) risk = 100;
                    global_congestion_index = risk;
                }
            }  /* 锁在这里释放 */

            /* 更新探测完成时间戳（用于标签时效性计算）*/
            using namespace std::chrono;
            last_probe_time_us = duration_cast<microseconds>(
                steady_clock::now().time_since_epoch()).count();

            update_kernel_map();
            usleep(PROBE_INTERVAL_MS * 1000);
        }
    }
};

/* 全局探测管理器实例 */
static std::unique_ptr<ProbeManager> g_probe;


/* --------------------------------------------------------------------------
 * 经验回放缓冲区（Experience Replay Buffer）
 *
 * 本类实现了深度强化学习中的经验回放机制，用于解决在线学习的
 * "灾难性遗忘"（Catastrophic Forgetting）问题。
 *
 * 设计背景：
 *   纯在线 SGD 没有任何缓冲机制。如果网络环境突变（如从正常突然变成
 *   高丢包），连续的相关样本会导致权重快速偏移，模型"忘记"之前学到的知识。
 *
 * 核心机制：
 *
 *   1. 环形缓冲区存储
 *      使用固定大小的环形缓冲区存储历史样本，新样本覆盖最旧的样本。
 *      这样可以保留一定时间窗口内的训练数据。
 *
 *   2. 分层存储
 *      为丢包样本（稀有事件）保留独立的槽位。因为丢包事件通常只占
 *      总样本的 1-5%，如果不特殊处理，很容易被正常样本"淹没"。
 *
 *   3. 重要性采样（Importance Sampling）
 *      训练时以更高的概率抽取丢包样本，使模型能够充分学习这些稀有事件。
 *      采样概率根据当前丢包率动态调整，目标是使丢包样本在训练中
 *      出现的频率达到约 35%。
 *
 * 科学依据：
 *   这是 DeepMind DQN 论文中的经典机制，在强化学习领域已被广泛验证。
 * -------------------------------------------------------------------------- */

/* 经验回放样本结构 */
struct ReplaySample {
    float features[INPUT_DIM];  /* 7 维特征 */
    float target;               /* 训练目标值 */
};

/* 经验回放缓冲区类 */
class ReplayBuffer {
    /*
     * 容量配置
     *
     * 主缓冲区 512 个样本，丢包样本槽位 128 个。
     * 73 参数模型需要约 500+ 样本保证泛化能力。
     * 内存代价极小：640 × 32 bytes ≈ 20 KB。
     */
    static constexpr size_t CAPACITY = 512;      /* 主缓冲区容量 */
    static constexpr size_t POS_SLOTS = 128;     /* 丢包样本槽位 */

    ReplaySample buffer[CAPACITY];               /* 主缓冲区 */
    ReplaySample pos_buffer[POS_SLOTS];          /* 丢包样本缓冲区 */
    size_t head = 0;                             /* 主缓冲区写入位置 */
    size_t pos_head = 0;                         /* 丢包缓冲区写入位置 */
    size_t count = 0;                            /* 主缓冲区当前样本数 */
    size_t pos_count = 0;                        /* 丢包缓冲区当前样本数 */

    /*
     * 动态采样调整因子（基于模型性能指标）
     *
     * 使用增量计算而非累积值，反映最近一段时间的模型性能。
     * 精确率低（误判多）→ boost_factor < 1.0 → 减少正样本采样
     * 召回率低（漏报多）→ boost_factor > 1.0 → 增加正样本采样
     */
    std::atomic<float> pos_boost_factor{1.0f};   /* 正样本采样权重因子；主线程更新，训练线程读取 */
    uint64_t last_tp = 0, last_fp = 0, last_fn = 0;  /* 上次统计快照 */

public:
    /*
     * update_boost_factor - 根据增量性能指标动态调整采样比例
     *
     * 参数：
     *   tp, fp, fn: 累积的混淆矩阵值
     *
     * 使用增量计算：delta_xx = current_xx - last_xx
     * 这样只反映最近 1 秒的模型表现，而非历史累积。
     *
     * 调整策略（基于 F1 分解）：
     *   1. 数据不足时（增量 < 10）→ 保持当前策略
     *   2. 精确率极低（< 5%）    → 优先降低敏感度
     *   3. 召回率极低（< 30%）   → 优先提高敏感度
     *   4. 精确率低（< 20%）     → 适度降低敏感度
     *   5. 其他                  → 平衡
     */
    void update_boost_factor(uint64_t tp, uint64_t fp, uint64_t fn) {
        /* 计算增量（最近一个周期的统计）*/
        /* 检测计数器重置（重启/BPF 重新加载）：累积值变小说明被重置了 */
        uint64_t delta_tp = (tp >= last_tp) ? (tp - last_tp) : tp;
        uint64_t delta_fp = (fp >= last_fp) ? (fp - last_fp) : fp;
        uint64_t delta_fn = (fn >= last_fn) ? (fn - last_fn) : fn;

        /* 更新快照 */
        last_tp = tp;
        last_fp = fp;
        last_fn = fn;

        /* 数据不足时保持当前策略（避免噪声干扰）*/
        uint64_t total_predictions = delta_tp + delta_fp + delta_fn;
        if (total_predictions < 10) {
            return;
        }

        /* 计算增量精确率和召回率 */
        float precision = (delta_tp + delta_fp > 0) ?
            (float)delta_tp / (delta_tp + delta_fp) : 0.5f;
        float recall = (delta_tp + delta_fn > 0) ?
            (float)delta_tp / (delta_tp + delta_fn) : 0.5f;

        /*
         * 调整策略：
         * 精确率优先原则 - 误判比漏报危害更大（会触发不必要的动作）
         */
        if (precision < 0.05f) {
            /* 精确率极低：无论召回率如何，都要降低敏感度 */
            pos_boost_factor.store(0.3f, std::memory_order_relaxed);
        } else if (precision < 0.20f) {
            /* 精确率低：适度降低敏感度 */
            pos_boost_factor.store((recall < 0.30f) ? 0.8f : 0.5f, std::memory_order_relaxed);
        } else if (recall < 0.30f) {
            /* 召回率极低：提高敏感度 */
            pos_boost_factor.store(2.0f, std::memory_order_relaxed);
        } else if (recall < 0.50f) {
            /* 召回率低：适度提高敏感度 */
            pos_boost_factor.store(1.5f, std::memory_order_relaxed);
        } else {
            /* 相对平衡 */
            pos_boost_factor.store(1.0f, std::memory_order_relaxed);
        }
    }

    float get_boost_factor() const { return pos_boost_factor.load(std::memory_order_relaxed); }
    /*
     * add - 添加样本到缓冲区
     *
     * 高风险/丢包样本（target > 50）会同时存入丢包缓冲区，
     * 为后续的重要性采样提供基础。
     */
    void add(const float* features, float target) {
        ReplaySample s;
        std::memcpy(s.features, features, sizeof(s.features));
        s.target = target;

        /* 高风险/丢包样本单独存储 */
        if (target > 50.0f) {
            pos_buffer[pos_head] = s;
            pos_head = (pos_head + 1) % POS_SLOTS;
            if (pos_count < POS_SLOTS) pos_count++;
        }

        /* 所有样本都进主缓冲区（环形覆盖）*/
        buffer[head] = s;
        head = (head + 1) % CAPACITY;
        if (count < CAPACITY) count++;
    }

    /*
     * sample - 自适应重要性采样
     *
     * 从缓冲区中采样指定数量的样本用于训练。解决类别不平衡问题：
     * 网络正常时丢包事件稀少，按原始比例采样会导致模型学不到丢包特征。
     *
     * -------------------------------------------------------------------------
     * 设计原理
     * -------------------------------------------------------------------------
     *
     * 采用"软目标"策略，根据正样本池饱和度动态调整采样强度：
     *
     *   饱和度 = pos_count / POS_SLOTS  （正样本池填充程度 0~1）
     *
     *   - 饱和度高：说明近期丢包频繁，正样本充足，可以积极采样
     *   - 饱和度低：说明丢包稀少，过度采样同一批样本会导致过拟合
     *
     * -------------------------------------------------------------------------
     * 采样概率计算
     * -------------------------------------------------------------------------
     *
     *   base_prob = TARGET_RATIO × (0.3 + 0.7 × 饱和度)
     *   sample_prob = clamp(base_prob, 5%, 50%)
     *
     * 示例（TARGET_RATIO = 35%）：
     *   饱和度 10%:  35% × (0.3 + 0.07) = 13%  ← 低丢包，温和采样
     *   饱和度 50%:  35% × (0.3 + 0.35) = 23%  ← 中等丢包
     *   饱和度 100%: 35% × (0.3 + 0.70) = 35%  ← 高丢包，达到目标
     *
     * -------------------------------------------------------------------------
     * 边界保护
     * -------------------------------------------------------------------------
     *
     *   - 下限 5%：保证正样本不被完全忽略
     *   - 上限 50%：保证负样本（正常流量）有足够学习机会
     */
    std::vector<ReplaySample> sample(size_t batch_size) {
        std::vector<ReplaySample> result;
        if (count < batch_size) return result;

        /* 自适应采样概率计算（结合饱和度 + 性能指标动态调整）*/
        int sample_prob = 0;
        if (pos_count > 0) {
            /* 正样本池饱和度：反映近期丢包频率 */
            float saturation = (float)pos_count / (float)POS_SLOTS;

            /* 基于饱和度的软目标：饱和度越高，采样越积极 */
            constexpr float TARGET_RATIO = 0.35f;
            constexpr float MIN_SCALE = 0.3f;   // 最低缩放因子（饱和度=0时）
            float base_prob = TARGET_RATIO * (MIN_SCALE + (1.0f - MIN_SCALE) * saturation);

            /* 应用动态 boost 因子（基于精确率/召回率）*/
            base_prob *= pos_boost_factor.load(std::memory_order_relaxed);

            /* 概率边界保护（boost 后仍需限制在合理范围）*/
            constexpr int MIN_PROB = 3;   // 下限：允许更低以应对严重误判
            constexpr int MAX_PROB = 60;  // 上限：允许更高以应对严重漏报
            sample_prob = std::clamp((int)(base_prob * 100.0f), MIN_PROB, MAX_PROB);
        }

        for (size_t i = 0; i < batch_size; i++) {
            if (pos_count > 0 && (rand() % 100) < sample_prob) {
                /* 正样本池：时间衰减采样，倾向较新样本 */
                size_t r1 = rand() % pos_count;
                size_t r2 = rand() % pos_count;
                size_t age = (r1 < r2) ? r1 : r2;
                result.push_back(pos_buffer[(pos_head - 1 - age + POS_SLOTS) % POS_SLOTS]);
            } else {
                /* 主缓冲区：时间衰减采样，倾向较新样本 */
                size_t r1 = rand() % count;
                size_t r2 = rand() % count;
                size_t age = (r1 < r2) ? r1 : r2;
                result.push_back(buffer[(head - 1 - age + CAPACITY) % CAPACITY]);
            }
        }
        return result;
    }

    size_t size() const { return count; }
    size_t positive_size() const { return pos_count; }
};

/*
 * 经验回放缓冲区（TCP/UDP 分离）
 *
 * 分离原因：TCP 使用真实 ACK 反馈作为标签，UDP 使用探测软标签。
 * 混合存储会导致 TCP 回放时采样到质量较低的 UDP 样本（跨协议污染）。
 */
static ReplayBuffer tcp_replay_buffer;
static ReplayBuffer udp_replay_buffer;

/* --------------------------------------------------------------------------
 * TC 清理函数
 *
 * 使用 libbpf TC API 清理挂载的 eBPF 程序，比 system() 调用更安全可靠。
 * 在正常退出和异常退出时都会被调用。
 * -------------------------------------------------------------------------- */
static void cleanup_tc() {
    /* 步骤1: 分离 BPF 程序 */
    if (g_tc_attached.load(std::memory_order_relaxed)) {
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

    /* 步骤2: 销毁 clsact qdisc */
    if (g_tc_hook_created) {
        int err = bpf_tc_hook_destroy(&g_tc_hook);
        if (err && err != -ENOENT) {
            std::cerr << "Warning: Failed to destroy TC hook: "
                      << strerror(-err) << std::endl;
        }
        g_tc_hook_created = false;
    }
}

/* atexit 处理函数（程序正常退出或 exit() 调用时触发）*/
static void atexit_handler() {
    cleanup_tc();
}

/* --------------------------------------------------------------------------
 * 信号处理函数
 *
 * 当用户按下 Ctrl+C 或发送 SIGTERM 时被调用，设置退出标志实现优雅退出。
 * -------------------------------------------------------------------------- */
void sig_handler(int sig) {
    running.store(false, std::memory_order_relaxed);
    if (g_csv_file.is_open()) {
        g_csv_file.close();
    }
}

/*
 * handle_phase_signal - 实验阶段切换信号处理函数
 *
 * 响应 SIGUSR1 信号，切换实验阶段（BASELINE -> TREATMENT -> RECOVERY）
 */
void handle_phase_signal(int sig) {
    phase_change_request.fetch_add(1, std::memory_order_relaxed);
}

/*
 * fatal_sig_handler - 致命信号处理函数
 *
 * 处理 SIGSEGV, SIGABRT, SIGBUS, SIGFPE 等致命信号。
 * 在程序崩溃时尝试清理 TC 规则，避免残留的 eBPF 程序影响网络。
 */
static void fatal_sig_handler(int sig) {
    if (g_tc_attached.load(std::memory_order_relaxed)) {
        struct bpf_tc_opts detach_opts = {};
        detach_opts.sz = sizeof(detach_opts);
        detach_opts.handle = g_tc_opts.handle;
        detach_opts.priority = g_tc_opts.priority;
        bpf_tc_detach(&g_tc_hook, &detach_opts);
    }

    /* 恢复默认信号处理并重新触发，让系统生成 core dump */
    signal(sig, SIG_DFL);
    raise(sig);
}

/* update_sample_rate - 更新采样率 */
static void update_sample_rate(int new_rate) {
    if (policy_map_fd < 0) return;

    int key = 0;
    struct control_policy policy;

    if (bpf_map_lookup_elem(policy_map_fd, &key, &policy) != 0) {
        return;
    }

    policy.sample_rate = new_rate;
    bpf_map_update_elem(policy_map_fd, &key, &policy, BPF_ANY);
}

/* finish_warmup - 完成热身，切换到正常模式 */
static void finish_warmup() {
    bool expected = true;
    if (!warmup_mode.compare_exchange_strong(expected, false, std::memory_order_acq_rel)) return;
    update_sample_rate(DEFAULT_SAMPLE_RATE);

    if (g_dashboard) {
        g_dashboard->warmup_mode = false;
        g_dashboard->warmup_progress = 100;
    }
}

/*
 * 用户态训练解耦
 *
 * RingBuffer poll 线程只负责复制样本到 SPSC 队列，TinyNN 训练在独立线程执行。
 * 高/低优先级使用独立队列，训练线程始终优先排空丢包样本。
 */
template <size_t Capacity>
class SpscTrainQueue {
    static_assert(Capacity >= 2, "SPSC queue needs at least two slots");
    std::array<struct train_sample, Capacity> slots_{};
    std::atomic<size_t> head_{0};
    std::atomic<size_t> tail_{0};

public:
    bool push(const struct train_sample& sample) {
        const size_t head = head_.load(std::memory_order_relaxed);
        const size_t next = (head + 1) % Capacity;
        if (next == tail_.load(std::memory_order_acquire)) return false;
        slots_[head] = sample;
        head_.store(next, std::memory_order_release);
        return true;
    }

    bool pop(struct train_sample& sample) {
        const size_t tail = tail_.load(std::memory_order_relaxed);
        if (tail == head_.load(std::memory_order_acquire)) return false;
        sample = slots_[tail];
        tail_.store((tail + 1) % Capacity, std::memory_order_release);
        return true;
    }

    bool empty() const {
        return tail_.load(std::memory_order_acquire) ==
               head_.load(std::memory_order_acquire);
    }
};

static SpscTrainQueue<2048> g_train_high_queue;
static SpscTrainQueue<8192> g_train_low_queue;
static std::atomic<uint64_t> g_train_high_dropped{0};
static std::atomic<uint64_t> g_train_low_dropped{0};

struct RingQueueContext {
    bool high_priority;
};

static RingQueueContext g_high_queue_ctx{true};
static RingQueueContext g_low_queue_ctx{false};

static int enqueue_train_event(void *ctx, void *data, size_t data_sz) {
    if (data_sz < sizeof(struct train_sample) || data == nullptr || ctx == nullptr) {
        return 0;
    }

    const auto *queue_ctx = static_cast<const RingQueueContext *>(ctx);
    const auto *sample = static_cast<const struct train_sample *>(data);
    const bool queued = queue_ctx->high_priority
        ? g_train_high_queue.push(*sample)
        : g_train_low_queue.push(*sample);

    if (!queued) {
        if (queue_ctx->high_priority) {
            g_train_high_dropped.fetch_add(1, std::memory_order_relaxed);
        } else {
            g_train_low_dropped.fetch_add(1, std::memory_order_relaxed);
        }
    }
    return 0;
}

/*
 * robust_normalize - 安全钳位函数
 *
 * 对神经网络输入进行安全钳位，防止异常值破坏梯度。
 * 范围 [-128, 128] 对应内核的 int16 钳位范围除以 256。
 *
 * 数学闭环验证：
 *   - 训练端输入：1.0（浮点）
 *   - 学到的权重：W ≈ 1.0
 *   - 导出到内核：W_kernel = W × 256 = 256
 *   - 内核推理：(256 × 256) >> 8 = 256
 *   - Sigmoid：sigmoid_approx(256) → 正确的概率输出
 */
static void robust_normalize(float* input) {
    for (int i = 0; i < INPUT_DIM; i++) {
        if (input[i] > 128.0f) input[i] = 128.0f;
        if (input[i] < -128.0f) input[i] = -128.0f;
    }
}

/* --------------------------------------------------------------------------
 * process_train_sample - 独立训练线程中的样本处理函数
 *
 * 当内核态通过 RingBuffer 发送训练样本时，此函数被调用。
 * 这是用户态训练的核心入口，负责：
 *   - 处理快速路径样本（门控误判检测）
 *   - 特征归一化
 *   - 执行神经网络训练
 *   - 定期同步权重到内核
 *
 * 参数：
 *   ctx     - 用户自定义上下文（本项目未使用）
 *   data    - 指向接收到的数据的指针
 *   data_sz - 接收到的数据大小
 *
 * 返回值：
 *   0  - 成功处理
 *   <0 - 处理失败，停止轮询
 * -------------------------------------------------------------------------- */
static int process_train_sample(const struct train_sample *s) {

    /* Mechanical-only 模式仍保留内核快速路径，但关闭用户态训练和发布。 */
    if (!g_online_training_enabled) {
        return 0;
    }

    /*
     * 快速路径样本的特殊处理
     *
     * 门控误判样本需要特殊处理，否则会污染模型：
     * - 快速路径 + 真实丢包 = 门控误判，需要通过自适应能量计数器判断是否训练
     * - 快速路径 + 正常传输 = 基准负样本，以极低概率采样防止灾难性遗忘
     */
    if (s->is_fast_path) {
        if (s->ground_truth == 1) {
            /* 门控误判：使用自适应能量计数器判断是否为系统性盲区 */
            gating_miss_count++;

            uint64_t now_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
                std::chrono::steady_clock::now().time_since_epoch()).count();

            bool should_train = false;
            if (g_adaptive_gating) {
                std::lock_guard<std::mutex> lock(g_adaptive_gating_mutex);
                should_train = g_adaptive_gating->process_gating_miss(s->flow, now_ns);
            }

            if (should_train) {
                /* 判定为系统性盲区，允许 AI 学习 */
                if (g_dashboard) {
                    g_dashboard->gating_misses++;
                }
            } else {
                /* 判定为随机噪声，丢弃样本保护模型边界 */
                return 0;
            }
        } else {
            /* 风平浪静保护：正样本池为空时不训练负样本，防止学废 */
            /* 根据协议类型检查对应的 buffer */
            bool buffer_empty = (s->flow.proto == 6) ?
                (tcp_replay_buffer.positive_size() == 0) :
                (udp_replay_buffer.positive_size() == 0);
            if (buffer_empty) {
                return 0;
            }
            /* 基准负样本：1% 采样率，防止灾难性遗忘 */
            if (rand() % 100 >= 1) {
                return 0;
            }
        }
    }

    /* 检测 UDP 流并锁定目标服务器作为探测目标 */
    if (s->flow.proto == 17 && g_probe) {
        char dst_ip[INET_ADDRSTRLEN];
        inet_ntop(AF_INET, &s->flow.daddr, dst_ip, INET_ADDRSTRLEN);
        g_probe->set_primary_target(dst_ip);
    }

    /*
     * 步骤1: 准备输入数据（7 维动力学特征）
     *
     * 内核态特征范围：[-32768, 32767]（int16 安全范围）
     * 归一化后范围：[-128, 128]（除以 FEATURE_NORM_DIVISOR=256）
     * 这确保了所有特征具有相同的量纲，梯度均衡。
     */
    float input[INPUT_DIM];
    input[0] = (float)s->features[0] / FEATURE_NORM_DIVISOR;  /* 相对位置 */
    input[1] = (float)s->features[1] / FEATURE_NORM_DIVISOR;  /* 速度 */
    input[2] = (float)s->features[2] / FEATURE_NORM_DIVISOR;  /* 加速度 */
    input[3] = (float)s->features[3] / FEATURE_NORM_DIVISOR;  /* 管道容量 */
    input[4] = (float)s->features[4] / FEATURE_NORM_DIVISOR;  /* 基线漂移 */
    input[5] = (float)s->features[5] / FEATURE_NORM_DIVISOR;  /* 排队深度 */
    input[6] = (float)s->features[6] / FEATURE_NORM_DIVISOR;  /* 震荡指数 */

    /* 步骤1.5: 安全钳位，防止梯度饱和 */
    robust_normalize(input);

    /* 更新 Dashboard 热身进度 */
    if (g_dashboard) {
        if (warmup_mode.load(std::memory_order_acquire)) {
            int progress = (train_count.load(std::memory_order_relaxed) * 100) / WARMUP_TARGET_SAMPLES;
            if (progress > 100) progress = 100;
            g_dashboard->warmup_progress = progress;
        }
    }

    /*
     * 步骤2.5: 调试模式样本信息收集
     *
     * 混淆矩阵（TP/FP/TN/FN）由内核直接统计，这里只收集最近样本信息
     * 用于仪表盘显示。
     */
    if (g_dashboard) {
        DebugStats* dbg = g_dashboard->get_debug_stats();
        if (dbg) {
            /* 记录最近样本信息 */
            dbg->last_prediction.store(s->risk_score * 100, std::memory_order_relaxed);
            dbg->last_target.store(s->ground_truth == 1 ? 10000 : 0, std::memory_order_relaxed);

            /* 计算预测误差 */
            int target_val = (s->ground_truth == 1) ? 100 : 0;
            int error = abs(s->risk_score - target_val);
            dbg->last_gradient.store(error * 100, std::memory_order_relaxed);

            /* 记录最近输入特征 */
            for (int i = 0; i < INPUT_DIM; i++) {
                dbg->last_input[i].store((int)(input[i] * 100), std::memory_order_relaxed);
            }

            /* 更新样本计数 */
            if (s->flow.proto == 6) {
                dbg->active_tcp_flows.fetch_add(1, std::memory_order_relaxed);
            } else {
                dbg->active_udp_flows.fetch_add(1, std::memory_order_relaxed);
            }
        }
    }

    /*
     * 步骤3: 训练逻辑（TCP/UDP 双模训练）
     *
     * TCP 流：使用自身 ACK 反馈作为 Ground Truth
     * UDP 流：使用 ProbeManager 的全局拥塞指数作为"软标签"
     */
    float target = 0.0f;
    bool do_train = false;

    if (s->flow.proto == 6 && s->ground_truth != -1) {
        /* TCP: 使用真实丢包反馈 */
        target = (s->ground_truth == 1) ? 100.0f : 0.0f;
        do_train = true;

        if (s->ground_truth == 1 && g_dashboard) {
            g_dashboard->loss_events++;
        }
    } else if (s->flow.proto == 17 && g_probe) {
        /*
         * UDP: 使用探测结果作为软标签 + 双因子置信度模型
         *
         * 问题：探测间隔 500ms，但网络拥塞可能在毫秒级变化，导致标签滞后。
         *
         * 解决方案 - 双因子置信度模型：
         *   1. 时间新鲜度：探测结果越陈旧，权重越低（指数衰减）
         *   2. 状态稳定性：网络变化越剧烈，权重越低（利用加速度/突变强度）
         *
         * 关键：训练时将 input[4] 置零，阻断身份映射泄漏。
         */
        target = (float)g_probe->get_congestion_index();
        int confidence = g_probe->get_confidence();

        /* 因子1：时间新鲜度（指数衰减，τ = 500ms）*/
        float freshness = g_probe->get_label_freshness();

        /* 因子2：状态稳定性（基于样本自身的动力学特征）*/
        float accel = fabsf(input[2]);    /* 加速度（新D2）*/
        float velocity = fabsf(input[1]); /* 速度（新D1，替代已删除的突变强度）*/
        constexpr float INSTABILITY_SCALE = 5.0f;  /* 阈值 0.2 的倒数 */
        float stability = 1.0f / (1.0f + (accel + velocity) * INSTABILITY_SCALE);

        /* 硬门控：网络剧变时禁止训练（避免错误方向的学习）*/
        if (stability < 0.25f) {
            if (g_dashboard) {
                g_dashboard->label_stale_skips++;
            }
            /* 跳过训练，但不 return，继续后续逻辑 */
        } else {
            /* 综合置信度 = 基础置信度 × 时间新鲜度 × 状态稳定性 */
            float total_confidence = (confidence / 100.0f) * freshness * stability;

            if (total_confidence > 0.1f) {
                do_train = true;

                /* 创建训练用的特征副本，将管道容量置零
                 * UDP 流在内核态管道容量已为0，此处为双重保险
                 */
                float train_input[INPUT_DIM];
                for (int i = 0; i < INPUT_DIM; i++) {
                    train_input[i] = input[i];
                }
                train_input[3] = 0.0f;  /* 管道容量（新D3）置零 */

                /* 使用综合置信度调整学习率 */
                float original_lr = nn_engine->learning_rate;
                nn_engine->learning_rate *= total_confidence;

                /* 1. 存入 UDP 专用缓冲区并训练当前样本 */
                udp_replay_buffer.add(train_input, target);
                nn_engine->train(train_input, target);

                /* 2. UDP 经验回放（保守参数：batch=2, lr×0.1）
                 *
                 * UDP 软标签存在 500ms 探测滞后，回放样本的时效性更差。
                 * 采用比 TCP 更保守的参数：
                 *   - 采样数量减半（2 vs 4）
                 *   - 学习率更低（0.1 vs 0.2）
                 *   - 总贡献：2 × 0.1 = 0.2 倍当前样本（TCP 为 0.8 倍）
                 */
                constexpr size_t UDP_REPLAY_BATCH_SIZE = 2;
                auto udp_batch = udp_replay_buffer.sample(UDP_REPLAY_BATCH_SIZE);
                if (!udp_batch.empty()) {
                    nn_engine->learning_rate = original_lr * 0.1f;
                    for (const auto& sample : udp_batch) {
                        nn_engine->train(sample.features, sample.target);
                    }
                }

                nn_engine->learning_rate = original_lr;
                int current_train_count = train_count.fetch_add(1, std::memory_order_relaxed) + 1;

                if (g_dashboard) {
                    g_dashboard->train_count = current_train_count;
                }
            } else {
                if (g_dashboard) {
                    g_dashboard->low_confidence_skips++;
                }
            }
        }
    }

    /* TCP 训练逻辑（使用经验回放）*/
    if (s->flow.proto == 6 && do_train) {
        /* 1. 存入 TCP 专用缓冲区 */
        tcp_replay_buffer.add(input, target);

        /* 2. 训练当前样本 */
        nn_engine->train(input, target);

        /* 3. 从缓冲区采样历史样本（重要性采样）*/
        constexpr size_t REPLAY_BATCH_SIZE = 4;
        auto batch = tcp_replay_buffer.sample(REPLAY_BATCH_SIZE);

        /* 4. 训练历史样本（使用较小学习率，保证当前样本主导）*/
        if (!batch.empty()) {
            float original_lr = nn_engine->learning_rate;
            nn_engine->learning_rate *= 0.2f;  // 4 × 0.2 = 0.8 < 1.0

            for (const auto& sample : batch) {
                nn_engine->train(sample.features, sample.target);
            }

            nn_engine->learning_rate = original_lr;
        }

        /* 样本计数（非训练步数，用于控制权重同步频率）*/
        int current_train_count = train_count.fetch_add(1, std::memory_order_relaxed) + 1;

        if (g_dashboard) {
            g_dashboard->train_count = current_train_count;
        }
    }

    /* 步骤4: 定期更新内核权重 */
    const int current_train_count = train_count.load(std::memory_order_relaxed);
    const bool in_warmup = warmup_mode.load(std::memory_order_acquire);
    int update_interval = in_warmup ? warmup_update_interval : g_publish_interval;

    if (current_train_count > 0 &&
        current_train_count % update_interval == 0 &&
        g_model_publisher) {
        struct model_weights w_kernel;
        nn_engine->export_weights(&w_kernel);

        model_publish_attempts.fetch_add(1, std::memory_order_relaxed);
        if (!g_model_publisher->publish(w_kernel)) {
            const uint64_t failures =
                model_publish_failures.fetch_add(1, std::memory_order_relaxed) + 1;
            /* 仅 debug 模式按 1,2,4,8... 次指数退避打印，避免故障时刷屏。 */
            if (g_debug_mode && (failures & (failures - 1)) == 0) {
                std::cerr << "[ModelPublisher] publish failed, count="
                          << failures << std::endl;
            }
        } else {
            model_publish_count.fetch_add(1, std::memory_order_relaxed);
        }
    }

    /* 步骤5: 检查热身是否完成 */
    if (in_warmup && current_train_count >= WARMUP_TARGET_SAMPLES) {
        finish_warmup();
    }

    return 0;
}

static void trainer_loop() {
    struct train_sample sample{};

    while (!g_ingestion_done.load(std::memory_order_acquire) ||
           !g_train_high_queue.empty() ||
           !g_train_low_queue.empty()) {
        if (g_train_high_queue.pop(sample) || g_train_low_queue.pop(sample)) {
            process_train_sample(&sample);
            continue;
        }
        std::this_thread::sleep_for(std::chrono::microseconds(200));
    }
}

/* print_stats - 打印统计信息 */
/* print_stats - 打印统计信息（已禁用，改用 CSV 输出）
void print_stats() {
    if (stats_map_fd < 0) return;

    const char *stat_names[] = {
        "Packets",       
        "TCP Flows",     
        "UDP Flows",     
        "Predicted",     
        "High Risk",     
        "QoS Applied",   
        "Real Loss",     
        "Clones Sent",   
        "Clones Blocked" 
    };

    std::cout << "\n===   NetPredictor    Statistics   ===" << std::endl;

    for (int i = 0; i < 9; i++) {
        __u32 key = i;
        __u64 value = 0;
        if (bpf_percpu_u64_lookup_sum(stats_map_fd, &key, &value) == 0) {
            std::cout << stat_names[i] << ": " << value << std::endl;
        }
    }

    __u64 fast_skip = 0, small_skip = 0, full_path = 0;
    __u32 key;

    key = 9;
    bpf_percpu_u64_lookup_sum(stats_map_fd, &key, &fast_skip);
    key = 10;
    bpf_percpu_u64_lookup_sum(stats_map_fd, &key, &small_skip);
    key = 11;
    bpf_percpu_u64_lookup_sum(stats_map_fd, &key, &full_path);

    __u64 total = fast_skip + small_skip + full_path;
    if (total > 0) {
        float fast_ratio = (fast_skip + small_skip) * 100.0f / total;
        std::cout << "\n--- CPU Optimization (Fast Path) ---" << std::endl;
        std::cout << "Fast Path Efficiency: " << std::fixed << std::setprecision(1)
                  << fast_ratio << "% ("
                  << "DSCP Skip: " << fast_skip << ", "
                  << "Small Pkt Skip: " << small_skip << ", "
                  << "Full Path: " << full_path << ")" << std::endl;
    }

    __u64 gating_fast = 0, gating_slow = 0;
    __u32 key_gating_fast = 20;
    __u32 key_gating_slow = 21;
    bpf_percpu_u64_lookup_sum(stats_map_fd, &key_gating_fast, &gating_fast);
    bpf_percpu_u64_lookup_sum(stats_map_fd, &key_gating_slow, &gating_slow);

    __u64 gating_total = gating_fast + gating_slow;
    if (gating_total > 0) {
        float gating_ratio = gating_fast * 100.0f / gating_total;
        std::cout << "\n--- Mechanical Gating ---" << std::endl;
        std::cout << "Gating: Fast=" << gating_fast << " Slow=" << gating_slow
                  << " (" << std::fixed << std::setprecision(1)
                  << gating_ratio << "% skipped AI)" << std::endl;

        uint64_t miss_count = gating_miss_count.load();
        if (miss_count > 0 || gating_fast > 0) {
            float miss_rate = (gating_fast > 0) ? (miss_count * 100.0f / gating_fast) : 0.0f;
            std::cout << "Gating Miss: " << miss_count << " ("
                      << std::fixed << std::setprecision(2)
                      << miss_rate << "% of fast path)" << std::endl;
        }
    }
}
*/

/*
 * budget_manager_loop - 配额管理线程
 *
 * 负责三层防线的配额管理：
 *   - 定期重置 Per-CPU 克隆配额
 *   - 监控重传率，触发/恢复熔断
 */
void budget_manager_loop() {
    int num_cpus = libbpf_num_possible_cpus();
    if (num_cpus < 0 || num_cpus == 0) num_cpus = 1;

    std::vector<uint64_t> percpu_values(num_cpus);
    uint64_t fuse_recover_ts = 0;

    while (running.load(std::memory_order_relaxed)) {
        std::this_thread::sleep_for(std::chrono::milliseconds(BUDGET_RESET_INTERVAL_MS));

        if (budget_config_map_fd < 0 || budget_status_map_fd < 0 || clone_budget_percpu_fd < 0) {
            continue;
        }

        int key = 0;

        struct budget_status status;
        memset(&status, 0, sizeof(status));
        bpf_map_lookup_elem(budget_status_map_fd, &key, &status);

        struct budget_config config;
        memset(&config, 0, sizeof(config));
        bpf_map_lookup_elem(budget_config_map_fd, &key, &config);

        /* 计算重传速率 */
        __u32 stat_key = 6;
        __u64 current_retrans = 0;
        if (bpf_percpu_u64_lookup_sum(stats_map_fd, &stat_key, &current_retrans) == 0) {
            uint64_t now_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now().time_since_epoch()
            ).count();

            uint64_t last_ts = last_retrans_check_ts.load();
            uint64_t last_count = global_retrans_count.load();

            if (last_ts > 0 && now_ms > last_ts) {
                uint64_t delta_ms = now_ms - last_ts;

                /*
                 * 最小时间窗口保护
                 *
                 * 线程睡眠 100ms，但实际唤醒间隔可能因系统调度抖动而更短。
                 * 如果时间窗口过短，重传速率会被放大导致误熔断。
                 *
                 * 示例：delta_ms=20ms, delta_count=2 → rate=100，触发误熔断
                 *
                 * 设置 80ms 下限，确保至少累积 80% 的预期周期再计算速率。
                 * 时间窗口不足时跳过速率计算，但仍检查熔断恢复。
                 */
                if (delta_ms >= 80) {
                    uint64_t delta_count = (current_retrans > last_count) ?
                                           (current_retrans - last_count) : 0;
                    uint64_t rate = (delta_count * 1000) / delta_ms;

                    /* Layer 3 熔断判断 */
                    if (rate > RETRANS_RATE_THRESHOLD && !config.clone_disabled) {
                        config.clone_disabled = 1;
                        fuse_recover_ts = now_ms + (CLONE_DISABLE_DURATION_S * 1000);
                        if (g_dashboard) {
                            g_dashboard->fuse_active = true;
                            g_dashboard->fuse_triggers++;
                        }
                    }

                    /* 更新检查点（仅在有效计算后更新）*/
                    last_retrans_check_ts.store(now_ms);
                    global_retrans_count.store(current_retrans);
                }

                /* 检查熔断恢复（无论时间窗口是否有效都要检查）*/
                if (config.clone_disabled && fuse_recover_ts > 0 && now_ms >= fuse_recover_ts) {
                    config.clone_disabled = 0;
                    fuse_recover_ts = 0;
                    if (g_dashboard) {
                        g_dashboard->fuse_active = false;
                    }
                }
            }
        }

        /* 重置 Per-CPU 克隆配额 */
        uint64_t budget_per_cpu = 10 * 1024;
        std::fill(percpu_values.begin(), percpu_values.end(), budget_per_cpu);
        bpf_map_update_elem(clone_budget_percpu_fd, &key, percpu_values.data(), BPF_ANY);

        bpf_map_update_elem(budget_config_map_fd, &key, &config, BPF_ANY);
    }
}

/* --------------------------------------------------------------------------
 * 主函数入口
 *
 * 程序执行流程：
 *   1. 初始化阶段：设置随机数种子，创建神经网络
 *   2. eBPF 加载阶段：打开并加载 eBPF 对象文件
 *   3. Map 初始化阶段：获取各个 BPF Map 的文件描述符
 *   4. 挂载阶段：将 eBPF 程序挂载到网卡出口
 *   5. 运行阶段：轮询 RingBuffer，执行在线学习
 *   6. 退出阶段：清理资源，打印统计信息
 * -------------------------------------------------------------------------- */
int main(int argc, char *argv[]) {

    /* 阶段1: 初始化 */
    srand(static_cast<unsigned int>(time(nullptr)));
    nn_engine = std::make_unique<TinyNN>(0.01f);

    /* 尝试从文件加载已保存的权重 */
    bool weights_loaded = nn_engine->load_from_file(WEIGHT_FILE_PATH);
    if (weights_loaded) {
        std::cout << "[+] Loaded weights from " << WEIGHT_FILE_PATH << std::endl;
        /* 权重已加载，跳过热身模式 */
        warmup_mode.store(false, std::memory_order_release);
        train_count.store(WARMUP_TARGET_SAMPLES, std::memory_order_relaxed);  /* 标记热身已完成 */
    } else {
        Dashboard::print_init_step("No saved weights found, using Xavier initialization");
    }

    /* 命令行参数解析 */
    const char *ifname = "eth0";
    Dashboard::OutputMode output_mode = Dashboard::OutputMode::STANDARD;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--debug") == 0) {
            g_debug_mode = true;
            output_mode = Dashboard::OutputMode::DEBUG;
        } else if (strcmp(argv[i], "--experiment") == 0) {
            output_mode = Dashboard::OutputMode::EXPERIMENT;
        } else if (strcmp(argv[i], "--ai-disabled") == 0) {
            /* 仅运行机械门控与动作路径，不触发内核推理。 */
            g_ai_enabled = false;
            g_online_training_enabled = false;
        } else if (strcmp(argv[i], "--no-training") == 0) {
            /* 保留 AI 推理，仅关闭用户态在线训练和模型发布。 */
            g_online_training_enabled = false;
        } else if (strcmp(argv[i], "--publish-interval") == 0) {
            if (i + 1 >= argc) {
                std::cerr << "--publish-interval requires a value" << std::endl;
                return 2;
            }
            g_publish_interval = atoi(argv[++i]);
        } else if (strcmp(argv[i], "--log-dir") == 0) {
            if (i + 1 >= argc) {
                std::cerr << "--log-dir requires a path" << std::endl;
                return 2;
            }
            g_log_dir = argv[++i];
        } else if (strcmp(argv[i], "-s") == 0 || strcmp(argv[i], "--silent") == 0) {
            output_mode = Dashboard::OutputMode::SILENT;
        } else if (strcmp(argv[i], "-m") == 0 || strcmp(argv[i], "--minimal") == 0) {
            output_mode = Dashboard::OutputMode::MINIMAL;
        } else if (strcmp(argv[i], "-d") == 0 || strcmp(argv[i], "--detailed") == 0) {
            output_mode = Dashboard::OutputMode::DETAILED;
        } else if (strcmp(argv[i], "--help") == 0 || strcmp(argv[i], "-h") == 0) {
            std::cout << "Usage: " << argv[0] << " [INTERFACE] [OPTIONS]\n"
                      << "  INTERFACE   Network interface (default: eth0)\n\n"
                      << "Output Modes:\n"
                      << "  -s, --silent    Silent mode (startup/shutdown only)\n"
                      << "  -m, --minimal   Minimal mode (single line status)\n"
                      << "  (default)       Standard mode (optimized dashboard)\n"
                      << "  -d, --detailed  Detailed mode (standard + performance)\n"
                      << "  --debug         Debug mode (detailed + confusion matrix)\n"
                      << "  --experiment    Experiment mode (core metrics + trends)\n"
                      << "  --ai-disabled   Disable kernel AI inference (mechanical-only)\n"
                      << "  --no-training   Disable online training and model publication\n"
                      << "  --publish-interval N  Publish weights every N samples\n"
                      << "  --log-dir PATH  Write the per-second CSV under PATH\n";
            return 0;
        } else {
            ifname = argv[i];
        }
    }

    strncpy(g_ifname, ifname, sizeof(g_ifname) - 1);
    g_ifname[sizeof(g_ifname) - 1] = '\0';

    if (g_publish_interval <= 0) {
        std::cerr << "--publish-interval must be greater than zero" << std::endl;
        return 2;
    }
    if (g_log_dir.empty()) {
        std::cerr << "--log-dir must not be empty" << std::endl;
        return 2;
    }

    atexit(atexit_handler);

    /* 非 Silent 模式显示 Banner */
    if (output_mode != Dashboard::OutputMode::SILENT) {
        Dashboard::print_banner(ifname);
        if (g_debug_mode) {
            std::cout << " \033[33m[DEBUG MODE ENABLED]\033[0m\n" << std::flush;
        }
    } else {
        std::cout << "[+] NetPredictor started on " << ifname << std::endl;
    }

    /* 阶段2: 加载 eBPF 程序 */
    struct bpf_object *obj = bpf_object__open_file("src/bpf/core.bpf.o", NULL);
    if (!obj) {
        Dashboard::print_error("Failed to open BPF object file");
        return 1;
    }

    if (bpf_object__load(obj)) {
        Dashboard::print_error("Failed to load BPF object");
        bpf_object__close(obj);
        return 1;
    }
    Dashboard::print_init_step("BPF program loaded");

    /* 阶段3: 获取 BPF Map 文件描述符 */
    struct bpf_map *policy_map = bpf_object__find_map_by_name(obj, "policy_map");
    struct bpf_map *weight_map = bpf_object__find_map_by_name(obj, "weight_map");
    struct bpf_map *model_state_map = bpf_object__find_map_by_name(obj, "model_state_map");
    struct bpf_map *rb_high_map = bpf_object__find_map_by_name(obj, "rb_high");
    struct bpf_map *rb_low_map = bpf_object__find_map_by_name(obj, "rb_low");
    struct bpf_map *stats_map = bpf_object__find_map_by_name(obj, "stats_map");
    struct bpf_map *clone_budget_map = bpf_object__find_map_by_name(obj, "clone_budget_percpu");
    struct bpf_map *probe_map = bpf_object__find_map_by_name(obj, "probe_map");
    struct bpf_map *report_map = bpf_object__find_map_by_name(obj, "report_map");
    struct bpf_map *global_map = bpf_object__find_map_by_name(obj, "global_map");
    struct bpf_map *budget_config_map = bpf_object__find_map_by_name(obj, "budget_config_map");
    struct bpf_map *budget_status_map = bpf_object__find_map_by_name(obj, "budget_status_map");
    struct bpf_map *dynamic_ctrl_map = bpf_object__find_map_by_name(obj, "dynamic_ctrl_map");

    if (!policy_map || !weight_map || !model_state_map ||
        !rb_high_map || !rb_low_map || !stats_map || !clone_budget_map || !probe_map ||
        !report_map || !budget_config_map || !budget_status_map || !dynamic_ctrl_map) {
        Dashboard::print_error("Failed to find BPF maps");
        bpf_object__close(obj);
        return 1;
    }
    Dashboard::print_init_step("BPF maps initialized");

    policy_map_fd = bpf_map__fd(policy_map);
    weight_map_fd = bpf_map__fd(weight_map);
    model_state_map_fd = bpf_map__fd(model_state_map);
    stats_map_fd = bpf_map__fd(stats_map);
    clone_budget_percpu_fd = bpf_map__fd(clone_budget_map);
    probe_map_fd = bpf_map__fd(probe_map);
    report_map_fd = bpf_map__fd(report_map);
    global_map_fd = bpf_map__fd(global_map);
    budget_config_map_fd = bpf_map__fd(budget_config_map);
    budget_status_map_fd = bpf_map__fd(budget_status_map);
    dynamic_ctrl_map_fd = bpf_map__fd(dynamic_ctrl_map);
    int rb_high_fd = bpf_map__fd(rb_high_map);
    int rb_low_fd = bpf_map__fd(rb_low_map);

    /* 阶段4: 初始化配置和权重 */
    int key = 0;

    /* 根据输出模式设置统计级别 */
    int stats_level = STATS_LEVEL_STANDARD;
    switch (output_mode) {
        case Dashboard::OutputMode::SILENT:
        case Dashboard::OutputMode::MINIMAL:
            stats_level = STATS_LEVEL_MINIMAL;
            break;
        case Dashboard::OutputMode::STANDARD:
            stats_level = STATS_LEVEL_STANDARD;
            break;
        case Dashboard::OutputMode::DETAILED:
        case Dashboard::OutputMode::EXPERIMENT:
            stats_level = STATS_LEVEL_DETAILED;
            break;
        case Dashboard::OutputMode::DEBUG:
            stats_level = STATS_LEVEL_DEBUG;
            break;
    }

    struct control_policy policy = {
        .action_mode = ACTION_QOS_VIP,
        .threshold_high = 60,
        .enable_ai = g_ai_enabled ? 1 : 0,
        .sample_rate = WARMUP_SAMPLE_RATE,
        .stats_level = stats_level
    };

    if (bpf_map_update_elem(policy_map_fd, &key, &policy, BPF_ANY) != 0) {
        Dashboard::print_error("Failed to initialize policy");
    }
    Dashboard::print_init_step("Policy configured");

    struct model_weights w_init;
    nn_engine->export_weights(&w_init);

    g_model_publisher = std::make_unique<ModelPublisher>(
        weight_map_fd, model_state_map_fd);
    if (!g_model_publisher->initialize(w_init)) {
        Dashboard::print_error("Failed to initialize double-buffer model weights");
        bpf_object__close(obj);
        return 1;
    }
    Dashboard::print_init_step("Neural network double-buffer weights initialized");

    /* 初始化辅助 Map */
    struct probe_ctx p_init;
    memset(&p_init, 0, sizeof(p_init));
    bpf_map_update_elem(probe_map_fd, &key, &p_init, BPF_ANY);

    struct budget_config bc_init;
    memset(&bc_init, 0, sizeof(bc_init));
    bpf_map_update_elem(budget_config_map_fd, &key, &bc_init, BPF_ANY);

    struct budget_status bs_init;
    memset(&bs_init, 0, sizeof(bs_init));
    bpf_map_update_elem(budget_status_map_fd, &key, &bs_init, BPF_ANY);

    struct report_ctx r_init;
    memset(&r_init, 0, sizeof(r_init));
    bpf_map_update_elem(report_map_fd, &key, &r_init, BPF_ANY);

    Dashboard::print_init_step("Auxiliary maps initialized");

    /* 阶段5: 使用 libbpf TC API 挂载 eBPF 程序到网卡 */
    struct bpf_program *prog = bpf_object__find_program_by_name(obj, "net_predictor");
    if (!prog) {
        Dashboard::print_error("Failed to find BPF program");
        bpf_object__close(obj);
        return 1;
    }

    int prog_fd = bpf_program__fd(prog);
    if (prog_fd < 0) {
        Dashboard::print_error("Failed to get program fd");
        bpf_object__close(obj);
        return 1;
    }

    unsigned int ifindex = if_nametoindex(ifname);
    if (ifindex == 0) {
        Dashboard::print_error("Failed to get interface index");
        bpf_object__close(obj);
        return 1;
    }

    memset(&g_tc_hook, 0, sizeof(g_tc_hook));
    g_tc_hook.sz = sizeof(g_tc_hook);
    g_tc_hook.ifindex = ifindex;
    g_tc_hook.attach_point = BPF_TC_EGRESS;

    int err = bpf_tc_hook_create(&g_tc_hook);
    if (err && err != -EEXIST) {
        Dashboard::print_error("Failed to create TC hook");
        bpf_object__close(obj);
        return 1;
    }
    g_tc_hook_created = true;

    memset(&g_tc_opts, 0, sizeof(g_tc_opts));
    g_tc_opts.sz = sizeof(g_tc_opts);
    g_tc_opts.prog_fd = prog_fd;

    err = bpf_tc_attach(&g_tc_hook, &g_tc_opts);
    if (err) {
        Dashboard::print_error("Failed to attach TC program");
        bpf_tc_hook_destroy(&g_tc_hook);
        bpf_object__close(obj);
        return 1;
    }
    g_tc_attached.store(true, std::memory_order_relaxed);
    Dashboard::print_init_step("TC egress hook attached");

    /*
     * 阶段6: 创建双通道 RingBuffer 消费者
     *
     * 使用 ring_buffer__add 将两个 Ring Buffer 合并到一个管理器中，
     * 这样只需要一次 poll 调用就能处理两个通道的样本。
     *
     * 通道说明：
     *   - rb_high：高优先级通道，丢包样本专用
     *   - rb_low： 低优先级通道，其他样本
     */
    struct ring_buffer *rb = ring_buffer__new(rb_high_fd, enqueue_train_event, &g_high_queue_ctx, NULL);
    if (!rb) {
        Dashboard::print_error("Failed to create ring buffer for high priority channel");
        bpf_object__close(obj);
        return 1;
    }

    if (ring_buffer__add(rb, rb_low_fd, enqueue_train_event, &g_low_queue_ctx) < 0) {
        Dashboard::print_error("Failed to add low priority channel to ring buffer");
        ring_buffer__free(rb);
        bpf_object__close(obj);
        return 1;
    }
    Dashboard::print_init_step("Dual ring buffer consumer created");

    /* 阶段7: 设置信号处理 */
    signal(SIGINT, sig_handler);
    signal(SIGTERM, sig_handler);
    signal(SIGSEGV, fatal_sig_handler);
    signal(SIGABRT, fatal_sig_handler);
    signal(SIGBUS, fatal_sig_handler);
    signal(SIGFPE, fatal_sig_handler);
    signal(SIGUSR1, handle_phase_signal);  /* 实验阶段切换 */

    /* 启动侧信道探测线程 */
    g_probe = std::make_unique<ProbeManager>();
    std::thread probe_thread(&ProbeManager::loop, g_probe.get());
    Dashboard::print_init_step("Probe engine started");

    /* 启动三层防线配额管理线程 */
    std::thread budget_thread(budget_manager_loop);
    Dashboard::print_init_step("Budget manager started");

    /* 创建自适应门控控制器 */
    uint64_t init_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
    g_adaptive_gating = std::make_unique<AdaptiveGating::AdaptiveGatingController>();
    g_adaptive_gating->init(init_ns);
    Dashboard::print_init_step("Adaptive gating controller initialized");

    /* 创建混淆矩阵动态控制器 */
    g_cm_controller = std::make_unique<ConfusionMatrixController>(
        stats_map_fd, dynamic_ctrl_map_fd);
    Dashboard::print_init_step("Confusion matrix controller initialized");

    /* 创建并启动 Dashboard（在所有初始化消息之后）*/
    g_dashboard = std::make_unique<Dashboard>(ifname, stats_map_fd);
    g_dashboard->set_mode(output_mode);
    const bool initial_warmup = warmup_mode.load(std::memory_order_acquire);
    g_dashboard->warmup_mode = initial_warmup;
    g_dashboard->warmup_progress = initial_warmup ? 0 : 100;
    if (g_debug_mode) {
        g_dashboard->enable_debug();
    }
    if (output_mode == Dashboard::OutputMode::EXPERIMENT) {
        g_dashboard->enable_experiment_mode();
    }
    g_dashboard->start();

    std::thread trainer_thread(trainer_loop);
    Dashboard::print_init_step("Async trainer started");

    /* 创建 CSV 日志文件 */
    {
        std::error_code log_dir_error;
        std::filesystem::create_directories(g_log_dir, log_dir_error);
        if (log_dir_error) {
            std::cerr << "[CSV] Failed to create log directory " << g_log_dir
                      << ": " << log_dir_error.message() << std::endl;
        }
        time_t now = time(nullptr);
        struct tm* t = localtime(&now);
        char filename[64];
        snprintf(filename, sizeof(filename),
                 "netpredictor_%04d%02d%02d_%02d%02d%02d.csv",
                 t->tm_year + 1900, t->tm_mon + 1, t->tm_mday,
                 t->tm_hour, t->tm_min, t->tm_sec);
        const std::filesystem::path csv_path =
            std::filesystem::path(g_log_dir) / filename;

        g_csv_file.open(csv_path, std::ios::out);
        if (g_csv_file.is_open()) {
            g_csv_file << "timestamp,total_packets,tcp_flows,udp_flows,"
                       << "predicted,high_risk,qos_applied,real_loss,clones_sent,clones_blocked,"
                       << "rtt_avg_ms,throughput_avg_mbps,"
                       << "train_count,train_rate_tps,"
                       << "inference_count,inference_trigger_rate_pct,"
                       << "publish_attempts,publish_failures,publishes,publish_rate_per_s,"
                       << "active_slot,generation,"
                       << "fast_path_pct,gating_fast,gating_slow,"
                       << "tp,fp,tn,fn,precision_pct,recall_pct,f1_pct,"
                       << "ai_enabled,online_training_enabled\n";
            std::cout << "[CSV] Logging to " << csv_path << std::endl;
        } else {
            std::cerr << "[CSV] Failed to open " << csv_path << std::endl;
        }
    }

    /* 阶段8: 主事件循环 */
    uint64_t last_adaptive_update_ns = 0;
    constexpr uint64_t ADAPTIVE_UPDATE_INTERVAL_NS = 1'000'000'000ULL;

    while (running.load(std::memory_order_relaxed)) {
        int err = ring_buffer__poll(rb, 1000);

        if (err < 0 && err != -EINTR) {
            break;
        }

        /* 更新 Dashboard 探测状态 */
        if (g_probe && g_dashboard) {
            g_dashboard->probe_confidence = g_probe->get_confidence();
            g_dashboard->probe_congestion = g_probe->get_congestion_index();
        }

        /* 更新自适应门控控制器的内核统计 */
        uint64_t now_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count();

        if (g_adaptive_gating && (now_ns - last_adaptive_update_ns) >= ADAPTIVE_UPDATE_INTERVAL_NS) {
            uint64_t gating_slow = 0, total_packets = 0, real_loss = 0;
            __u32 key;

            key = 21;
            bpf_percpu_u64_lookup_sum(stats_map_fd, &key, &gating_slow);
            key = 0;
            bpf_percpu_u64_lookup_sum(stats_map_fd, &key, &total_packets);
            key = 6;
            bpf_percpu_u64_lookup_sum(stats_map_fd, &key, &real_loss);

            {
                std::lock_guard<std::mutex> lock(g_adaptive_gating_mutex);
                g_adaptive_gating->update_kernel_stats(now_ns, gating_slow, total_packets, real_loss);

                /* 更新 Dashboard 显示 */
                if (g_dashboard) {
                    g_dashboard->adaptive_threshold = g_adaptive_gating->current_threshold();
                    g_dashboard->adaptive_phase = static_cast<int>(g_adaptive_gating->phase());
                    g_dashboard->adaptive_miss_rate_pct = static_cast<int>(g_adaptive_gating->current_miss_rate() * 10000);
                    auto [low, high] = g_adaptive_gating->target_range();
                    g_dashboard->adaptive_target_low_pct = static_cast<int>(low * 10000);
                    g_dashboard->adaptive_target_high_pct = static_cast<int>(high * 10000);
                }
            }

            /*
             * 动态采样策略调整：基于模型性能指标
             *
             * 读取内核态混淆矩阵，计算精确率和召回率，
             * 动态调整 ReplayBuffer 的正样本采样权重。
             *
             * 调整策略：
             *   误判多（精确率低）→ 减少正样本训练，让模型学"正常"
             *   漏报多（召回率低）→ 增加正样本训练，让模型学"异常"
             */
            uint64_t tp = 0, fp = 0, fn = 0;
            key = STAT_DEBUG_TP; bpf_percpu_u64_lookup_sum(stats_map_fd, &key, &tp);
            key = STAT_DEBUG_FP; bpf_percpu_u64_lookup_sum(stats_map_fd, &key, &fp);
            key = STAT_DEBUG_FN; bpf_percpu_u64_lookup_sum(stats_map_fd, &key, &fn);

            /* 使用增量计算，只反映最近 1 秒的模型表现 */
            tcp_replay_buffer.update_boost_factor(tp, fp, fn);
            udp_replay_buffer.update_boost_factor(tp, fp, fn);

            /* 混淆矩阵动态控制器：综合 TP/FP/FN/TN 调整决策阈值 */
            if (g_cm_controller) {
                g_cm_controller->update(now_ns);

                /* 同步控制器的 boost 因子到 Dashboard 显示 */
                if (g_dashboard) {
                    auto diag = g_cm_controller->get_diag_info();
                    g_dashboard->cm_dead_zone = diag.dead_zone;
                    g_dashboard->cm_sample_boost = diag.sample_boost;
                    g_dashboard->cm_precision_pct = static_cast<int>(diag.precision * 100);
                    g_dashboard->cm_recall_pct = static_cast<int>(diag.recall * 100);
                    g_dashboard->cm_f1_pct = static_cast<int>(diag.f1 * 100);
                    g_dashboard->cm_mcc_pct = static_cast<int>(diag.mcc * 100);
                }
            }

            last_adaptive_update_ns = now_ns;

            /* 写入 CSV 数据（每秒一次）*/
            if (g_csv_file.is_open()) {
                __u32 key;
                __u64 packets=0, tcp_flows=0, udp_flows=0, predicted=0, high_risk=0;
                __u64 qos=0, loss=0, clones=0, blocked=0;
                __u64 gating_f=0, gating_s=0;
                __u64 tp_val=0, fp_val=0, tn_val=0, fn_val=0;
                __u64 rtt_sum=0, rtt_cnt=0, tp_sum=0, tp_cnt=0;

                /* 读取核心统计 */
                key = STAT_PACKETS; bpf_percpu_u64_lookup_sum(stats_map_fd, &key, &packets);
                key = STAT_TCP_FLOWS; bpf_percpu_u64_lookup_sum(stats_map_fd, &key, &tcp_flows);
                key = STAT_UDP_FLOWS; bpf_percpu_u64_lookup_sum(stats_map_fd, &key, &udp_flows);
                key = STAT_PREDICTED; bpf_percpu_u64_lookup_sum(stats_map_fd, &key, &predicted);
                key = STAT_HIGH_RISK; bpf_percpu_u64_lookup_sum(stats_map_fd, &key, &high_risk);
                key = STAT_QOS_APPLIED; bpf_percpu_u64_lookup_sum(stats_map_fd, &key, &qos);
                key = STAT_REAL_LOSS; bpf_percpu_u64_lookup_sum(stats_map_fd, &key, &loss);
                key = STAT_CLONE_SENT; bpf_percpu_u64_lookup_sum(stats_map_fd, &key, &clones);
                key = STAT_CLONE_BLOCKED; bpf_percpu_u64_lookup_sum(stats_map_fd, &key, &blocked);

                /* 读取门控统计 */
                key = STAT_GATING_FAST_PATH; bpf_percpu_u64_lookup_sum(stats_map_fd, &key, &gating_f);
                key = STAT_GATING_SLOW_PATH; bpf_percpu_u64_lookup_sum(stats_map_fd, &key, &gating_s);

                /* 读取混淆矩阵 */
                key = STAT_DEBUG_TP; bpf_percpu_u64_lookup_sum(stats_map_fd, &key, &tp_val);
                key = STAT_DEBUG_FP; bpf_percpu_u64_lookup_sum(stats_map_fd, &key, &fp_val);
                key = STAT_DEBUG_TN; bpf_percpu_u64_lookup_sum(stats_map_fd, &key, &tn_val);
                key = STAT_DEBUG_FN; bpf_percpu_u64_lookup_sum(stats_map_fd, &key, &fn_val);

                /* 读取 RTT 和吞吐量 */
                key = STAT_RTT_SUM_US; bpf_percpu_u64_lookup_sum(stats_map_fd, &key, &rtt_sum);
                key = STAT_RTT_COUNT; bpf_percpu_u64_lookup_sum(stats_map_fd, &key, &rtt_cnt);
                key = STAT_THROUGHPUT_SUM; bpf_percpu_u64_lookup_sum(stats_map_fd, &key, &tp_sum);
                key = STAT_THROUGHPUT_COUNT; bpf_percpu_u64_lookup_sum(stats_map_fd, &key, &tp_cnt);

                /* 计算派生指标 */
                float fast_pct = (gating_f + gating_s > 0) ? gating_f * 100.0f / (gating_f + gating_s) : 0;
                float prec = (tp_val + fp_val > 0) ? tp_val * 100.0f / (tp_val + fp_val) : 0;
                float recall = (tp_val + fn_val > 0) ? tp_val * 100.0f / (tp_val + fn_val) : 0;
                float f1 = (prec + recall > 0) ? 2 * prec * recall / (prec + recall) : 0;
                float rtt_ms = (rtt_cnt > 0) ? rtt_sum / 1000.0f / rtt_cnt : 0;
                float tp_mbps = (tp_cnt > 0) ? tp_sum / 1000.0f / tp_cnt : 0;

                /* 计算训练速率 */
                static int last_train = 0;
                int current_train_count = train_count.load(std::memory_order_relaxed);
                int train_rate = current_train_count - last_train;
                last_train = current_train_count;

                const uint64_t publish_attempts =
                    model_publish_attempts.load(std::memory_order_relaxed);
                const uint64_t publish_failures =
                    model_publish_failures.load(std::memory_order_relaxed);
                const uint64_t publishes =
                    model_publish_count.load(std::memory_order_relaxed);
                static uint64_t last_publishes = 0;
                const uint64_t publish_rate = publishes - last_publishes;
                last_publishes = publishes;
                const float inference_trigger_pct =
                    packets > 0 ? predicted * 100.0f / packets : 0.0f;
                const uint32_t active_slot = g_model_publisher
                    ? g_model_publisher->active_slot() : 0;
                const uint32_t generation = g_model_publisher
                    ? g_model_publisher->generation() : 0;

                /* 写入 CSV 行 */
                g_csv_file << now_ns / 1000000000 << ","
                           << packets << "," << tcp_flows << "," << udp_flows << ","
                           << predicted << "," << high_risk << "," << qos << "," << loss << "," << clones << "," << blocked << ","
                           << rtt_ms << "," << tp_mbps << ","
                           << current_train_count << "," << train_rate << ","
                           << predicted << "," << inference_trigger_pct << ","
                           << publish_attempts << "," << publish_failures << ","
                           << publishes << "," << publish_rate << ","
                           << active_slot << "," << generation << ","
                           << fast_pct << "," << gating_f << "," << gating_s << ","
                           << tp_val << "," << fp_val << "," << tn_val << "," << fn_val << ","
                           << prec << "," << recall << "," << f1 << ","
                           << (g_ai_enabled ? 1 : 0) << ","
                           << (g_online_training_enabled ? 1 : 0) << "\n";

                /* 每 10 秒 flush 一次，减少 I/O 阻塞 */
                static int csv_counter = 0;
                if (++csv_counter >= 10) {
                    g_csv_file.flush();
                    csv_counter = 0;
                }
            }

            /* 处理实验阶段切换请求（来自 SIGUSR1 信号）*/
            if (phase_change_request.load(std::memory_order_relaxed) > 0) {
                phase_change_request.store(0, std::memory_order_relaxed);
                if (g_dashboard) {
                    const char* current = g_dashboard->get_phase_name();
                    if (strcmp(current, "BASELINE") == 0) {
                        g_dashboard->set_experiment_phase(ExperimentData::TREATMENT);
                    } else if (strcmp(current, "TREATMENT") == 0) {
                        g_dashboard->set_experiment_phase(ExperimentData::RECOVERY);
                    }
                }
            }
        }
    }

    /* 阶段9: 清理和退出 */
    g_ingestion_done.store(true, std::memory_order_release);
    trainer_thread.join();

    if (g_dashboard) {
        g_dashboard->stop();
    }

    std::cout << "\n\nShutting down..." << std::endl;

    /* 保存权重到文件（仅在预热完成后才持久化，避免下次启动跳过预热）*/
    if (nn_engine && !warmup_mode.load(std::memory_order_acquire)) {
        if (nn_engine->save_to_file(WEIGHT_FILE_PATH)) {
            std::cout << "Weights saved to " << WEIGHT_FILE_PATH << std::endl;
        } else {
            std::cerr << "Warning: Failed to save weights to " << WEIGHT_FILE_PATH << std::endl;
        }
    } else if (warmup_mode.load(std::memory_order_acquire)) {
        std::cout << "Warmup incomplete, weights not saved." << std::endl;
    }

    if (g_probe) {
        g_probe->stop();
        probe_thread.join();
    }

    budget_thread.join();

    // print_stats();  /* 已禁用，改用 CSV 输出 */

    if (g_csv_file.is_open()) {
        g_csv_file.close();
        std::cout << "[CSV] Log file closed" << std::endl;
    }

    cleanup_tc();
    ring_buffer__free(rb);
    bpf_object__close(obj);

    /* unique_ptr 会自动释放资源，无需手动 delete */

    std::cout << "NetPredictor stopped. Total training samples: "
              << train_count.load(std::memory_order_relaxed) << std::endl;

    return 0;
}

/*
 * 程序执行流程总结
 *
 * 1. 初始化阶段：
 *    - 设置随机数种子，创建神经网络
 *    - 解析命令行参数获取网卡名
 *
 * 2. eBPF 加载阶段：
 *    - 打开并加载 eBPF 对象文件
 *    - 获取各个 BPF Map 的文件描述符
 *    - 初始化策略和权重
 *
 * 3. 挂载阶段：
 *    - 使用 libbpf TC API 将 eBPF 程序挂载到网卡出口
 *
 * 4. 运行阶段（主循环）：
 *    - 轮询 RingBuffer 接收内核数据
 *    - 执行在线学习
 *    - 定期更新内核权重
 *
 * 5. 退出阶段：
 *    - 响应 Ctrl+C 信号优雅退出
 *    - 打印统计信息
 *    - 清理所有资源
 *
 * 数据流：
 *
 *   [内核] --RingBuffer--> [SPSC high/low queues] --> [trainer_thread]
 *                                                    --训练--> [nn_engine]
 *                                                    --权重更新--> [weight_map] --> [内核]
 */

/*
 * TinyNN.h - 轻量级神经网络实现
 *
 * 本文件实现了一个专为在线学习设计的微型神经网络（TinyML），是 NetPredictor
 * 系统的核心 AI 组件。该网络在用户态使用浮点数进行精确训练，然后将权重
 * 量化为定点数格式同步到内核态执行推理。
 *
 * 网络架构：
 *
 *   ┌─────────────────────────────────────────────────────────────────────┐
 *   │                    三层全连接神经网络（MLP）                         │
 *   │                                                                     │
 *   │   输入层          隐藏层              输出层                         │
 *   │   [7维]           [8维]               [1维]                         │
 *   │                                                                     │
 *   │   ○ ─┐                                                              │
 *   │   ○ ─┼─→ ○ ─┐                                                       │
 *   │   ○ ─┼─→ ○ ─┼─→ ○  → 风险概率                                       │
 *   │   ○ ─┼─→ ○ ─┤     (0-100%)                                          │
 *   │   ○ ─┼─→...─┘                                                       │
 *   │   ○ ─┘                                                              │
 *   │   W1[7×8]     W2[8×1]                                               │
 *   │   b1[8]       b2[1]                                                 │
 *   │   ReLU        Sigmoid                                               │
 *   └─────────────────────────────────────────────────────────────────────┘
 *
 * 核心功能：
 *
 *   1. Xavier 初始化：使每层输出方差大致相等，避免梯度消失或爆炸
 *   2. 前向传播：计算 h = ReLU(W1·x + b1)，y = Sigmoid(W2·h + b2)
 *   3. 反向传播：使用 BCE 损失函数的梯度进行 SGD 优化
 *   4. 权重量化：float32 与 int16 之间的双向转换
 *
 * 参数统计：
 *
 *   - W1: 7×8 = 56 个权重
 *   - b1: 8 个偏置
 *   - W2: 8×1 = 8 个权重
 *   - b2: 1 个偏置
 *   - 总计: 73 个可训练参数
 *
 * 许可证: GNU Affero General Public License v3.0 或更高版本
 */

#ifndef __TINYNN_H__
#define __TINYNN_H__

/* --------------------------------------------------------------------------
 * 标准库头文件
 * -------------------------------------------------------------------------- */

#include <cmath>         /* 数学函数：std::exp, std::sqrt */
#include <random>        /* 随机数生成：std::mt19937, std::uniform_real_distribution */
#include <cstring>       /* 内存操作：std::memset */
#include <iostream>      /* 输入输出：std::cout, std::endl */
#include <fstream>       /* 文件 I/O：std::ifstream, std::ofstream */
#include <sys/stat.h>    /* 目录操作：mkdir */
#include <cerrno>        /* 错误码：errno */
#include <string>        /* 字符串：std::string */

#include "../common.h"   /* 共享定义：INPUT_DIM, HIDDEN_DIM, model_weights */

/* --------------------------------------------------------------------------
 * TinyNN 类定义
 *
 * 一个极简的全连接神经网络实现，专为在线学习设计。
 * 支持用户态浮点训练和内核态定点推理的双模式运行。
 * -------------------------------------------------------------------------- */

class TinyNN {
public:
    /* ----------------------------------------------------------------------
     * 神经网络权重（浮点数格式）
     *
     * 用户态使用 float32 进行精确训练，避免量化误差累积。
     * ---------------------------------------------------------------------- */

    float w1[INPUT_DIM][HIDDEN_DIM];   /* 第一层权重矩阵 [7×8] */
    float b1[HIDDEN_DIM];              /* 第一层偏置向量 [8] */
    float w2[HIDDEN_DIM][OUTPUT_DIM];  /* 第二层权重矩阵 [8×1] */
    float b2[OUTPUT_DIM];              /* 第二层偏置向量 [1] */

    /* ----------------------------------------------------------------------
     * 训练超参数
     * ---------------------------------------------------------------------- */

    float learning_rate;               /* 学习率，控制权重更新步长 */

    /* ----------------------------------------------------------------------
     * 中间计算结果（用于反向传播）
     * ---------------------------------------------------------------------- */

    float hidden[HIDDEN_DIM];          /* 隐藏层激活值 */
    float output;                      /* 输出层激活值（0-100）*/

    /* ----------------------------------------------------------------------
     * 构造函数 - Xavier 初始化
     *
     * Xavier 初始化（又称 Glorot 初始化）是一种科学的权重初始化方法。
     * 其核心思想是使每层输出的方差大致相等，从而避免深层网络中的
     * 梯度消失或梯度爆炸问题。
     *
     * 数学原理：
     *   权重从均匀分布 U(-sqrt(2/n), sqrt(2/n)) 中采样，其中 n 是输入维度。
     *   这样设计可以保证前向传播时信号不会逐层衰减或放大。
     *
     * 参数：
     *   lr - 学习率，默认 0.01
     * ---------------------------------------------------------------------- */

    TinyNN(float lr = 0.01f)
        : learning_rate(lr),
          output(0.0f)
    {
        /* 计算 Xavier 缩放因子 */
        float scale1 = std::sqrt(2.0f / INPUT_DIM);   /* 第一层：sqrt(2/7) ≈ 0.535 */
        float scale2 = std::sqrt(2.0f / HIDDEN_DIM);  /* 第二层：sqrt(2/8) ≈ 0.5 */
        /*  为什么是 sqrt(2/n)？
         *  数学推导：
         * - 输入 x 的方差是 Var(x) 
         * - 输出 y = Σ(w×x)，有 n 个求和项
         * - 若 w 从 [-a, +a] 均匀分布，则 Var(w) = a²/3  
         * - 要让 Var(y) = Var(x)（方差不变），需要 n × Var(w) × Var(x) = Var(x)
         * - 解得 Var(w) = 1/n，即 a = sqrt(3/n)
         *  加上 ReLU 激活会砍掉一半（负数变 0），所以用 sqrt(2×3/n) ≈ sqrt(2/n)
         */

        /* 使用 Mersenne Twister 随机数生成器
         * 
         * 相比 rand() 的优势：
         *   1. 线程安全：每个实例拥有独立的随机状态
         *   2. 高质量：周期长达 2^19937-1，通过所有统计测试
         *   3. 可重现：使用固定种子可复现训练过程
         */
        std::random_device rd;   /* 硬件熵源，用于生成种子 */
        std::mt19937 gen(rd());  /* Mersenne Twister 引擎 */
        std::uniform_real_distribution<float> dist1(-scale1, scale1);
        std::uniform_real_distribution<float> dist2(-scale2, scale2);

        /* 初始化第一层权重：从 [-scale1, scale1) 均匀分布采样 */
        for (int i = 0; i < INPUT_DIM; i++) {
            for (int h = 0; h < HIDDEN_DIM; h++) {
                w1[i][h] = dist1(gen);
            }
        }

        /* 初始化第一层偏置和第二层权重 */
        for (int h = 0; h < HIDDEN_DIM; h++) {
            b1[h] = 0.0f;  /* 偏置初始化为零是常见做法 */

            for (int o = 0; o < OUTPUT_DIM; o++) {
                w2[h][o] = dist2(gen);
            }
        }

        /* 初始化第二层偏置 */
        for (int o = 0; o < OUTPUT_DIM; o++) {
            b2[o] = 0.0f;
        }

        /* 清零隐藏层缓存 */
        std::memset(hidden, 0, sizeof(hidden));
    }

    /* ----------------------------------------------------------------------
     * 激活函数及其导数
     * ---------------------------------------------------------------------- */

    /*
     * relu - ReLU 激活函数（Rectified Linear Unit）
     *
     * 数学公式：f(x) = max(0, x)
     *
     * ReLU 是深度学习中最常用的激活函数，具有以下优点：
     *   - 计算简单高效，只需一次比较操作
     *   - 正区间梯度恒为 1，有效缓解梯度消失问题
     *   - 产生稀疏激活，提高网络的表达能力
     */
    static float relu(float x) {
        return x > 0 ? x : 0;
    }

    /*
     * relu_derivative - ReLU 导数
     *
     * 数学公式：f'(x) = 1 (x > 0), 0 (x ≤ 0)
     *
     * 注意：x = 0 处导数数学上不存在，这里定义为 0，实践中不影响训练效果。
     */
    static float relu_derivative(float x) {
        return x > 0 ? 1.0f : 0.0f;
    }

    /*
     * sigmoid - Sigmoid 激活函数
     *
     * 数学公式：f(x) = 1 / (1 + e^(-x))
     *
     * Sigmoid 函数将任意实数映射到 (0, 1) 区间，非常适合表示概率。
     * 本网络在输出层使用 Sigmoid，将预测结果解释为丢包风险概率。
     */
    static float sigmoid(float x) {
        return 1.0f / (1.0f + std::exp(-x));
    }

    /*
     * float_to_short - 浮点数转定点数（带溢出保护）
     *
     * 将 float32 权重量化为 int16 格式，供内核态 eBPF 程序使用。
     * 量化公式：int16_weight = float_weight × SCALE_FACTOR (256)
     */
    static short float_to_short(float val) {
        float scaled = val * SCALE_FACTOR;
        if (scaled > 32767.0f) return 32767;    /* 正溢出保护 */
        if (scaled < -32768.0f) return -32768;  /* 负溢出保护 */
        return (short)scaled;
    }

    /* ----------------------------------------------------------------------
     * forward - 前向传播
     *
     * 计算给定输入的网络输出，同时保存中间结果供反向传播使用。
     *
     * 计算流程：
     *   第一层：z1 = W1·x + b1，h = ReLU(z1)
     *   第二层：z2 = W2·h + b2，y = Sigmoid(z2) × 100
     *
     * 参数：
     *   input - 输入特征数组 [INPUT_DIM]
     *
     * 返回值：
     *   预测的风险概率（0-100）
     * ---------------------------------------------------------------------- */

    float forward(const float input[INPUT_DIM]) {
        /* 第一层：输入层 → 隐藏层 */
        for (int h = 0; h < HIDDEN_DIM; h++) {
            float sum = b1[h];
            for (int i = 0; i < INPUT_DIM; i++) {
                sum += input[i] * w1[i][h];
            }
            hidden[h] = relu(sum);
        }

        /* 第二层：隐藏层 → 输出层 */
        float out = b2[0];
        for (int h = 0; h < HIDDEN_DIM; h++) {
            out += hidden[h] * w2[h][0];
        }

        /* 应用 Sigmoid 激活并缩放到 0-100 */
        output = sigmoid(out) * 100.0f;
        return output;
    }

    /* ----------------------------------------------------------------------
     * train - 反向传播训练
     *
     * 使用随机梯度下降（SGD）算法更新权重，最小化预测值与目标值的误差。
     *
     * 算法流程：
     *   1. 前向传播计算预测值
     *   2. 计算输出层误差和梯度
     *   3. 反向传播误差到隐藏层
     *   4. 更新所有权重和偏置
     *
     * 损失函数：
     *   本实现使用二元交叉熵（BCE）损失函数的梯度。BCE 损失的导数具有
     *   一个重要特性：它能够天然抵消 Sigmoid 导数，使得最终梯度直接
     *   等于误差值（y - t），避免了 Sigmoid 饱和区的梯度消失问题。
     *
     *   数学推导：
     *     BCE: L = -[t·log(y) + (1-t)·log(1-y)]
     *     dL/dy = (y-t) / [y·(1-y)]
     *     dL/dz = dL/dy × dy/dz = (y-t) / [y·(1-y)] × y·(1-y) = (y-t)
     *
     * 参数：
     *   input  - 输入特征数组 [INPUT_DIM]
     *   target - 目标值（0-100）
     * ---------------------------------------------------------------------- */

    void train(const float input[INPUT_DIM], float target) {
        /* 步骤 1：前向传播 */
        forward(input);

        /* 步骤 2：计算输出层误差（归一化到 0-1 范围）*/
        float output_normalized = output / 100.0f;
        float target_normalized = target / 100.0f;
        float output_delta = output_normalized - target_normalized;
        /* output_delta 是预测值与目标值的差值，范围通常在 [-1, 1] 之间（也可能是NaN，Inf，所以需要裁剪） */

        /*
         * 步骤 2.5：梯度裁剪
         *
         * 在线学习场景下，单个异常样本可能产生极大梯度，导致权重剧变。
         * 通过限制输出层梯度的幅度，可以有效防止这种情况。
         *
         * 裁剪阈值 1.0 的含义：
         *   output_delta 的理论范围是 [-1, 1]（对应预测 0%/100% vs 真实 100%/0%）
         *   阈值 1.0 意味着只裁剪超出理论范围的异常值（如数值计算误差）
         *   实际中正常样本的 output_delta 通常在 [-0.5, 0.5] 范围内
         */
        constexpr float GRAD_CLIP_THRESHOLD = 1.0f;
        if (output_delta > GRAD_CLIP_THRESHOLD) output_delta = GRAD_CLIP_THRESHOLD;
        if (output_delta < -GRAD_CLIP_THRESHOLD) output_delta = -GRAD_CLIP_THRESHOLD;

        /* 步骤 3：反向传播误差到隐藏层 */
        float hidden_delta[HIDDEN_DIM];
        for (int h = 0; h < HIDDEN_DIM; h++) {
            float error = output_delta * w2[h][0];
            hidden_delta[h] = error * relu_derivative(hidden[h]);
        /* relu_derivative(hidden[h]) 是隐藏层激活值的导数*/
        }

        /* 步骤 4：更新第二层权重和偏置 */
        for (int h = 0; h < HIDDEN_DIM; h++) {
            w2[h][0] -= learning_rate * output_delta * hidden[h];
        /* learning_rate 是学习率*/
        }
        b2[0] -= learning_rate * output_delta;

        /* 步骤 5：更新第一层权重和偏置 */
        for (int i = 0; i < INPUT_DIM; i++) {
            for (int h = 0; h < HIDDEN_DIM; h++) {
                w1[i][h] -= learning_rate * hidden_delta[h] * input[i];
            }
        }
        for (int h = 0; h < HIDDEN_DIM; h++) {
            b1[h] -= learning_rate * hidden_delta[h];
        }
    }

    /* ----------------------------------------------------------------------
     * export_weights - 导出权重为内核可用的定点数格式
     *
     * 将 float32 权重量化为 int16，供 eBPF 程序使用。
     * 量化公式：int16_weight = float_weight × SCALE_FACTOR
     *
     * 参数：
     *   kernel_weights - 指向 model_weights 结构体的指针
     * ---------------------------------------------------------------------- */

    void export_weights(struct model_weights *kernel_weights) const {
        for (int i = 0; i < INPUT_DIM; i++) {
            for (int h = 0; h < HIDDEN_DIM; h++) {
                kernel_weights->w1[i][h] = float_to_short(w1[i][h]);
                /* float_to_short() 浮点数转定点数*/
            }
        }

        for (int h = 0; h < HIDDEN_DIM; h++) {
            kernel_weights->b1[h] = float_to_short(b1[h]);
            for (int o = 0; o < OUTPUT_DIM; o++) {
                kernel_weights->w2[h][o] = float_to_short(w2[h][o]);
            }
        }

        for (int o = 0; o < OUTPUT_DIM; o++) {
            kernel_weights->b2[o] = float_to_short(b2[o]);
        }
    }

    /* ----------------------------------------------------------------------
     * import_weights - 从内核格式导入权重
     *
     * 将 int16 定点数转换回 float32 格式，用于调试或恢复模型状态。
     * 反量化公式：float_weight = int16_weight / SCALE_FACTOR
     *
     * 参数：
     *   kernel_weights - 指向 model_weights 结构体的常量指针
     * ---------------------------------------------------------------------- */

    void import_weights(const struct model_weights *kernel_weights) {
        for (int i = 0; i < INPUT_DIM; i++) {
            for (int h = 0; h < HIDDEN_DIM; h++) {
                w1[i][h] = (float)kernel_weights->w1[i][h] / SCALE_FACTOR;
            }
        }

        for (int h = 0; h < HIDDEN_DIM; h++) {
            b1[h] = (float)kernel_weights->b1[h] / SCALE_FACTOR;
            for (int o = 0; o < OUTPUT_DIM; o++) {
                w2[h][o] = (float)kernel_weights->w2[h][o] / SCALE_FACTOR;
            }
        }

        for (int o = 0; o < OUTPUT_DIM; o++) {
            b2[o] = (float)kernel_weights->b2[o] / SCALE_FACTOR;
        }
    }

    /* ----------------------------------------------------------------------
     * print_info - 打印模型配置信息
     *
     * 输出网络结构和参数统计，用于调试和用户界面显示。
     * ---------------------------------------------------------------------- */

    void print_info() const {
        std::cout << "=== TinyNN Model Info ===" << std::endl;
        std::cout << "Input dim: " << INPUT_DIM << std::endl;
        std::cout << "Hidden dim: " << HIDDEN_DIM << std::endl;
        std::cout << "Output dim: " << OUTPUT_DIM << std::endl;
        std::cout << "Learning rate: " << learning_rate << std::endl;
        std::cout << "Scale factor: " << SCALE_FACTOR << std::endl;

        int total_params = INPUT_DIM * HIDDEN_DIM + HIDDEN_DIM +
                           HIDDEN_DIM * OUTPUT_DIM + OUTPUT_DIM;
        std::cout << "Total parameters: " << total_params << std::endl;
    }

    /* ----------------------------------------------------------------------
     * save_to_file - 保存权重到文件
     *
     * 将神经网络的所有权重保存到二进制文件中，用于持久化存储。
     * 如果目录不存在，会自动创建。
     *
     * 文件格式（二进制）：
     *   - w1[INPUT_DIM][HIDDEN_DIM]: 第一层权重
     *   - b1[HIDDEN_DIM]: 第一层偏置
     *   - w2[HIDDEN_DIM][OUTPUT_DIM]: 第二层权重
     *   - b2[OUTPUT_DIM]: 第二层偏置
     *   - learning_rate: 学习率
     *
     * 参数：
     *   path - 文件完整路径
     *
     * 返回值：
     *   true - 保存成功
     *   false - 保存失败
     * ---------------------------------------------------------------------- */

    bool save_to_file(const std::string& path) const {
        /* 创建目录（如果不存在）*/
        size_t last_slash = path.rfind('/');
        if (last_slash != std::string::npos) {
            std::string dir = path.substr(0, last_slash);
            if (mkdir(dir.c_str(), 0755) != 0 && errno != EEXIST) {
                std::cerr << "[TinyNN] Failed to create directory: " << dir << std::endl;
                return false;
            }
        }

        /* 写入权重文件 */
        std::ofstream file(path, std::ios::binary);
        if (!file.is_open()) {
            std::cerr << "[TinyNN] Failed to open file for writing: " << path << std::endl;
            return false;
        }

        /* 写入魔数和版本号，用于文件格式验证 */
        const uint32_t magic = 0x4E4E5459;  /* "TYNN" 倒序 */
        const uint32_t version = 1;
        file.write(reinterpret_cast<const char*>(&magic), sizeof(magic));
        file.write(reinterpret_cast<const char*>(&version), sizeof(version));

        /* 写入权重 */
        file.write(reinterpret_cast<const char*>(w1), sizeof(w1));
        file.write(reinterpret_cast<const char*>(b1), sizeof(b1));
        file.write(reinterpret_cast<const char*>(w2), sizeof(w2));
        file.write(reinterpret_cast<const char*>(b2), sizeof(b2));
        file.write(reinterpret_cast<const char*>(&learning_rate), sizeof(learning_rate));
        /* reinterpret_cast<const char*>() 是类型转换，强制把float32转换为char* */

        if (!file.good()) {
            std::cerr << "[TinyNN] Error writing to file: " << path << std::endl;
            return false;
        }

        return true;
    }

    /* ----------------------------------------------------------------------
     * load_from_file - 从文件加载权重
     *
     * 从二进制文件中读取神经网络的所有权重。
     *
     * 参数：
     *   path - 文件完整路径
     *
     * 返回值：
     *   true - 加载成功
     *   false - 文件不存在或格式错误
     * ---------------------------------------------------------------------- */

    bool load_from_file(const std::string& path) {
        std::ifstream file(path, std::ios::binary);
        if (!file.is_open()) {
            /* 文件不存在不是错误，只是需要新建 */
            return false;
        }

        /* 验证魔数和版本号 */
        uint32_t magic = 0, version = 0;
        file.read(reinterpret_cast<char*>(&magic), sizeof(magic));
        file.read(reinterpret_cast<char*>(&version), sizeof(version));

        if (magic != 0x4E4E5459) {
            std::cerr << "[TinyNN] Invalid file format (bad magic number)" << std::endl;
            return false;
        }

        if (version != 1) {
            std::cerr << "[TinyNN] Unsupported file version: " << version << std::endl;
            return false;
        }

        /* 读取权重 */
        file.read(reinterpret_cast<char*>(w1), sizeof(w1));
        file.read(reinterpret_cast<char*>(b1), sizeof(b1));
        file.read(reinterpret_cast<char*>(w2), sizeof(w2));
        file.read(reinterpret_cast<char*>(b2), sizeof(b2));
        file.read(reinterpret_cast<char*>(&learning_rate), sizeof(learning_rate));

        if (!file.good()) {
            std::cerr << "[TinyNN] Error reading from file: " << path << std::endl;
            return false;
        }

        return true;
    }
};

#endif /* TINYNN_H */

/*
 * TinyNN 设计总结
 *
 * 网络结构：
 *   输入[7] → W1[7×8] → 隐藏[8] → W2[8×1] → 输出[1]
 *              +b1[8]              +b2[1]
 *              ReLU                Sigmoid×100
 *
 * 参数统计：
 *   - W1: 7×8 = 56 个参数
 *   - b1: 8 个参数
 *   - W2: 8×1 = 8 个参数
 *   - b2: 1 个参数
 *   - 总计: 73 个参数
 *
 * 内存占用：
 *   - 用户态（float32）: 73 × 4 = 292 字节
 *   - 内核态（int16）: 73 × 2 = 146 字节
 *
 * 关键设计决策：
 *   1. Xavier 初始化避免梯度消失或爆炸
 *   2. 隐藏层使用 ReLU（计算简单，效果好）
 *   3. 输出层使用 Sigmoid（将输出限制在 0-100）
 *   4. BCE 损失函数避免 Sigmoid 饱和区梯度消失
 *   5. int16 量化减少内核内存占用
 *   6. 溢出保护确保量化不会产生错误值
 *
 * 训练特点：
 *   - 在线学习：每收到一个样本立即更新权重
 *   - SGD 优化：简单高效，适合流式数据
 *   - 定期同步：每 50 个样本更新内核权重
 */

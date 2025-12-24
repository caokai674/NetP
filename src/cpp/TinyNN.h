/*
 * NetPredictor: Kernel-Level Edge Intelligence for Network Congestion Prediction
 * 基于内核态边缘智能的网络拥塞预判与主动补偿系统
 *
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU Affero General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU Affero General Public License for more details.
 */

// ============================================================================
// src/cpp/TinyNN.h
// 文件功能: 轻量级神经网络实现 - 用户态浮点训练
//
// 这是NetPredictor的神经网络核心实现，包含:
// 1. 神经网络权重初始化 (Xavier初始化)
// 2. 前向传播 (Forward Propagation)
// 3. 反向传播训练 (Backpropagation)
// 4. 权重导出/导入 (float <-> int16 转换)
//
// 网络架构:
// 输入层 (4维) -> 隐藏层 (8维, ReLU激活) -> 输出层 (1维, Sigmoid激活)
//
// 数学基础:
// - 前向传播: h = ReLU(W1*x + b1), y = sigmoid(W2*h + b2)
// - 损失函数: MSE (Mean Squared Error)
// - 优化算法: SGD (Stochastic Gradient Descent)
// ============================================================================

#ifndef __TINYNN_H__     // 头文件保护宏 - 开始
#define __TINYNN_H__     // 防止头文件被重复包含

// ============================================================================
// 标准库头文件
// ============================================================================

#include <cmath>         // 数学函数库
                         // 提供: std::exp (指数函数), std::sqrt (平方根)

#include <cstdlib>       // C标准库
                         // 提供: rand(), RAND_MAX (用于权重随机初始化)

#include <cstring>       // C字符串/内存操作
                         // 提供: std::memset (内存清零)

#include <iostream>      // C++输入输出
                         // 提供: std::cout, std::endl

#include "../common.h"   // 共享头文件
                         // 提供: INPUT_DIM, HIDDEN_DIM, OUTPUT_DIM, SCALE_FACTOR
                         // 提供: struct model_weights

// ============================================================================
// TinyNN 类定义
// 一个极简的全连接神经网络实现，专为在线学习设计
// ============================================================================

class TinyNN {
public:
    // ========================================================================
    // 成员变量: 神经网络权重 (浮点数格式)
    // 用户态使用浮点数进行精确训练
    // ========================================================================

    float w1[INPUT_DIM][HIDDEN_DIM];   // 第1层权重矩阵 [4×8]
                                        // w1[i][h]: 从输入神经元i到隐藏神经元h的权重
                                        // 总共 4×8 = 32 个权重

    float b1[HIDDEN_DIM];              // 第1层偏置向量 [8]
                                        // b1[h]: 隐藏神经元h的偏置项
                                        // 偏置允许神经元在输入为0时也能产生非零输出

    float w2[HIDDEN_DIM][OUTPUT_DIM];  // 第2层权重矩阵 [8×1]
                                        // w2[h][0]: 从隐藏神经元h到输出的权重
                                        // 总共 8×1 = 8 个权重

    float b2[OUTPUT_DIM];              // 第2层偏置向量 [1]
                                        // b2[0]: 输出神经元的偏置项

    // ========================================================================
    // 成员变量: 训练超参数
    // ========================================================================

    float learning_rate;               // 学习率 (η)
                                        // 控制每次权重更新的步长
                                        // 太大会震荡，太小会收敛慢
                                        // 典型值: 0.001 ~ 0.1

    // ========================================================================
    // 成员变量: 中间计算结果 (用于反向传播)
    // ========================================================================

    float hidden[HIDDEN_DIM];          // 隐藏层激活值
                                        // 存储前向传播的中间结果
                                        // 反向传播时需要使用

    float output;                      // 输出层激活值
                                        // 最终预测结果 (0-100)

    // ========================================================================
    // 构造函数
    // 初始化所有权重和偏置
    // ========================================================================

    TinyNN(float lr = 0.01f)           // 参数: 学习率，默认0.01
        : learning_rate(lr),           // 初始化学习率
          output(0.0f)                 // 初始化输出为0
    {
        // --------------------------------------------------------------------
        // Xavier初始化 (又称Glorot初始化)
        // 原理: 使每层输出的方差大致相等，避免梯度消失/爆炸
        // 公式: W ~ U(-sqrt(2/n), sqrt(2/n))，其中n是输入维度
        // --------------------------------------------------------------------

        // 第1层缩放因子: sqrt(2 / 输入维度)
        float scale1 = std::sqrt(2.0f / INPUT_DIM);  // sqrt(2/5) ≈ 0.632

        // 第2层缩放因子: sqrt(2 / 隐藏层维度)
        float scale2 = std::sqrt(2.0f / HIDDEN_DIM); // sqrt(2/8) ≈ 0.5

        // 初始化第1层权重
        for (int i = 0; i < INPUT_DIM; i++) {
            for (int h = 0; h < HIDDEN_DIM; h++) {
                // rand()/RAND_MAX 生成 [0,1) 的随机数
                // 减0.5后变成 [-0.5, 0.5)
                // 乘以2变成 [-1, 1)
                // 乘以scale1变成 [-scale1, scale1)
                w1[i][h] = ((float)rand() / RAND_MAX - 0.5f) * 2.0f * scale1;
            }
        }

        // 初始化第1层偏置为0 (这是常见做法)
        // 初始化第2层权重
        for (int h = 0; h < HIDDEN_DIM; h++) {
            b1[h] = 0.0f;              // 偏置初始化为0

            for (int o = 0; o < OUTPUT_DIM; o++) {
                w2[h][o] = ((float)rand() / RAND_MAX - 0.5f) * 2.0f * scale2;
            }
        }

        // 初始化第2层偏置为0
        for (int o = 0; o < OUTPUT_DIM; o++) {
            b2[o] = 0.0f;
        }

        // 清零隐藏层缓存
        std::memset(hidden, 0, sizeof(hidden));
    }

    // ========================================================================
    // 静态辅助函数: 激活函数及其导数
    // ========================================================================

    // ------------------------------------------------------------------------
    // ReLU激活函数 (Rectified Linear Unit)
    // 公式: f(x) = max(0, x)
    //
    // 优点:
    // - 计算简单高效
    // - 缓解梯度消失问题 (正区间梯度恒为1)
    // - 产生稀疏激活 (负输入输出为0)
    //
    // 参数: x - 输入值
    // 返回: max(0, x)
    // ------------------------------------------------------------------------
    static float relu(float x) {
        return x > 0 ? x : 0;          // 三元运算符实现
    }

    // ------------------------------------------------------------------------
    // ReLU导数
    // 公式: f'(x) = 1 if x > 0 else 0
    //
    // 注意: x=0处导数不存在，这里定义为0
    // 在实践中不影响训练效果
    //
    // 参数: x - 输入值 (通常是ReLU的输出)
    // 返回: 导数值 (0或1)
    // ------------------------------------------------------------------------
    static float relu_derivative(float x) {
        return x > 0 ? 1.0f : 0.0f;    // 正区间导数为1，其他为0
    }

    // ------------------------------------------------------------------------
    // Sigmoid激活函数
    // 公式: f(x) = 1 / (1 + e^(-x))
    //
    // 特点:
    // - 输出范围 (0, 1)，适合表示概率
    // - 平滑可导，处处可微
    // - 两端饱和，可能导致梯度消失
    //
    // 用途: 输出层激活，将输出压缩到概率范围
    //
    // 参数: x - 输入值
    // 返回: (0, 1) 之间的概率值
    // ------------------------------------------------------------------------
    static float sigmoid(float x) {
        return 1.0f / (1.0f + std::exp(-x));  // 标准Sigmoid公式
        // 注意: 当x很大或很小时可能有数值稳定性问题
        // 本项目输入范围有限，不需要特殊处理
    }

    // ------------------------------------------------------------------------
    // 浮点数转定点数 (带溢出保护)
    // 将float权重转换为int16格式，供内核使用
    //
    // 原理:
    // 1. 乘以SCALE_FACTOR (256) 放大
    // 2. 截断到int16范围 [-32768, 32767]
    //
    // 参数: val - 浮点数值
    // 返回: 量化后的int16值
    // ------------------------------------------------------------------------
    static short float_to_short(float val) {
        float scaled = val * SCALE_FACTOR;     // 放大256倍

        // 溢出保护: 限制在int16范围内
        if (scaled > 32767.0f) return 32767;   // 正溢出
        if (scaled < -32768.0f) return -32768; // 负溢出

        return (short)scaled;                  // 正常情况直接截断
    }

    // ========================================================================
    // 前向传播 (Forward Propagation)
    // 计算给定输入的网络输出
    //
    // 计算流程:
    // 1. 第1层: z1 = W1 * x + b1, h = ReLU(z1)
    // 2. 第2层: z2 = W2 * h + b2, y = sigmoid(z2) * 100
    //
    // 参数: input - 输入特征数组 [INPUT_DIM]
    // 返回: 预测的风险概率 (0-100)
    // ========================================================================
    float forward(const float input[INPUT_DIM]) {
        // --------------------------------------------------------------------
        // Layer 1: 输入层 -> 隐藏层
        // 对每个隐藏神经元: h[h] = ReLU(sum(w1[i][h] * input[i]) + b1[h])
        // --------------------------------------------------------------------
        for (int h = 0; h < HIDDEN_DIM; h++) {
            float sum = b1[h];                 // 初始化为偏置

            // 计算加权和: sum(w1[i][h] * input[i])
            for (int i = 0; i < INPUT_DIM; i++) {
                sum += input[i] * w1[i][h];    // 累加输入×权重
            }

            // 应用ReLU激活并保存结果
            hidden[h] = relu(sum);             // hidden数组保存用于反向传播
        }

        // --------------------------------------------------------------------
        // Layer 2: 隐藏层 -> 输出层
        // out = sigmoid(sum(w2[h][0] * hidden[h]) + b2[0]) * 100
        // --------------------------------------------------------------------
        float out = b2[0];                     // 初始化为偏置

        // 计算加权和
        for (int h = 0; h < HIDDEN_DIM; h++) {
            out += hidden[h] * w2[h][0];       // 累加隐藏层×权重
        }

        // 应用Sigmoid激活并缩放到0-100
        output = sigmoid(out) * 100.0f;        // output成员保存用于反向传播

        return output;                         // 返回预测值 (0-100)
    }

    // ========================================================================
    // 反向传播训练 (Backpropagation)
    // 使用SGD更新权重，最小化预测值与目标值的误差
    //
    // 算法流程:
    // 1. 前向传播计算预测值
    // 2. 计算输出层误差和梯度
    // 3. 反向传播误差到隐藏层
    // 4. 更新所有权重和偏置
    //
    // 损失函数: MSE = (prediction - target)^2 / 2
    //
    // 参数:
    //   input  - 输入特征数组 [INPUT_DIM]
    //   target - 目标值 (0-100)
    // ========================================================================
    void train(const float input[INPUT_DIM], float target) {
        // --------------------------------------------------------------------
        // Step 1: 前向传播
        // 计算预测值并更新hidden和output成员
        // --------------------------------------------------------------------
        forward(input);

        // --------------------------------------------------------------------
        // Step 2: 计算输出层误差和梯度
        // 使用归一化值 (0-1) 进行计算，数值更稳定
        // --------------------------------------------------------------------

        // 归一化预测值和目标值到 [0, 1]
        float output_normalized = output / 100.0f;     // 预测值归一化
        float target_normalized = target / 100.0f;     // 目标值归一化

        // 计算误差: error = prediction - target
        float output_error = output_normalized - target_normalized;

        // ====================================================================
        // ★ 关键修复: 使用 Binary Cross-Entropy (BCE) Loss 的导数
        // ====================================================================
        //
        // 【问题】MSE Loss 的导数会导致梯度消失:
        //   MSE: dL/dz = (y-t) * y * (1-y)
        //   当 y→0 时 (预测安全)，梯度 → 0，即使实际丢包也无法学习！
        //
        // 【解决】BCE Loss 的导数天然抵消 Sigmoid 导数:
        //   BCE: L = -[t*log(y) + (1-t)*log(1-y)]
        //   dL/dy = (y-t) / [y*(1-y)]
        //   dL/dz = dL/dy * dy/dz = (y-t) / [y*(1-y)] * y*(1-y) = (y-t)
        //
        // 【结果】梯度直接等于误差，错误越大修正力度越大！
        //   - 预测 y=0.01 (安全), 实际 t=1 (丢包) → delta = -0.99 (强修正)
        //   - 预测 y=0.99 (危险), 实际 t=0 (正常) → delta = +0.99 (强修正)
        // ====================================================================
        float output_delta = output_error;  // BCE Loss: 梯度 = 误差

        // --------------------------------------------------------------------
        // Step 3: 反向传播误差到隐藏层
        // 计算每个隐藏神经元的delta
        // --------------------------------------------------------------------
        float hidden_delta[HIDDEN_DIM];

        for (int h = 0; h < HIDDEN_DIM; h++) {
            // 误差反向传播: 输出层delta × 连接权重
            float error = output_delta * w2[h][0];

            // 乘以ReLU导数得到隐藏层delta
            hidden_delta[h] = error * relu_derivative(hidden[h]);
            // 如果hidden[h] > 0，则delta = error
            // 如果hidden[h] <= 0，则delta = 0 (ReLU的"死区")
        }

        // --------------------------------------------------------------------
        // Step 4: 更新第2层权重和偏置 (隐藏层 -> 输出层)
        // 更新公式: w = w - η * gradient
        // gradient = delta * input_to_this_layer
        // --------------------------------------------------------------------
        for (int h = 0; h < HIDDEN_DIM; h++) {
            // w2的梯度 = output_delta * hidden[h]
            w2[h][0] -= learning_rate * output_delta * hidden[h];
        }
        // b2的梯度 = output_delta
        b2[0] -= learning_rate * output_delta;

        // --------------------------------------------------------------------
        // Step 5: 更新第1层权重和偏置 (输入层 -> 隐藏层)
        // --------------------------------------------------------------------
        for (int i = 0; i < INPUT_DIM; i++) {
            for (int h = 0; h < HIDDEN_DIM; h++) {
                // w1的梯度 = hidden_delta[h] * input[i]
                w1[i][h] -= learning_rate * hidden_delta[h] * input[i];
            }
        }
        for (int h = 0; h < HIDDEN_DIM; h++) {
            // b1的梯度 = hidden_delta[h]
            b1[h] -= learning_rate * hidden_delta[h];
        }

        // 训练完成，权重已更新
    }

    // ========================================================================
    // 导出权重为内核可用的定点数格式
    // 将float权重量化为int16，供eBPF程序使用
    //
    // 量化公式: int16_weight = float_weight * SCALE_FACTOR
    // 反量化: float_weight = int16_weight / SCALE_FACTOR
    //
    // 参数: kernel_weights - 指向model_weights结构体的指针
    // ========================================================================
    void export_weights(struct model_weights *kernel_weights) const {
        // 导出第1层权重
        for (int i = 0; i < INPUT_DIM; i++) {
            for (int h = 0; h < HIDDEN_DIM; h++) {
                kernel_weights->w1[i][h] = float_to_short(w1[i][h]);
            }
        }

        // 导出第1层偏置和第2层权重
        for (int h = 0; h < HIDDEN_DIM; h++) {
            kernel_weights->b1[h] = float_to_short(b1[h]);

            for (int o = 0; o < OUTPUT_DIM; o++) {
                kernel_weights->w2[h][o] = float_to_short(w2[h][o]);
            }
        }

        // 导出第2层偏置
        for (int o = 0; o < OUTPUT_DIM; o++) {
            kernel_weights->b2[o] = float_to_short(b2[o]);
        }
    }

    // ========================================================================
    // 从内核格式导入权重
    // 将int16定点数转换回float格式
    // 用于调试或恢复模型状态
    //
    // 参数: kernel_weights - 指向model_weights结构体的常量指针
    // ========================================================================
    void import_weights(const struct model_weights *kernel_weights) {
        // 导入第1层权重
        for (int i = 0; i < INPUT_DIM; i++) {
            for (int h = 0; h < HIDDEN_DIM; h++) {
                // int16转float: 除以SCALE_FACTOR
                w1[i][h] = (float)kernel_weights->w1[i][h] / SCALE_FACTOR;
            }
        }

        // 导入第1层偏置和第2层权重
        for (int h = 0; h < HIDDEN_DIM; h++) {
            b1[h] = (float)kernel_weights->b1[h] / SCALE_FACTOR;

            for (int o = 0; o < OUTPUT_DIM; o++) {
                w2[h][o] = (float)kernel_weights->w2[h][o] / SCALE_FACTOR;
            }
        }

        // 导入第2层偏置
        for (int o = 0; o < OUTPUT_DIM; o++) {
            b2[o] = (float)kernel_weights->b2[o] / SCALE_FACTOR;
        }
    }

    // ========================================================================
    // 打印模型配置信息
    // 用于调试和用户界面显示
    // ========================================================================
    void print_info() const {
        std::cout << "=== TinyNN Model Info ===" << std::endl;
        std::cout << "Input dim: " << INPUT_DIM << std::endl;    // 输入维度
        std::cout << "Hidden dim: " << HIDDEN_DIM << std::endl;  // 隐藏层维度
        std::cout << "Output dim: " << OUTPUT_DIM << std::endl;  // 输出维度
        std::cout << "Learning rate: " << learning_rate << std::endl;  // 学习率
        std::cout << "Scale factor: " << SCALE_FACTOR << std::endl;    // 缩放因子

        // 计算总参数量
        // w1: 4×8=32, b1: 8, w2: 8×1=8, b2: 1
        int total_params = INPUT_DIM * HIDDEN_DIM + HIDDEN_DIM +
                           HIDDEN_DIM * OUTPUT_DIM + OUTPUT_DIM;
        std::cout << "Total parameters: " << total_params << std::endl;
    }
};

#endif  // 头文件保护宏 - 结束

// ============================================================================
// TinyNN 类设计总结:
//
// 网络结构:
// 输入[4] --W1[4×8]--> 隐藏[8] --W2[8×1]--> 输出[1]
//          +b1[8]              +b2[1]
//          ReLU                Sigmoid×100
//
// 参数统计:
// - W1: 4×8 = 32 个参数
// - b1: 8 个参数
// - W2: 8×1 = 8 个参数
// - b2: 1 个参数
// - 总计: 49 个参数
//
// 内存占用:
// - 用户态 (float): 49 × 4 = 196 字节
// - 内核态 (int16): 49 × 2 = 98 字节
//
// 关键设计决策:
// 1. 使用Xavier初始化避免梯度消失/爆炸
// 2. 隐藏层使用ReLU (计算简单，效果好)
// 3. 输出层使用Sigmoid (将输出限制在0-100)
// 4. 使用int16量化减少内核内存占用
// 5. 溢出保护确保量化不会产生错误值
//
// 训练特点:
// - 在线学习: 每收到一个样本立即更新权重
// - SGD优化: 简单高效，适合流式数据
// - 定期同步: 每50个样本更新内核权重
// ============================================================================

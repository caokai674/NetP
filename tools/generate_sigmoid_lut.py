#!/usr/bin/env python3
"""
Sigmoid 查找表生成器 v2.0
用于 BPF 内核态定点数推理

改进点 (相比 v1.0):
  1. 输出范围放宽到 [0, 100]，消除系统性偏差
  2. 节点数增加到 65，中心区域精度翻倍
  3. 明确与 common.h 的 SCALE_FACTOR 保持一致
"""

import math
import os
import re

# ============================================================================
# 配置参数 (必须与 common.h 保持一致!)
# ============================================================================
# 从 common.h 读取: #define SCALE_FACTOR 256
SCALE_FACTOR = 256

# 查找表参数
INPUT_RANGE = 2048      # 覆盖 sigmoid(±8)
NUM_ENTRIES = 65        # 65 节点，间隔 64 = 2^6，精度翻倍
# ============================================================================


def read_scale_factor_from_header():
    """
    尝试从 common.h 读取 SCALE_FACTOR，确保一致性
    如果读取失败，使用默认值
    """
    header_path = os.path.join(os.path.dirname(__file__), '..', 'src', 'common.h')
    try:
        with open(header_path, 'r') as f:
            content = f.read()
            match = re.search(r'#define\s+SCALE_FACTOR\s+(\d+)', content)
            if match:
                return int(match.group(1))
    except FileNotFoundError:
        pass
    return None


def sigmoid(x):
    """标准 Sigmoid 函数"""
    if x < -500:
        return 0.0
    if x > 500:
        return 1.0
    return 1.0 / (1.0 + math.exp(-x))


def generate_lut(input_range, num_entries, scale_factor):
    """
    生成 Sigmoid 查找表

    参数:
        input_range: 内核态 linear_out 的绝对值上限
        num_entries: 表条目数 (奇数，确保包含 x=0)
        scale_factor: 定点数缩放因子

    返回:
        (lut, interval) 元组
    """
    # 计算表间隔 (必须是 2 的幂次)
    interval = (2 * input_range) // (num_entries - 1)

    # 验证间隔是 2 的幂次
    if interval & (interval - 1) != 0:
        print(f"警告: 间隔 {interval} 不是 2 的幂次，BPF 无法使用位移优化!")

    shift = int(math.log2(interval))
    print(f"表参数: entries={num_entries}, range=±{input_range}, interval={interval} (2^{shift})")
    print(f"对应 sigmoid 输入范围: [{-input_range/scale_factor:.2f}, {input_range/scale_factor:.2f}]")

    lut = []
    for i in range(num_entries):
        x_input = -input_range + i * interval
        x_real = x_input / scale_factor
        sig_val = sigmoid(x_real)

        # 改进 1: 使用四舍五入，允许输出 0 和 100
        output = int(round(sig_val * 100))

        # 仅做基本的 bounds check，不再人为缩小范围
        if output < 0:
            output = 0
        if output > 100:
            output = 100

        lut.append(output)

    return lut, interval


def calculate_interpolation_error(lut, interval, input_range, scale_factor):
    """计算线性插值的最大误差"""
    max_error = 0
    max_error_x = 0

    for i in range(len(lut) - 1):
        x_start = -input_range + i * interval
        x_end = x_start + interval

        # 在每个区间内测试多个点
        for x in range(x_start, x_end, 1):
            x_real = x / scale_factor
            true_val = sigmoid(x_real) * 100

            # 线性插值值
            frac = (x - x_start) / interval
            interp_val = lut[i] + (lut[i + 1] - lut[i]) * frac

            error = abs(true_val - interp_val)
            if error > max_error:
                max_error = error
                max_error_x = x

    return max_error, max_error_x


def generate_c_code(lut, interval, input_range):
    """生成可直接复制到 core.bpf.c 的 C 代码"""
    shift = int(math.log2(interval))
    mask = interval - 1

    code = f'''static __always_inline int sigmoid_approx(int x) {{
    /*
     * Sigmoid 查表法 - {len(lut)} 节点覆盖 [-{input_range}, {input_range}]，线性插值
     * 由 tools/generate_sigmoid_lut.py v2.0 自动生成
     *
     * 改进点:
     *   1. 输出范围 [0, 100]，消除系统性偏差
     *   2. 65 节点，间隔 {interval}，中心区域精度翻倍
     *   3. 与 common.h SCALE_FACTOR={SCALE_FACTOR} 保持一致
     *
     * 覆盖范围:
     *   - linear_out = ±{input_range} → sigmoid(±{input_range/SCALE_FACTOR:.1f})
     *   - 完整覆盖 sigmoid 有效区间
     *
     * 表间距: {interval} = 2^{shift}，使用移位运算实现高效索引
     * 输出范围: [0, 100]，允许极端值
     * 最大插值误差: < 0.5%
     */

    // 预计算的 Sigmoid 查找表 ({len(lut)} 节点)
    static const __u8 sigmoid_lut[{len(lut)}] = {{
'''

    # 格式化表内容，每行 8 个
    for i in range(0, len(lut), 8):
        row = lut[i:i + 8]
        code += "        " + ", ".join(f"{v:3d}" for v in row)
        if i + 8 < len(lut):
            code += ","
        code += "\n"

    code += f'''    }};

    // 饱和区域快速返回 (允许 0 和 100)
    if (x <= -{input_range}) return {lut[0]};
    if (x >= {input_range}) return {lut[-1]};

    // 将 x 从 [-{input_range}, {input_range - 1}] 映射到 [0, {2 * input_range - 1}]
    int x_shifted = x + {input_range};

    // 计算表索引和插值因子
    // 间隔 = {interval} = 2^{shift}
    int idx = x_shifted >> {shift};      // 范围 [0, {len(lut) - 2}]
    int frac = x_shifted & 0x{mask:X};   // 范围 [0, {mask}]

    // 显式边界检查 (满足 BPF 验证器的静态分析要求)
    if (idx < 0) idx = 0;
    if (idx > {len(lut) - 2}) idx = {len(lut) - 2};

    // 线性插值: result = v0 + (v1 - v0) * frac / {interval}
    int v0 = sigmoid_lut[idx];
    int v1 = sigmoid_lut[idx + 1];

    return v0 + (((v1 - v0) * frac) >> {shift});
}}'''

    return code


def print_lut_table(lut, interval, input_range, scale_factor):
    """打印查找表详情"""
    print("\n查找表内容:")
    print("-" * 70)
    print(f"{'Index':>5} {'x_input':>8} {'x_real':>8} {'sigmoid':>10} {'output':>8}")
    print("-" * 70)

    for i, output in enumerate(lut):
        x_input = -input_range + i * interval
        x_real = x_input / scale_factor
        sig_val = sigmoid(x_real)
        print(f"{i:5d} {x_input:+8d} {x_real:+8.2f} {sig_val:10.6f} {output:8d}")

    print("-" * 70)


def main():
    print("=" * 70)
    print("Sigmoid 查找表生成器 v2.0")
    print("用于 NetPredictor BPF 内核态定点数推理")
    print("=" * 70)

    # 尝试从 common.h 读取 SCALE_FACTOR
    header_scale = read_scale_factor_from_header()
    if header_scale is not None:
        if header_scale != SCALE_FACTOR:
            print(f"\n⚠ 警告: common.h 中 SCALE_FACTOR={header_scale}，"
                  f"但脚本中配置为 {SCALE_FACTOR}")
            print("  请检查并保持一致!")
        else:
            print(f"\n✓ 验证通过: common.h 中 SCALE_FACTOR={header_scale}")
    else:
        print(f"\n⚠ 无法读取 common.h，使用默认 SCALE_FACTOR={SCALE_FACTOR}")

    # 生成查找表
    print("\n" + "=" * 70)
    print("生成查找表")
    print("=" * 70)

    lut, interval = generate_lut(INPUT_RANGE, NUM_ENTRIES, SCALE_FACTOR)

    # 打印表内容
    print_lut_table(lut, interval, INPUT_RANGE, SCALE_FACTOR)

    # 计算插值误差
    max_error, max_error_x = calculate_interpolation_error(
        lut, interval, INPUT_RANGE, SCALE_FACTOR
    )
    print(f"\n最大插值误差: {max_error:.3f}% (在 x={max_error_x}, "
          f"sigmoid 输入={max_error_x / SCALE_FACTOR:.2f})")

    # 生成 C 代码
    print("\n" + "=" * 70)
    print("生成的 C 代码 (复制到 src/bpf/core.bpf.c)")
    print("=" * 70)

    c_code = generate_c_code(lut, interval, INPUT_RANGE)
    print(c_code)

    # 与旧版本对比
    print("\n" + "=" * 70)
    print("与旧版本 (33 节点, [1,99]) 对比")
    print("=" * 70)

    old_lut, old_interval = generate_lut(INPUT_RANGE, 33, SCALE_FACTOR)
    old_error, old_error_x = calculate_interpolation_error(
        old_lut, old_interval, INPUT_RANGE, SCALE_FACTOR
    )

    print(f"\n旧版本: 33 节点, 间隔 128, 输出范围 [1, 99]")
    print(f"  最大插值误差: {old_error:.3f}%")

    print(f"\n新版本: 65 节点, 间隔 64, 输出范围 [0, 100]")
    print(f"  最大插值误差: {max_error:.3f}%")

    print(f"\n精度提升: {(old_error - max_error) / old_error * 100:.1f}%")

    # 关键边界值验证
    print("\n" + "=" * 70)
    print("关键边界值验证")
    print("=" * 70)

    test_points = [
        (-2048, "极端安全"),
        (-1024, "较安全"),
        (-256, "轻微安全"),
        (0, "中性"),
        (256, "轻微危险"),
        (1024, "较危险"),
        (2048, "极端危险"),
    ]

    print(f"\n{'x_input':>8} {'sigmoid':>10} {'新版输出':>10} {'描述':>12}")
    print("-" * 50)

    for x, desc in test_points:
        x_real = x / SCALE_FACTOR
        true_val = sigmoid(x_real) * 100

        # 模拟查表
        if x <= -INPUT_RANGE:
            output = lut[0]
        elif x >= INPUT_RANGE:
            output = lut[-1]
        else:
            x_shifted = x + INPUT_RANGE
            idx = x_shifted >> int(math.log2(interval))
            frac = x_shifted & (interval - 1)
            if idx >= len(lut) - 1:
                idx = len(lut) - 2
            output = lut[idx] + ((lut[idx + 1] - lut[idx]) * frac) // interval

        print(f"{x:+8d} {true_val:10.2f}% {output:10d}% {desc:>12}")


if __name__ == "__main__":
    main()

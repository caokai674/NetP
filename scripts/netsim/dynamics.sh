#!/bin/bash
# =============================================================================
# 网络模拟器 - 动态演化模块
#
# 核心改进：
#   1. 阶段间平滑渐变（指数插值）
#   2. 参数范围随机化（±20%）
#   3. 背景噪声（Ornstein-Uhlenbeck 过程）
#
# 科学原理：
#   真实网络拥塞不是离散跳变，而是连续演化的随机过程。
#   - 渐变：路由器队列逐渐填充/释放
#   - 随机：流量到达是泊松过程，天然具有随机性
#   - 自相关：网络状态有惯性，不会剧烈跳变
# =============================================================================

source "$(dirname "${BASH_SOURCE[0]}")/config.sh"

# =============================================================================
# 状态变量（全局）
# =============================================================================
declare -g DYN_CURRENT_DELAY=0
declare -g DYN_CURRENT_JITTER=5
declare -g DYN_CURRENT_LOSS=0
declare -g DYN_CURRENT_REORDER=0

# 目标值（阶段目标）
declare -g DYN_TARGET_DELAY=0
declare -g DYN_TARGET_JITTER=5
declare -g DYN_TARGET_LOSS=0
declare -g DYN_TARGET_REORDER=0

# Ornstein-Uhlenbeck 状态
declare -g OU_DELAY=0
declare -g OU_JITTER=0
declare -g OU_LOSS=0

# 随机化参数
declare -g RANDOMIZE_FACTOR=20  # ±20%
declare -g SMOOTH_ALPHA=15      # 渐变速率 (每100ms更新15%)
declare -g OU_THETA=10          # OU回归速率 (%)
declare -g OU_SIGMA=5           # OU噪声强度

# =============================================================================
# 随机数工具函数
# =============================================================================

# 生成 [min, max] 范围内的随机整数
rand_range() {
    local min=$1
    local max=$2
    echo $(( RANDOM % (max - min + 1) + min ))
}

# 生成 [-amplitude, +amplitude] 范围的随机偏移
rand_offset() {
    local amplitude=$1
    echo $(( RANDOM % (amplitude * 2 + 1) - amplitude ))
}

# 生成带符号的随机偏移百分比
rand_percent_offset() {
    local base=$1
    local percent=$2
    local offset=$(( base * percent / 100 ))
    [ $offset -lt 1 ] && offset=1
    echo $(rand_offset $offset)
}

# =============================================================================
# Ornstein-Uhlenbeck 过程
#
# 公式: dX = theta * (mu - X) * dt + sigma * dW
# 离散近似: X_new = X_old + theta * (0 - X_old) * dt + sigma * sqrt(dt) * Z
#
# 特点：
#   - 均值回归：会自动回到 0 附近
#   - 有自相关：连续的值之间有关联
#   - 有界：不会无限漂移
# =============================================================================
update_ou_process() {
    local dt=10  # 假设 100ms 更新间隔，归一化到 10

    # 使用 OU_SIGMA 控制噪声强度（按比例分配到各维度）
    local sigma_delay=$((OU_SIGMA * 3 / 5))    # 延迟噪声幅度
    local sigma_jitter=$((OU_SIGMA * 2 / 5))   # 抖动噪声幅度
    local sigma_loss=$((OU_SIGMA / 5))         # 丢包噪声幅度
    [ $sigma_delay -lt 1 ] && sigma_delay=1
    [ $sigma_jitter -lt 1 ] && sigma_jitter=1
    [ $sigma_loss -lt 1 ] && sigma_loss=1

    # 延迟噪声 (±10ms 范围)
    local noise_delay=$(rand_offset $sigma_delay)
    OU_DELAY=$(( OU_DELAY + OU_THETA * (0 - OU_DELAY) / 100 + noise_delay ))
    [ $OU_DELAY -gt 10 ] && OU_DELAY=10
    [ $OU_DELAY -lt -10 ] && OU_DELAY=-10

    # 抖动噪声 (±5ms 范围)
    local noise_jitter=$(rand_offset $sigma_jitter)
    OU_JITTER=$(( OU_JITTER + OU_THETA * (0 - OU_JITTER) / 100 + noise_jitter ))
    [ $OU_JITTER -gt 5 ] && OU_JITTER=5
    [ $OU_JITTER -lt -5 ] && OU_JITTER=-5

    # 丢包噪声 (±3% 范围)
    local noise_loss=$(rand_offset $sigma_loss)
    OU_LOSS=$(( OU_LOSS + OU_THETA * (0 - OU_LOSS) / 100 + noise_loss ))
    [ $OU_LOSS -gt 3 ] && OU_LOSS=3
    [ $OU_LOSS -lt -3 ] && OU_LOSS=-3
}

# =============================================================================
# 指数平滑渐变
#
# 公式: current = current + alpha * (target - current)
#
# 特点：
#   - 快速响应大变化
#   - 平滑过渡小变化
#   - 永远不会完全到达目标（渐进）
# =============================================================================
smooth_transition() {
    local current=$1
    local target=$2
    local alpha=${3:-$SMOOTH_ALPHA}

    # 计算差值
    local diff=$((target - current))

    # 应用平滑
    local delta=$((diff * alpha / 100))

    # 确保至少移动 1（如果差值足够大）
    if [ $diff -gt 0 ] && [ $delta -lt 1 ]; then
        delta=1
    elif [ $diff -lt 0 ] && [ $delta -gt -1 ]; then
        delta=-1
    fi

    echo $((current + delta))
}

# =============================================================================
# 设置新的目标值（阶段切换时调用）
# 添加随机化偏移
# =============================================================================
set_target_values() {
    local base_delay=$1
    local base_jitter=$2
    local base_loss=$3
    local base_reorder=$4

    # 应用随机化偏移
    local delay_offset=$(rand_percent_offset $base_delay $RANDOMIZE_FACTOR)
    local jitter_offset=$(rand_percent_offset $base_jitter $RANDOMIZE_FACTOR)
    local loss_offset=$(rand_percent_offset $base_loss $RANDOMIZE_FACTOR)
    local reorder_offset=$(rand_percent_offset $base_reorder $RANDOMIZE_FACTOR)

    DYN_TARGET_DELAY=$((base_delay + delay_offset))
    DYN_TARGET_JITTER=$((base_jitter + jitter_offset))
    DYN_TARGET_LOSS=$((base_loss + loss_offset))
    DYN_TARGET_REORDER=$((base_reorder + reorder_offset))

    # 确保不为负
    [ $DYN_TARGET_DELAY -lt 0 ] && DYN_TARGET_DELAY=0
    [ $DYN_TARGET_JITTER -lt 1 ] && DYN_TARGET_JITTER=1
    [ $DYN_TARGET_LOSS -lt 0 ] && DYN_TARGET_LOSS=0
    [ $DYN_TARGET_REORDER -lt 0 ] && DYN_TARGET_REORDER=0
}

# =============================================================================
# 更新当前值（每 tick 调用）
# 组合：平滑渐变 + OU 噪声
# =============================================================================
update_current_values() {
    # 1. 更新 OU 噪声
    update_ou_process

    # 2. 平滑渐变到目标
    DYN_CURRENT_DELAY=$(smooth_transition $DYN_CURRENT_DELAY $DYN_TARGET_DELAY)
    DYN_CURRENT_JITTER=$(smooth_transition $DYN_CURRENT_JITTER $DYN_TARGET_JITTER)
    DYN_CURRENT_LOSS=$(smooth_transition $DYN_CURRENT_LOSS $DYN_TARGET_LOSS)
    DYN_CURRENT_REORDER=$(smooth_transition $DYN_CURRENT_REORDER $DYN_TARGET_REORDER)

    # 3. 叠加 OU 噪声
    DYN_CURRENT_DELAY=$((DYN_CURRENT_DELAY + OU_DELAY))
    DYN_CURRENT_JITTER=$((DYN_CURRENT_JITTER + OU_JITTER))
    DYN_CURRENT_LOSS=$((DYN_CURRENT_LOSS + OU_LOSS))

    # 4. 确保不为负
    [ $DYN_CURRENT_DELAY -lt 0 ] && DYN_CURRENT_DELAY=0
    [ $DYN_CURRENT_JITTER -lt 1 ] && DYN_CURRENT_JITTER=1
    [ $DYN_CURRENT_LOSS -lt 0 ] && DYN_CURRENT_LOSS=0
    [ $DYN_CURRENT_REORDER -lt 0 ] && DYN_CURRENT_REORDER=0
}

# =============================================================================
# 获取当前参数（供 tc 使用）
# =============================================================================
get_current_delay()   { echo $DYN_CURRENT_DELAY; }
get_current_jitter()  { echo $DYN_CURRENT_JITTER; }
get_current_loss()    { echo $DYN_CURRENT_LOSS; }
get_current_reorder() { echo $DYN_CURRENT_REORDER; }

# =============================================================================
# 初始化动态系统
# =============================================================================
init_dynamics() {
    DYN_CURRENT_DELAY=0
    DYN_CURRENT_JITTER=5
    DYN_CURRENT_LOSS=0
    DYN_CURRENT_REORDER=0

    DYN_TARGET_DELAY=0
    DYN_TARGET_JITTER=5
    DYN_TARGET_LOSS=0
    DYN_TARGET_REORDER=0

    OU_DELAY=0
    OU_JITTER=0
    OU_LOSS=0
}

# =============================================================================
# 应用当前网络配置
# 这是对 scenarios.sh 中 apply_network_config 的替代
# =============================================================================
apply_dynamic_config() {
    local iface="$1"
    local base_delay="$2"

    local total_delay=$((base_delay + DYN_CURRENT_DELAY))
    local jitter=$DYN_CURRENT_JITTER
    local loss_level=$DYN_CURRENT_LOSS
    local reorder=$DYN_CURRENT_REORDER

    # 删除旧配置
    tc qdisc del dev "$iface" root 2>/dev/null || true

    # 构建 tc netem 命令
    local cmd="tc qdisc add dev $iface root netem"

    # 延迟和抖动
    cmd+=" delay ${total_delay}ms ${jitter}ms distribution normal"

    # 丢包（简化版，直接用百分比）
    if [ "$loss_level" -gt 0 ]; then
        # 将 loss_level (0-100) 映射到合理的丢包率
        # 修复：使用先乘后除避免整数除法精度丢失
        # level 0-20 -> 0-3%, level 20-50 -> 3-8%, level 50-80 -> 8-15%, level 80-100 -> 15-25%
        local actual_loss=0
        if [ "$loss_level" -le 20 ]; then
            # 0-20 -> 0-3%: 先乘 3 再除 20
            actual_loss=$(( loss_level * 3 / 20 ))
        elif [ "$loss_level" -le 50 ]; then
            # 20-50 -> 3-8%: 范围 30，增量 5%
            # 修复：(loss_level - 20) * 50 / 300 = (loss_level - 20) / 6
            actual_loss=$(( 3 + (loss_level - 20) * 50 / 300 ))
        elif [ "$loss_level" -le 80 ]; then
            # 50-80 -> 8-15%: 范围 30，增量 7%
            actual_loss=$(( 8 + (loss_level - 50) * 70 / 300 ))
        else
            # 80-100 -> 15-25%: 范围 20，增量 10%
            actual_loss=$(( 15 + (loss_level - 80) * 100 / 200 ))
        fi
        [ $actual_loss -gt 0 ] && cmd+=" loss ${actual_loss}%"
    fi

    # 乱序
    if [ "$reorder" -gt 0 ]; then
        cmd+=" reorder ${reorder}% 50%"
    fi

    # 执行
    eval "$cmd" 2>/dev/null || true
}

# =============================================================================
# 打印当前状态（调试用）
# =============================================================================
print_dynamics_state() {
    echo "Target:  D=${DYN_TARGET_DELAY}ms J=${DYN_TARGET_JITTER}ms L=${DYN_TARGET_LOSS}% R=${DYN_TARGET_REORDER}%"
    echo "Current: D=${DYN_CURRENT_DELAY}ms J=${DYN_CURRENT_JITTER}ms L=${DYN_CURRENT_LOSS}% R=${DYN_CURRENT_REORDER}%"
    echo "OU:      D=${OU_DELAY} J=${OU_JITTER} L=${OU_LOSS}"
}

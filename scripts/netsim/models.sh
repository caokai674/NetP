#!/bin/bash
# =============================================================================
# 网络模拟器 - 丢包模型
#
# 核心原理：真实网络丢包不是随机的，而是突发性的 (Bursty)
#
# Gilbert-Elliot 模型参数说明：
#   p  = 从"好"状态进入"坏"状态的概率
#   r  = 从"坏"状态恢复到"好"状态的概率
#   1-h = 在"坏"状态下的丢包概率 (通常 100%)
#   1-k = 在"好"状态下的丢包概率 (通常 0%)
#
# 关键洞察：
#   - 平均丢包率 ≈ p / (p + r)
#   - 平均突发长度 ≈ 1 / r
#   - r 越小，突发越长（连续丢包越多）
# =============================================================================

source "$(dirname "${BASH_SOURCE[0]}")/config.sh"

# =============================================================================
# 丢包模型定义
# 格式: "name:p:r:1-h:1-k:description"
# =============================================================================

# 轻度拥塞：偶发单包丢失
LOSS_MODEL_LIGHT="light:1:95:100:0:轻度-偶发单包"

# 中度拥塞：短突发 (2-3包)
LOSS_MODEL_MEDIUM="medium:3:50:100:0:中度-短突发"

# 重度拥塞：长突发 (5-10包)
LOSS_MODEL_HEAVY="heavy:8:15:100:0:重度-长突发"

# 极端拥塞：超长突发 (10-20包)
LOSS_MODEL_EXTREME="extreme:15:8:100:0:极端-超长突发"

# WiFi 干扰：随机突发
LOSS_MODEL_WIFI="wifi:5:30:100:0:WiFi干扰"

# 4G/LTE 切换：周期性突发
LOSS_MODEL_LTE="lte:10:20:100:0:LTE切换"

# =============================================================================
# 应用丢包模型
# 参数: interface model_string
# =============================================================================
apply_loss_model() {
    local iface="$1"
    local model="$2"

    # 解析模型参数
    IFS=':' read -r name p r h k desc <<< "$model"

    # 转换为 tc netem 格式
    # gemodel p r 1-h 1-k
    echo "loss gemodel ${p}% ${r}% ${h}% ${k}%"
}

# =============================================================================
# 根据拥塞级别获取丢包模型
# 参数: level (0-100)
# 返回: 丢包模型字符串
# =============================================================================
get_loss_model_by_level() {
    local level=$1

    if [ $level -le 0 ]; then
        echo ""  # 无丢包
    elif [ $level -le 20 ]; then
        echo "$LOSS_MODEL_LIGHT"
    elif [ $level -le 50 ]; then
        echo "$LOSS_MODEL_MEDIUM"
    elif [ $level -le 80 ]; then
        echo "$LOSS_MODEL_HEAVY"
    else
        echo "$LOSS_MODEL_EXTREME"
    fi
}

# =============================================================================
# 计算 Gilbert-Elliot 模型的理论指标
# =============================================================================
calc_ge_metrics() {
    local p=$1
    local r=$2

    # 平均丢包率 = p / (p + r)
    local loss_rate=$((p * 100 / (p + r)))

    # 平均突发长度 = 1 / r (近似)
    local burst_len=$((100 / r))
    [ $burst_len -lt 1 ] && burst_len=1

    echo "$loss_rate:$burst_len"
}

# =============================================================================
# 生成平滑过渡的丢包参数
# 用于阶段间渐变，避免突变
# 参数: from_level to_level steps current_step
# =============================================================================
interpolate_loss_level() {
    local from=$1
    local to=$2
    local steps=$3
    local current=$4

    if [ $steps -le 0 ]; then
        echo $to
        return
    fi

    local diff=$((to - from))
    local increment=$((diff * current / steps))
    echo $((from + increment))
}

# =============================================================================
# 将丢包级别 (0-100) 映射为实际丢包率 (%)
# 与 GE 模型稳态丢包率对齐:
#   LIGHT   (1:95)  -> 1.04%    对应 level 0-20
#   MEDIUM  (3:50)  -> 5.66%    对应 level 20-50
#   HEAVY   (8:15)  -> 34.78%   对应 level 50-80
#   EXTREME (15:8)  -> 65.22%   对应 level 80-100
# =============================================================================
loss_level_to_percent() {
    local level=$1
    if [ "$level" -le 0 ]; then
        echo 0
    elif [ "$level" -le 20 ]; then
        echo $(( level / 20 ))
    elif [ "$level" -le 50 ]; then
        echo $(( 1 + (level - 20) * 5 / 30 ))
    elif [ "$level" -le 80 ]; then
        echo $(( 6 + (level - 50) * 29 / 30 ))
    else
        echo $(( 35 + (level - 80) * 30 / 20 ))
    fi
}

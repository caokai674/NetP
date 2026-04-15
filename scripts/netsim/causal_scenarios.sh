#!/bin/bash
# =============================================================================
# 网络模拟器 - 因果场景定义
# =============================================================================
#
# 与 scenarios.sh 的区别：
#   scenarios.sh：效果模拟 - 直接指定 RTT 和丢包率
#   本文件：    因果模拟 - 控制带宽和负载，让拥塞自然产生
#
# 因果场景的核心参数：
#   - 瓶颈带宽 (bottleneck_kbit)：服务率 μ
#   - 队列深度 (queue_limit)：缓冲区大小
#   - 负载序列 (load_sequence)：到达率 λ 随时间的变化
#
# 因果链：
#   负载 > 带宽 → 队列堆积 → RTT 上升 → 队列满 → 丢包
# =============================================================================

source "$(dirname "${BASH_SOURCE[0]}")/config.sh"
source "$(dirname "${BASH_SOURCE[0]}")/queue.sh"

# =============================================================================
# 场景格式说明
#
# 每个阶段: "load_percent:duration_sec:description"
# =============================================================================

declare -a CAUSAL_PROGRESSIVE=(
    "70:3:中载启动"
    "95:4:重载-开始积压"
    "110:4:临界-接近饱和"
    "140:6:过载-队列堆积"
    "200:8:严重过载-丢包中"
    "250:5:极端过载-大量丢包"
    "120:4:开始恢复"
    "90:4:恢复中"
)

declare -a CAUSAL_BURST=(
    "85:4:基础负载"
    "300:4:突发冲击!"
    "220:5:持续过载"
    "100:2:短暂缓解"
    "350:4:二次突发!"
    "130:4:恢复中"
    "90:3:基础负载"
)

declare -a CAUSAL_OSCILLATION=(
    "80:3:谷底"
    "120:3:上升"
    "160:4:峰值-过载"
    "110:3:下降"
    "80:2:谷底"
    "130:3:上升"
    "200:5:峰值-严重过载"
    "120:3:下降"
    "90:3:谷底"
)

declare -a CAUSAL_BANDWIDTH_DROP=(
    "90:4:正常运行"
    "140:4:带宽下降-临界"
    "200:6:带宽下降-过载"
    "250:5:带宽下降-严重"
    "150:4:部分恢复"
    "100:4:完全恢复"
)

declare -a CAUSAL_INCAST=(
    "80:2:基础负载"
    "400:2:Incast突发!"
    "100:2:恢复"
    "90:2:基础负载"
    "350:2:Incast突发!"
    "120:2:恢复"
    "85:2:基础负载"
    "500:3:严重Incast!"
    "150:2:恢复中"
    "100:2:恢复"
)

# 演示场景：强调预测窗口
# 总时长 70 秒

declare -a CAUSAL_DEMO_PREDICTIVE=(
    "60:10:轻载-建立基线"
    "85:10:重载-接近瓶颈"
    "105:15:预警窗口-轻度过载"
    "125:15:风险升高-开始补偿"
    "160:10:严重过载-触发动作"
    "95:10:恢复-验证回落"
)

# 演示场景：强调 QoS 优先级
# 总时长 60 秒

declare -a CAUSAL_DEMO_QOS=(
    "70:10:背景流量稳定"
    "110:10:轻度拥塞-开始分层"
    "145:10:高优先级受益"
    "180:10:强拥塞-观察高低队列差异"
    "140:10:中度恢复-继续保优先级"
    "90:10:恢复-队列排空"
)

# 演示场景：强调 clone / block / fuse
# 总时长 45 秒

declare -a CAUSAL_DEMO_DEFENSE=(
    "80:8:基线-准备压力"
    "130:7:过载-进入高风险"
    "190:8:强过载-触发克隆"
    "240:8:极端过载-防线介入"
    "260:7:持续打压-观察拦截"
    "120:7:恢复-验证退出"
)

get_causal_scenario() {
    local scenario="$1"

    case "$scenario" in
        progressive)
            echo "bottleneck:$QUEUE_INTERNATIONAL"
            echo "phases:CAUSAL_PROGRESSIVE"
            echo "desc:渐进式拥塞-低带宽"
            ;;
        burst)
            echo "bottleneck:$QUEUE_HOME_UPLOAD"
            echo "phases:CAUSAL_BURST"
            echo "desc:突发冲击-家庭网络"
            ;;
        oscillation)
            echo "bottleneck:$QUEUE_HOME_UPLOAD"
            echo "phases:CAUSAL_OSCILLATION"
            echo "desc:周期性波动-家庭网络"
            ;;
        bandwidth_drop)
            echo "bottleneck:$QUEUE_EXTREME"
            echo "phases:CAUSAL_BANDWIDTH_DROP"
            echo "desc:带宽下降-极端场景"
            ;;
        incast)
            echo "bottleneck:$QUEUE_4G"
            echo "phases:CAUSAL_INCAST"
            echo "desc:微突发-移动网络"
            ;;
        demo_predictive)
            echo "bottleneck:$QUEUE_INTERNATIONAL"
            echo "phases:CAUSAL_DEMO_PREDICTIVE"
            echo "desc:演示-预测窗口"
            ;;
        demo_qos)
            echo "bottleneck:$QUEUE_HOME_UPLOAD"
            echo "phases:CAUSAL_DEMO_QOS"
            echo "desc:演示-QoS 提权"
            ;;
        demo_defense)
            echo "bottleneck:$QUEUE_EXTREME"
            echo "phases:CAUSAL_DEMO_DEFENSE"
            echo "desc:演示-三层防线"
            ;;
        *)
            echo "bottleneck:$QUEUE_HOME_UPLOAD"
            echo "phases:CAUSAL_PROGRESSIVE"
            echo "desc:默认-渐进式拥塞"
            ;;
    esac
}

get_causal_default_duration() {
    local scenario="$1"

    case "$scenario" in
        demo_predictive) echo 70 ;;
        demo_qos)        echo 60 ;;
        demo_defense)    echo 45 ;;
        *)               echo 0 ;;
    esac
}

parse_causal_phase() {
    local config="$1"
    IFS=':' read -r PHASE_LOAD PHASE_DURATION PHASE_DESC <<< "$config"
}

calc_send_rate() {
    local bottleneck_kbit="$1"
    local load_percent="$2"
    echo $((bottleneck_kbit * load_percent / 100))
}

get_causal_science() {
    local scenario="$1"

    case "$scenario" in
        progressive)
            echo "排队论: M/M/1/K 模型，负载逐渐超过容量"
            echo "预测窗口: 队列堆积期(load=90-100%)是预警黄金期"
            ;;
        burst)
            echo "突发模型: 瞬时到达率远超服务率"
            echo "挑战: 队列快速溢出，预警时间极短"
            ;;
        oscillation)
            echo "周期负载: 负载在阈值附近波动"
            echo "特征: 队列周期性堆积/排空，RTT呈锯齿形"
            ;;
        bandwidth_drop)
            echo "带宽变化: 服务率μ突降，等效负载激增"
            echo "场景: 路由切换、链路降级、移动切换"
            ;;
        incast)
            echo "Incast问题: 多对一通信的瞬时冲击"
            echo "特征: 极短突发(毫秒级)但峰值极高"
            ;;
        demo_predictive)
            echo "演示重点: 在丢包前观察高风险/QoS 提前出现"
            echo "适用: 答辩、录像、A/B 稳定复现"
            ;;
        demo_qos)
            echo "演示重点: 拥塞中观察高低优先级队列差异"
            echo "适用: DSCP 提权与队列分层展示"
            ;;
        demo_defense)
            echo "演示重点: clone 触发与三层防线拦截"
            echo "适用: 极端场景下的安全约束展示"
            ;;
    esac
}

list_causal_scenarios() {
    echo "可用的因果场景:"
    echo "  progressive    - 渐进式拥塞（有明显预警窗口）"
    echo "  burst          - 突发冲击（快速响应测试）"
    echo "  oscillation    - 周期性波动（锯齿形RTT）"
    echo "  bandwidth_drop - 带宽下降（路由/链路变化）"
    echo "  incast         - 微突发（数据中心场景）"
    echo "  markov         - 马尔可夫随机场景（状态机驱动的因果模拟）"
    echo "  demo_predictive- 演示：预测窗口"
    echo "  demo_qos       - 演示：QoS 提权"
    echo "  demo_defense   - 演示：三层防线"
}

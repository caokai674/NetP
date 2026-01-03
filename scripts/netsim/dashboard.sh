#!/bin/bash
# =============================================================================
# 网络模拟器 - 面板渲染
# =============================================================================

source "$(dirname "${BASH_SOURCE[0]}")/config.sh"

# RTT 初始值常量（与 probe.sh 保持同步）
RTT_INITIAL_US=999999000

# =============================================================================
# 格式化 RTT 显示（微秒 → 智能单位）
# 输入：微秒值
# 输出：格式化字符串（如 "0.5 ms" 或 "150 μs"）
# =============================================================================
format_rtt() {
    local rtt_us=$1

    if [ $rtt_us -ge 1000 ]; then
        # >= 1ms: 显示毫秒（保留一位小数）
        local ms=$((rtt_us / 1000))
        local decimal=$(( (rtt_us % 1000) / 100 ))
        if [ $decimal -eq 0 ]; then
            echo "${ms} ms"
        else
            echo "${ms}.${decimal} ms"
        fi
    else
        # < 1ms: 显示微秒
        echo "${rtt_us} μs"
    fi
}

# =============================================================================
# 格式化 RTT 用于表格显示（固定宽度）
# =============================================================================
format_rtt_table() {
    local rtt_us=$1
    local width=${2:-10}

    local formatted=$(format_rtt $rtt_us)
    printf "%${width}s" "$formatted"
}

# =============================================================================
# 绘制水平条形图
# =============================================================================
draw_bar() {
    local value=$1
    local max=$2
    local width=${3:-20}
    local color=${4:-$GREEN}

    local filled=0
    if [ "$max" -gt 0 ]; then
        filled=$((value * width / max))
    fi
    [ $filled -gt $width ] && filled=$width
    [ $filled -lt 0 ] && filled=0

    local bar=""
    for ((i=0; i<filled; i++)); do
        bar+="█"
    done
    for ((i=filled; i<width; i++)); do
        bar+="░"
    done

    echo -e "${color}${bar}${NC}"
}

# =============================================================================
# 绘制阶段进度条
# =============================================================================
draw_phase_progress() {
    local current=$1
    local total=$2
    local loss_level=$3

    local bar=""
    for ((i=1; i<=total; i++)); do
        if [ $i -lt $current ]; then
            bar+="${DIM}──${NC}"
        elif [ $i -eq $current ]; then
            if [ "$loss_level" -eq 0 ]; then
                bar+="${GREEN}▓▓${NC}"
            elif [ "$loss_level" -lt 30 ]; then
                bar+="${YELLOW}▓▓${NC}"
            elif [ "$loss_level" -lt 60 ]; then
                bar+="${RED}▓▓${NC}"
            else
                bar+="${RED}${BOLD}▓▓${NC}"
            fi
        else
            bar+="░░"
        fi
    done
    echo -e "$bar"
}

# =============================================================================
# 渲染主面板
# =============================================================================
render_dashboard() {
    local scenario="$1"
    local scenario_desc="$2"
    local current_phase="$3"
    local total_phases="$4"
    local phase_desc="$5"
    local elapsed="$6"
    local remaining="$7"
    local iface="$8"
    local base_delay="$9"

    # 网络配置
    local total_delay="${10}"
    local jitter="${11}"
    local loss_level="${12}"
    local reorder="${13}"

    # 探测统计（注意：RTT 值现在是微秒）
    local probe_total="${14}"
    local probe_lost="${15}"
    local loss_rate="${16}"
    local avg_rtt_us="${17}"
    local min_rtt_us="${18}"
    local max_rtt_us="${19}"
    local jitter_us="${20}"
    local last_rtt="${21}"
    local last_status="${22}"

    # 清屏并定位
    tput cup 0 0

    # 标题
    echo -e "${CYAN}╔══════════════════════════════════════════════════════════════════════╗${NC}"
    echo -e "${CYAN}║${NC}  ${BOLD}网络状况模拟器 v2.0${NC} - 高保真拥塞模拟                               ${CYAN}║${NC}"
    echo -e "${CYAN}╠══════════════════════════════════════════════════════════════════════╣${NC}"
    printf "${CYAN}║${NC}  接口: ${GREEN}%-8s${NC}  基准延迟: ${GREEN}%3dms${NC}  剩余: ${YELLOW}%3ds${NC}                       ${CYAN}║${NC}\n" "$iface" "$base_delay" "$remaining"
    echo -e "${CYAN}╚══════════════════════════════════════════════════════════════════════╝${NC}"
    echo ""

    # 当前场景
    echo -e "${BOLD}场景:${NC} ${MAGENTA}$scenario_desc${NC}"
    echo ""

    # 阶段进度
    echo -e "${BOLD}拥塞周期:${NC} ${WHITE}$phase_desc${NC}"
    local progress_bar=$(draw_phase_progress "$current_phase" "$total_phases" "$loss_level")
    echo -e "  $progress_bar  [${current_phase}/${total_phases}]"
    echo ""

    # 网络配置表格
    echo -e "${BOLD}┌─ 网络配置 (tc netem) ─────────────────────────────────────────────┐${NC}"
    printf "│ %-14s │ %7dms  │ " "总延迟" "$total_delay"
    draw_bar $total_delay 500 25
    echo "│"
    printf "│ %-14s │ %7dms  │ " "抖动" "$jitter"
    draw_bar $jitter 100 25 "$CYAN"
    echo "│"

    # 丢包级别和模型
    local loss_color="$GREEN"
    local loss_model="无"
    if [ "$loss_level" -gt 0 ]; then
        if [ "$loss_level" -le 20 ]; then
            loss_color="$YELLOW"
            loss_model="轻度突发"
        elif [ "$loss_level" -le 50 ]; then
            loss_color="$YELLOW"
            loss_model="中度突发"
        elif [ "$loss_level" -le 80 ]; then
            loss_color="$RED"
            loss_model="重度突发"
        else
            loss_color="$RED"
            loss_model="极端突发"
        fi
    fi
    printf "│ %-14s │ ${loss_color}%6d%%${NC}    │ " "丢包级别" "$loss_level"
    draw_bar $loss_level 100 25 "$loss_color"
    echo "│"
    printf "│ %-14s │ %-10s │                           │\n" "丢包模型" "$loss_model"

    printf "│ %-14s │ %6d%%    │ " "乱序" "$reorder"
    draw_bar $reorder 20 25 "$MAGENTA"
    echo "│"

    # 事件间隔（仅动态模式显示）
    if [ "$DYNAMIC_MODE" = "1" ]; then
        printf "│ %-14s │ %7dms  │ " "事件间隔" "$OU_INTERVAL"
        draw_bar $OU_INTERVAL 500 25 "$CYAN"
        echo "│"
    fi

    echo -e "${BOLD}└────────────────────────────────────────────────────────────────────┘${NC}"
    echo ""

    # 实测统计表格
    echo -e "${BOLD}┌─ 实测统计 ─────────────────────────────────────────────────────────┐${NC}"

    # 当前 RTT
    if [ "$last_status" = "ok" ]; then
        printf "│ %-14s │ ${GREEN}%10s${NC}  │                           │\n" "当前 RTT" "$last_rtt ms"
    else
        printf "│ %-14s │ ${RED}%10s${NC}  │                           │\n" "当前 RTT" "丢包!"
    fi

    # 平均/最小/最大 RTT（使用智能格式化）
    local avg_formatted=$(format_rtt_table $avg_rtt_us 10)
    printf "│ %-14s │ %s  │                           │\n" "平均 RTT" "$avg_formatted"

    if [ "$min_rtt_us" -lt $RTT_INITIAL_US ]; then
        local min_formatted=$(format_rtt_table $min_rtt_us 10)
        local max_formatted=$(format_rtt_table $max_rtt_us 10)
        printf "│ %-14s │ %s  │                           │\n" "最小 RTT" "$min_formatted"
        printf "│ %-14s │ %s  │                           │\n" "最大 RTT" "$max_formatted"
    else
        printf "│ %-14s │ %10s  │                           │\n" "最小 RTT" "-"
        printf "│ %-14s │ %10s  │                           │\n" "最大 RTT" "-"
    fi

    local jitter_formatted=$(format_rtt_table $jitter_us 10)
    printf "│ %-14s │ %s  │                           │\n" "实测抖动" "$jitter_formatted"

    echo -e "├────────────────────────────────────────────────────────────────────┤"
    printf "│ %-14s │ %10d  │                           │\n" "探测总数" "$probe_total"
    printf "│ %-14s │ %10d  │                           │\n" "丢包数" "$probe_lost"

    # 实测丢包率
    if [ "$loss_rate" -gt 20 ]; then
        printf "│ %-14s │ ${RED}%9d%%${NC}  │                           │\n" "实测丢包率" "$loss_rate"
    elif [ "$loss_rate" -gt 5 ]; then
        printf "│ %-14s │ ${YELLOW}%9d%%${NC}  │                           │\n" "实测丢包率" "$loss_rate"
    else
        printf "│ %-14s │ ${GREEN}%9d%%${NC}  │                           │\n" "实测丢包率" "$loss_rate"
    fi

    echo -e "${BOLD}└────────────────────────────────────────────────────────────────────┘${NC}"
    echo ""

    # 科学解释
    echo -e "${DIM}提示: 在另一个终端运行 NetPredictor 或你的测试程序${NC}"
    echo ""
}

# =============================================================================
# 渲染马尔可夫专用面板
# =============================================================================
# 马尔可夫场景的仪表盘，显示状态机特有信息
#
render_markov_dashboard() {
    local scenario_desc="$1"
    local current_state="$2"
    local state_desc="$3"
    local state_progress="$4"
    local state_duration_ms="$5"
    local transition_count="$6"
    local intensity="$7"
    local elapsed="$8"
    local remaining="$9"
    local iface="${10}"
    local base_delay="${11}"

    # 网络配置
    local total_delay="${12}"
    local jitter="${13}"
    local loss_level="${14}"
    local reorder="${15}"

    # 探测统计
    local probe_total="${16}"
    local probe_lost="${17}"
    local loss_rate="${18}"
    local avg_rtt_us="${19}"
    local min_rtt_us="${20}"
    local max_rtt_us="${21}"
    local jitter_us="${22}"
    local last_rtt="${23}"
    local last_status="${24}"

    # 清屏并定位
    tput cup 0 0

    # 标题
    echo -e "${CYAN}╔══════════════════════════════════════════════════════════════════════╗${NC}"
    echo -e "${CYAN}║${NC}  ${BOLD}网络状况模拟器 v2.0${NC} - 马尔可夫随机场景                             ${CYAN}║${NC}"
    echo -e "${CYAN}╠══════════════════════════════════════════════════════════════════════╣${NC}"
    printf "${CYAN}║${NC}  接口: ${GREEN}%-8s${NC}  基准延迟: ${GREEN}%3dms${NC}  剩余: ${YELLOW}%3ds${NC}                       ${CYAN}║${NC}\n" "$iface" "$base_delay" "$remaining"
    echo -e "${CYAN}╚══════════════════════════════════════════════════════════════════════╝${NC}"
    echo ""

    # 场景信息
    echo -e "${BOLD}场景:${NC} ${MAGENTA}$scenario_desc${NC}"
    echo ""

    # 马尔可夫状态信息
    echo -e "${BOLD}┌─ 马尔可夫状态机 ───────────────────────────────────────────────────┐${NC}"

    # 当前状态（根据严重程度着色）
    local state_color="$GREEN"
    case "$current_state" in
        NORMAL)           state_color="$GREEN" ;;
        BUILDING)         state_color="$YELLOW" ;;
        RECOVERING)       state_color="$CYAN" ;;
        ROUTE_CHANGE)     state_color="$MAGENTA" ;;
        CONGESTED)        state_color="$YELLOW" ;;
        WIFI_INTERFERENCE) state_color="$MAGENTA" ;;
        BURST)            state_color="$RED" ;;
        SEVERE)           state_color="$RED" ;;
    esac

    printf "│ %-14s │ ${state_color}%-18s${NC} │                     │\n" "当前状态" "$current_state"
    printf "│ %-14s │ %-18s │                     │\n" "状态描述" "$state_desc"

    # 状态进度条
    local progress_width=25
    local filled=$((state_progress * progress_width / 100))
    [ $filled -gt $progress_width ] && filled=$progress_width
    [ $filled -lt 0 ] && filled=0

    local progress_bar=""
    for ((i=0; i<filled; i++)); do
        progress_bar+="█"
    done
    for ((i=filled; i<progress_width; i++)); do
        progress_bar+="░"
    done

    local duration_sec=$((state_duration_ms / 1000))
    local duration_dec=$(((state_duration_ms % 1000) / 100))
    printf "│ %-14s │ ${state_color}%s${NC} │ %d.%ds      │\n" "状态进度" "$progress_bar" "$duration_sec" "$duration_dec"

    printf "│ %-14s │ %18d │                     │\n" "转移次数" "$transition_count"

    # 激烈程度条
    local intensity_bar=""
    for ((i=1; i<=10; i++)); do
        if [ $i -le $intensity ]; then
            if [ $i -le 3 ]; then
                intensity_bar+="${GREEN}█${NC}"
            elif [ $i -le 6 ]; then
                intensity_bar+="${YELLOW}█${NC}"
            else
                intensity_bar+="${RED}█${NC}"
            fi
        else
            intensity_bar+="░"
        fi
    done
    printf "│ %-14s │ %b          │ [%d/10]             │\n" "激烈程度" "$intensity_bar" "$intensity"

    echo -e "${BOLD}└────────────────────────────────────────────────────────────────────┘${NC}"
    echo ""

    # 网络配置表格
    echo -e "${BOLD}┌─ 网络配置 (tc netem) ─────────────────────────────────────────────┐${NC}"
    printf "│ %-14s │ %7dms  │ " "总延迟" "$total_delay"
    draw_bar $total_delay 500 25
    echo "│"
    printf "│ %-14s │ %7dms  │ " "抖动" "$jitter"
    draw_bar $jitter 100 25 "$CYAN"
    echo "│"

    # 丢包级别
    local loss_color="$GREEN"
    local loss_model="无"
    if [ "$loss_level" -gt 0 ]; then
        if [ "$loss_level" -le 20 ]; then
            loss_color="$YELLOW"
            loss_model="轻度突发"
        elif [ "$loss_level" -le 50 ]; then
            loss_color="$YELLOW"
            loss_model="中度突发"
        elif [ "$loss_level" -le 80 ]; then
            loss_color="$RED"
            loss_model="重度突发"
        else
            loss_color="$RED"
            loss_model="极端突发"
        fi
    fi
    printf "│ %-14s │ ${loss_color}%6d%%${NC}    │ " "丢包级别" "$loss_level"
    draw_bar $loss_level 100 25 "$loss_color"
    echo "│"
    printf "│ %-14s │ %-10s │                           │\n" "丢包模型" "$loss_model"

    printf "│ %-14s │ %6d%%    │ " "乱序" "$reorder"
    draw_bar $reorder 20 25 "$MAGENTA"
    echo "│"

    # 事件间隔
    printf "│ %-14s │ %7dms  │ " "事件间隔" "$OU_INTERVAL"
    draw_bar $OU_INTERVAL 500 25 "$CYAN"
    echo "│"

    echo -e "${BOLD}└────────────────────────────────────────────────────────────────────┘${NC}"
    echo ""

    # 实测统计表格
    echo -e "${BOLD}┌─ 实测统计 ─────────────────────────────────────────────────────────┐${NC}"

    # 当前 RTT
    if [ "$last_status" = "ok" ]; then
        printf "│ %-14s │ ${GREEN}%10s${NC}  │                           │\n" "当前 RTT" "$last_rtt ms"
    else
        printf "│ %-14s │ ${RED}%10s${NC}  │                           │\n" "当前 RTT" "丢包!"
    fi

    # 平均/最小/最大 RTT
    local avg_formatted=$(format_rtt_table $avg_rtt_us 10)
    printf "│ %-14s │ %s  │                           │\n" "平均 RTT" "$avg_formatted"

    if [ "$min_rtt_us" -lt $RTT_INITIAL_US ]; then
        local min_formatted=$(format_rtt_table $min_rtt_us 10)
        local max_formatted=$(format_rtt_table $max_rtt_us 10)
        printf "│ %-14s │ %s  │                           │\n" "最小 RTT" "$min_formatted"
        printf "│ %-14s │ %s  │                           │\n" "最大 RTT" "$max_formatted"
    else
        printf "│ %-14s │ %10s  │                           │\n" "最小 RTT" "-"
        printf "│ %-14s │ %10s  │                           │\n" "最大 RTT" "-"
    fi

    local jitter_formatted=$(format_rtt_table $jitter_us 10)
    printf "│ %-14s │ %s  │                           │\n" "实测抖动" "$jitter_formatted"

    echo -e "├────────────────────────────────────────────────────────────────────┤"
    printf "│ %-14s │ %10d  │                           │\n" "探测总数" "$probe_total"
    printf "│ %-14s │ %10d  │                           │\n" "丢包数" "$probe_lost"

    # 实测丢包率
    if [ "$loss_rate" -gt 20 ]; then
        printf "│ %-14s │ ${RED}%9d%%${NC}  │                           │\n" "实测丢包率" "$loss_rate"
    elif [ "$loss_rate" -gt 5 ]; then
        printf "│ %-14s │ ${YELLOW}%9d%%${NC}  │                           │\n" "实测丢包率" "$loss_rate"
    else
        printf "│ %-14s │ ${GREEN}%9d%%${NC}  │                           │\n" "实测丢包率" "$loss_rate"
    fi

    echo -e "${BOLD}└────────────────────────────────────────────────────────────────────┘${NC}"
    echo ""

    echo -e "${DIM}提示: 马尔可夫状态机根据转移概率随机切换网络状态${NC}"
    echo ""
}

# =============================================================================
# 渲染最终报告
# 注意：RTT 值现在是微秒
# =============================================================================
render_final_report() {
    local probe_total="$1"
    local probe_lost="$2"
    local loss_rate="$3"
    local avg_rtt_us="$4"
    local min_rtt_us="$5"
    local max_rtt_us="$6"

    clear
    echo ""
    echo -e "${CYAN}╔══════════════════════════════════════════════════════════════════════╗${NC}"
    echo -e "${CYAN}║${NC}  ${BOLD}网络模拟完成 - 统计报告${NC}                                           ${CYAN}║${NC}"
    echo -e "${CYAN}╚══════════════════════════════════════════════════════════════════════╝${NC}"
    echo ""

    echo -e "${BOLD}总体统计:${NC}"
    echo -e "  ┌──────────────────────┬────────────────┐"
    printf "  │ %-20s │ %14d │\n" "探测总数" "$probe_total"
    printf "  │ %-20s │ %14d │\n" "成功数" "$((probe_total - probe_lost))"
    printf "  │ %-20s │ %14d │\n" "丢包数" "$probe_lost"
    printf "  │ %-20s │ %13d%% │\n" "丢包率" "$loss_rate"
    echo -e "  ├──────────────────────┼────────────────┤"

    local avg_formatted=$(format_rtt $avg_rtt_us)
    printf "  │ %-20s │ %14s │\n" "平均 RTT" "$avg_formatted"

    if [ "$min_rtt_us" -lt $RTT_INITIAL_US ]; then
        local min_formatted=$(format_rtt $min_rtt_us)
        local max_formatted=$(format_rtt $max_rtt_us)
        printf "  │ %-20s │ %14s │\n" "最小 RTT" "$min_formatted"
        printf "  │ %-20s │ %14s │\n" "最大 RTT" "$max_formatted"
    fi
    echo -e "  └──────────────────────┴────────────────┘"
    echo ""
}

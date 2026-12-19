#!/usr/bin/env bash
# ==============================================================================
# 脚本名称: sys_inspect.sh
# 模块归属: Linux-Craft 阶段一 (Week 01) 自动化巡检与系统诊断实验
# 脚本目标: 深入利用 Linux procfs (/proc)、核心命令行工具，采集系统物理资源（CPU、
#          内存、磁盘与 Inode）及 Top 5 进程负载，并生成结构化诊断报告。
# 编程标准: 严格遵循 Google Shell 编程规范，启用生产级防御性开关 set -euo pipefail
# ==============================================================================

# 1. 生产级 Bash 防御性开关
# -e: 命令执行返回非 0 立即退出
# -u: 引用未定义变量立即报错退出
# -o pipefail: 管道中只要有任何子命令失败，整个管道即视为失败
set -euo pipefail

# 2. 终端彩色输出定义（仅在 stdout 为交互式终端时启用 ANSI 颜色）
if [[ -t 1 ]]; then
    readonly COLOR_RESET="\033[0m"
    readonly COLOR_RED="\033[31m"
    readonly COLOR_GREEN="\033[32m"
    readonly COLOR_YELLOW="\033[33m"
    readonly COLOR_BLUE="\033[34m"
    readonly COLOR_CYAN="\033[36m"
    readonly COLOR_BOLD="\033[1m"
else
    readonly COLOR_RESET=""
    readonly COLOR_RED=""
    readonly COLOR_GREEN=""
    readonly COLOR_YELLOW=""
    readonly COLOR_BLUE=""
    readonly COLOR_CYAN=""
    readonly COLOR_BOLD=""
fi

# 3. 报告输出路径与全局配置
SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
readonly SCRIPT_DIR
REPORT_TIMESTAMP="$(date +'%Y%m%d_%H%M%S')"
readonly REPORT_TIMESTAMP
REPORT_FILE="${SCRIPT_DIR}/report_${REPORT_TIMESTAMP}.md"
REPORT_CREATED=0

# 4. 资源清理陷阱 (Trap)
cleanup() {
    local exit_code=$?
    if [[ ${exit_code} -ne 0 ]]; then
        if [[ ${REPORT_CREATED} -eq 1 && -f "${REPORT_FILE}" ]]; then
            rm -f "${REPORT_FILE}"
        fi
        echo -e "\n${COLOR_RED}[ERROR] 脚本异常中断退出，退出码: ${exit_code}${COLOR_RESET}" >&2
    fi
}
trap cleanup EXIT

usage() {
    cat <<EOF
用法: $(basename "$0") [选项]

选项:
  -o, --output <path>  指定 Markdown 报告输出路径（默认: ${SCRIPT_DIR}/report_<timestamp>.md）
  -h, --help           显示此帮助信息
EOF
}

parse_args() {
    while [[ $# -gt 0 ]]; do
        case "$1" in
            -o|--output)
                if [[ $# -lt 2 || -z "$2" ]]; then
                    echo "[ERROR] 选项 $1 需要一个非空的输出文件路径" >&2
                    usage >&2
                    exit 2
                fi
                REPORT_FILE="$2"
                shift 2
                ;;
            -h|--help)
                usage
                exit 0
                ;;
            *)
                echo "[ERROR] 未知选项: $1" >&2
                usage >&2
                exit 2
                ;;
        esac
    done
}

# 5. 辅助打印函数
log_info() {
    echo -e "${COLOR_GREEN}[INFO]${COLOR_RESET} $*"
}

log_header() {
    echo -e "\n${COLOR_CYAN}${COLOR_BOLD}=== $* ===${COLOR_RESET}"
}

# 6. 系统基础与内核信息采集
collect_system_info() {
    log_header "系统与内核基础信息"

    local hostname kernel_release os_name="" uptime_str
    hostname="$(hostname)"
    kernel_release="$(uname -r)"
    if [[ -r /etc/os-release ]]; then
        os_name="$(awk -v sq="'" '
            /^PRETTY_NAME=/ {
                v = substr($0, 13)
                n = length(v)
                if (n >= 2 && ((substr(v, 1, 1) == "\"" && substr(v, n, 1) == "\"") || (substr(v, 1, 1) == sq && substr(v, n, 1) == sq))) {
                    v = substr(v, 2, n - 2)
                }
                print v
                exit
            }
        ' /etc/os-release)"
    fi
    if [[ -z "${os_name}" ]]; then
        os_name="$(uname -s)"
    fi
    uptime_str="$(uptime -p 2>/dev/null || uptime)"

    echo -e "主机名      : ${COLOR_YELLOW}${hostname}${COLOR_RESET}"
    echo -e "操作系统    : ${COLOR_YELLOW}${os_name}${COLOR_RESET}"
    echo -e "内核版本    : ${COLOR_YELLOW}${kernel_release}${COLOR_RESET}"
    echo -e "运行时长    : ${COLOR_YELLOW}${uptime_str}${COLOR_RESET}"

    # 写入 Markdown 报告
    cat >> "${REPORT_FILE}" <<EOF
# Linux 系统资源巡检与诊断报告
- **生成时间**: $(date +'%Y-%m-%d %H:%M:%S')
- **主机名称**: ${hostname}
- **操作系统**: ${os_name}
- **内核版本**: ${kernel_release}
- **运行时间**: ${uptime_str}

---
EOF
}

# 7. CPU 架构与负载采集 (深入解析 /proc/cpuinfo 与 /proc/loadavg)
collect_cpu_info() {
    log_header "CPU 架构与负载分析"

    local cpu_model cpu_cores cpu_arch load_1 load_5 load_15
    cpu_model="$(grep -m 1 "model name" /proc/cpuinfo | cut -d: -f2- | sed 's/^[ \t]*//' || true)"
    cpu_cores="$(nproc 2>/dev/null || grep -c '^processor' /proc/cpuinfo || echo 0)"
    cpu_arch="$(uname -m)"

    # 读取 /proc/loadavg 获取 1m, 5m, 15m 负载
    read -r load_1 load_5 load_15 _ < /proc/loadavg

    echo -e "CPU 架构    : ${COLOR_YELLOW}${cpu_arch}${COLOR_RESET}"
    echo -e "CPU 型号    : ${COLOR_YELLOW}${cpu_model:-Unknown}${COLOR_RESET}"
    echo -e "物理/逻辑核心: ${COLOR_YELLOW}${cpu_cores} 核${COLOR_RESET}"
    echo -e "平均负载    : 1m=${COLOR_YELLOW}${load_1}${COLOR_RESET}, 5m=${COLOR_YELLOW}${load_5}${COLOR_RESET}, 15m=${COLOR_YELLOW}${load_15}${COLOR_RESET}"

    # 判断当前负载健康度 (以 15 分钟负载与核心数比值为基准)
    local load_ratio="N/A"
    if [[ "${cpu_cores}" =~ ^[0-9]+$ ]] && (( cpu_cores > 0 )); then
        load_ratio="$(awk -v l="${load_15}" -v c="${cpu_cores}" 'BEGIN { printf "%.2f", l / c }')"
    fi
    echo -e "负载压力比  : ${COLOR_YELLOW}${load_ratio}${COLOR_RESET} (负载/核心数)"

    cat >> "${REPORT_FILE}" <<EOF
## 1. CPU 架构与负载状态
| 指标项 | 采集值 |
| :--- | :--- |
| **CPU 架构** | ${cpu_arch} |
| **CPU 型号** | ${cpu_model:-Unknown} |
| **核心总数** | ${cpu_cores} 核 |
| **平均负载 (1/5/15m)** | ${load_1} / ${load_5} / ${load_15} |
| **负载核心比** | ${load_ratio} |

EOF
}

# 8. 物理内存与虚拟内存 (深入解析 /proc/meminfo)
collect_memory_info() {
    log_header "内存与交换分区状态"

    local mem_total_kb mem_avail_kb swap_total_kb swap_free_kb
    mem_total_kb="$(awk '/^MemTotal:/ { print $2; exit }' /proc/meminfo)"
    mem_avail_kb="$(awk '/^MemAvailable:/ { print $2; exit }' /proc/meminfo)"
    swap_total_kb="$(awk '/^SwapTotal:/ { print $2; exit }' /proc/meminfo)"
    swap_free_kb="$(awk '/^SwapFree:/ { print $2; exit }' /proc/meminfo)"

    mem_total_kb="${mem_total_kb:-0}"
    mem_avail_kb="${mem_avail_kb:-0}"
    swap_total_kb="${swap_total_kb:-0}"
    swap_free_kb="${swap_free_kb:-0}"

    # 计算 MB 与使用百分比
    local mem_total_mb mem_avail_mb mem_used_percent="0.0"
    mem_total_mb=$(( mem_total_kb / 1024 ))
    mem_avail_mb=$(( mem_avail_kb / 1024 ))
    if (( mem_total_kb > 0 )); then
        mem_used_percent="$(awk -v t="${mem_total_kb}" -v a="${mem_avail_kb}" 'BEGIN { printf "%.1f", (t - a) * 100 / t }')"
    fi

    local swap_total_mb swap_used_mb
    swap_total_mb=$(( swap_total_kb / 1024 ))
    swap_used_mb=$(( (swap_total_kb - swap_free_kb) / 1024 ))

    echo -e "物理内存总量: ${COLOR_YELLOW}${mem_total_mb} MB${COLOR_RESET}"
    echo -e "实际可用内存: ${COLOR_YELLOW}${mem_avail_mb} MB${COLOR_RESET} (MemAvailable，含可回收缓存)"
    echo -e "内存使用率  : ${COLOR_YELLOW}${mem_used_percent}%${COLOR_RESET}"
    echo -e "SWAP 使用   : ${COLOR_YELLOW}${swap_used_mb} MB / ${swap_total_mb} MB${COLOR_RESET}"

    cat >> "${REPORT_FILE}" <<EOF
## 2. 内存与交换空间分析
| 指标项 | 内存指标数值 | 说明 |
| :--- | :--- | :--- |
| **总物理内存** | ${mem_total_mb} MB | 内核实际可用物理页上限 |
| **可用内存 (MemAvailable)** | ${mem_avail_mb} MB | 应用程序可分配上限 (免 Swap) |
| **综合内存使用率** | **${mem_used_percent}%** | (Total - Available) / Total |
| **SWAP 交换区占用** | ${swap_used_mb} MB / ${swap_total_mb} MB | 物理内存不足时置换页 |

EOF
}

# 9. 存储磁盘与 Inode 占用检测
collect_disk_info() {
    log_header "磁盘存储与 Inode 节点检测"

    local df_h_out df_i_out
    df_h_out="$(df -Ph /)"
    df_i_out="$(df -Pi /)"

    echo -e "${COLOR_YELLOW}[根目录 / 分区容量]${COLOR_RESET}"
    awk 'NR==1 || NR==2 { printf "%-18s %-10s %-10s %-10s %s\n", $1, $2, $3, $4, $5 }' <<< "${df_h_out}"

    echo -e "\n${COLOR_YELLOW}[根目录 / Inode 节点消耗]${COLOR_RESET}"
    awk 'NR==1 || NR==2 { printf "%-18s %-10s %-10s %-10s %s\n", $1, $2, $3, $4, $5 }' <<< "${df_i_out}"

    cat >> "${REPORT_FILE}" <<EOF
## 3. 磁盘与 Inode 状态
\`\`\`text
${df_h_out}
\`\`\`

Inode 节点分布:
\`\`\`text
${df_i_out}
\`\`\`

EOF
}

# 10. 资源消耗 TOP 5 进程追踪
collect_top_processes() {
    log_header "CPU 与 内存占用 Top 5 进程列表"

    local ps_cpu_all ps_mem_all ps_cpu_top ps_mem_top
    ps_cpu_all="$(ps -eo pid,user,%cpu,%mem,comm --sort=-%cpu)"
    ps_mem_all="$(ps -eo pid,user,%mem,%cpu,comm --sort=-%mem)"
    ps_cpu_top="$(awk 'NR <= 6' <<< "${ps_cpu_all}")"
    ps_mem_top="$(awk 'NR <= 6' <<< "${ps_mem_all}")"

    echo -e "${COLOR_YELLOW}[CPU 占用 Top 5]${COLOR_RESET}"
    printf '%s\n' "${ps_cpu_top}"

    echo -e "\n${COLOR_YELLOW}[物理内存 占用 Top 5]${COLOR_RESET}"
    printf '%s\n' "${ps_mem_top}"

    cat >> "${REPORT_FILE}" <<EOF
## 4. 关键活跃进程 Top 5
### CPU 占用排名
\`\`\`text
${ps_cpu_top}
\`\`\`

### 内存占用排名
\`\`\`text
${ps_mem_top}
\`\`\`

EOF
}

# 11. 主执行流程
main() {
    parse_args "$@"

    echo -e "${COLOR_BOLD}${COLOR_BLUE}====================================================${COLOR_RESET}"
    echo -e "${COLOR_BOLD}${COLOR_BLUE}    Linux-Craft 自动化系统资源诊断巡检器 (v1.0)       ${COLOR_RESET}"
    echo -e "${COLOR_BOLD}${COLOR_BLUE}====================================================${COLOR_RESET}"

    # 初始化清空或创建报告文件
    local report_dir
    report_dir="$(dirname "${REPORT_FILE}")"
    mkdir -p "${report_dir}"
    : > "${REPORT_FILE}"
    REPORT_CREATED=1

    collect_system_info
    collect_cpu_info
    collect_memory_info
    collect_disk_info
    collect_top_processes

    log_header "巡检总结"
    log_info "全系统巡检完成！"
    log_info "已成功导出结构化 Markdown 报告: ${COLOR_YELLOW}${REPORT_FILE}${COLOR_RESET}"
}

main "$@"

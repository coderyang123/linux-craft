#!/usr/bin/env bash
# ==============================================================================
# 脚本名称: run_perf_profile.sh
# 模块归属: Linux-Craft 阶段八 (Week 30) 性能调优竞技场自动剖析脚本
# 脚本目标: 自动运行 perf_arena Naive vs Optimized 基准对比；当内核支持 perf
#          时自动采集 PMU 硬件计数器 (perf stat) 与采样数据 (perf record)，并在
#          FlameGraph 可用时渲染 SVG 火焰图；在 WSL2 等受限环境下优雅降级。
# 编程标准: 启用生产级防御性开关 set -euo pipefail
# ==============================================================================

set -euo pipefail

readonly COLOR_RESET="\033[0m"
readonly COLOR_RED="\033[31m"
readonly COLOR_GREEN="\033[32m"
readonly COLOR_YELLOW="\033[33m"
readonly COLOR_BLUE="\033[34m"
readonly COLOR_CYAN="\033[36m"
readonly COLOR_BOLD="\033[1m"

readonly SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
readonly LAB_DIR="$(cd "${SCRIPT_DIR}/.." && pwd)"
readonly REPO_ROOT="$(cd "${LAB_DIR}/../.." && pwd)"
readonly OUTPUT_DIR="${LAB_DIR}/perf_artifacts_$(date +'%Y%m%d_%H%M%S')_$$"
HAS_HW_PMU=0

cleanup() {
    local exit_code=$?
    if [[ ${exit_code} -ne 0 ]]; then
        echo -e "\n${COLOR_RED}[ERROR] 性能剖析脚本异常退出，退出码: ${exit_code}${COLOR_RESET}" >&2
    fi
}
trap cleanup EXIT

log_info() {
    echo -e "${COLOR_GREEN}[INFO]${COLOR_RESET} $*"
}

log_warn() {
    echo -e "${COLOR_YELLOW}[WARN]${COLOR_RESET} $*"
}

log_header() {
    echo -e "\n${COLOR_CYAN}${COLOR_BOLD}=== $* ===${COLOR_RESET}"
}

resolve_perf_arena() {
    if [[ $# -ge 1 && -n "${1}" ]]; then
        if [[ -x "${1}" ]]; then
            echo "${1}"
            return 0
        fi
        echo -e "${COLOR_RED}[ERROR] 指定的可执行文件不存在或不可执行: ${1}${COLOR_RESET}" >&2
        return 1
    fi

    local candidates=(
        "${REPO_ROOT}/build/solutions-relwithdebinfo/bin/perf_arena"
        "${REPO_ROOT}/cmake-build-relwithdebinfo/bin/perf_arena"
        "${REPO_ROOT}/build/bin/perf_arena"
        "${REPO_ROOT}/build-lab08/perf_arena"
        "${REPO_ROOT}/build/solutions-debug/bin/perf_arena"
        "${REPO_ROOT}/cmake-build-debug/bin/perf_arena"
        "${LAB_DIR}/build/perf_arena"
        "${LAB_DIR}/build/bin/perf_arena"
        "./perf_arena"
    )

    local candidate
    for candidate in "${candidates[@]}"; do
        if [[ -x "${candidate}" ]]; then
            echo "${candidate}"
            return 0
        fi
    done

    echo -e "${COLOR_RED}[ERROR] 未找到 perf_arena 可执行文件。请先构建 lab08_daemon_perf:${COLOR_RESET}" >&2
    echo "  cmake -S labs/lab08_daemon_perf -B build-lab08 -DCMAKE_BUILD_TYPE=RelWithDebInfo" >&2
    echo "  cmake --build build-lab08 -j" >&2
    echo "  $0 ./build-lab08/perf_arena" >&2
    return 1
}

check_perf_available() {
    HAS_HW_PMU=0
    if ! command -v perf >/dev/null 2>&1; then
        return 1
    fi
    # 验证当前内核与 perf_event_paranoid 权限下 perf stat 是否真正可用（兼容 WSL2）
    if ! perf stat -e task-clock -- true >/dev/null 2>&1; then
        return 1
    fi
    if perf stat -e cycles -- true >/dev/null 2>&1; then
        HAS_HW_PMU=1
    fi
    return 0
}

run_baseline_comparison() {
    local bin="$1"
    log_header "1. 运行 perf_arena 全量 Naive vs Optimized 对比"
    "${bin}" --mode=compare --bench=all
}

run_perf_stat_suite() {
    local bin="$1"
    log_header "2. 采集硬件 PMU 计数器 (perf stat)"

    local events
    if [[ ${HAS_HW_PMU} -eq 1 ]]; then
        events="task-clock,context-switches,page-faults,cycles,instructions,cache-references,cache-misses,L1-dcache-loads,L1-dcache-load-misses,branch-misses"
    else
        log_warn "硬件 PMU 事件 (cycles) 在当前环境不可用，已降级为纯软件事件采集。"
        events="task-clock,context-switches,cpu-migrations,page-faults"
    fi

    log_info ">>> [Cache Locality] Naive (列优先缓存击穿)"
    perf stat -e "${events}" -- "${bin}" --mode=naive --bench=cache 2>&1 | tee "${OUTPUT_DIR}/perf_stat_cache_naive.txt" || true

    log_info ">>> [Cache Locality] Optimized (行优先 64x64 分块)"
    perf stat -e "${events}" -- "${bin}" --mode=optimized --bench=cache 2>&1 | tee "${OUTPUT_DIR}/perf_stat_cache_opt.txt" || true

    log_info ">>> [False Sharing] Naive (同 64B 缓存行乒乓竞争)"
    perf stat -e "${events}" -- "${bin}" --mode=naive --bench=false-sharing 2>&1 | tee "${OUTPUT_DIR}/perf_stat_fs_naive.txt" || true

    log_info ">>> [False Sharing] Optimized (alignas(64) 独占缓存行)"
    perf stat -e "${events}" -- "${bin}" --mode=optimized --bench=false-sharing 2>&1 | tee "${OUTPUT_DIR}/perf_stat_fs_opt.txt" || true
}

run_flamegraph_capture() {
    local bin="$1"
    log_header "3. 采集 CPU 调用栈采样数据 (perf record -> perf script)"

    local perf_data="${OUTPUT_DIR}/perf_naive_cache.data"
    local perf_script_out="${OUTPUT_DIR}/perf_naive_cache.script"
    local perf_err="${OUTPUT_DIR}/perf_record.err"

    if ! perf record -F 99 -g --call-graph dwarf -o "${perf_data}" -- "${bin}" --mode=naive --bench=cache >"${OUTPUT_DIR}/perf_record.out" 2>"${perf_err}"; then
        log_warn "DWARF 采样失败（详见 ${perf_err}），尝试使用帧指针 (-g --call-graph fp) 采样..."
        if ! perf record -F 99 -g --call-graph fp -o "${perf_data}" -- "${bin}" --mode=naive --bench=cache >"${OUTPUT_DIR}/perf_record.out" 2>>"${perf_err}"; then
            log_warn "perf record 无法在当前内核权限下运行（详见 ${perf_err}，可检查 /proc/sys/kernel/perf_event_paranoid）。"
            return 0
        fi
    fi

    if ! perf script -i "${perf_data}" > "${perf_script_out}" 2>>"${perf_err}"; then
        log_warn "perf script 导出失败（详见 ${perf_err}），跳过火焰图生成。"
        return 0
    fi
    if [[ ! -s "${perf_script_out}" ]]; then
        log_warn "perf.data 未包含有效采样 (0 samples)，跳过火焰图生成。"
        return 0
    fi
    log_info "已导出调用栈采样文件: ${perf_script_out}"

    local fg_dir="${FLAMEGRAPH_DIR:-}"
    local collapse_bin=""
    local flame_bin=""

    if [[ -n "${fg_dir}" && -x "${fg_dir}/stackcollapse-perf.pl" && -x "${fg_dir}/flamegraph.pl" ]]; then
        collapse_bin="${fg_dir}/stackcollapse-perf.pl"
        flame_bin="${fg_dir}/flamegraph.pl"
    elif command -v stackcollapse-perf.pl >/dev/null 2>&1 && command -v flamegraph.pl >/dev/null 2>&1; then
        collapse_bin="$(command -v stackcollapse-perf.pl)"
        flame_bin="$(command -v flamegraph.pl)"
    fi

    if [[ -n "${collapse_bin}" && -n "${flame_bin}" ]]; then
        local folded="${OUTPUT_DIR}/perf_naive_cache.folded"
        local svg="${OUTPUT_DIR}/perf_naive_cache_flamegraph.svg"
        "${collapse_bin}" "${perf_script_out}" > "${folded}"
        "${flame_bin}" --title="perf_arena Naive Cache CPU FlameGraph" "${folded}" > "${svg}"
        log_info "已成功生成交互式火焰图: ${COLOR_YELLOW}${svg}${COLOR_RESET}"
    else
        log_warn "未检测到 FlameGraph 脚本 (stackcollapse-perf.pl / flamegraph.pl)。"
        echo "  可通过以下命令安装并渲染 SVG 火焰图:"
        echo "    git clone --depth 1 https://github.com/brendangregg/FlameGraph.git /tmp/FlameGraph"
        echo "    /tmp/FlameGraph/stackcollapse-perf.pl \"${perf_script_out}\" | /tmp/FlameGraph/flamegraph.pl > \"${OUTPUT_DIR}/perf_naive_cache_flamegraph.svg\""
    fi
}

run_strace_fallback_summary() {
    local bin="$1"
    log_header "附加观测: 使用 strace -c 对比系统调用数量 (Syscall Benchmark)"

    if ! command -v strace >/dev/null 2>&1; then
        log_warn "未安装 strace，跳过系统调用统计（可通过 sudo apt install strace 安装）。"
        return 0
    fi

    log_info ">>> [Syscall] Naive (1 字节无缓冲 write 循环)"
    strace -c -- "${bin}" --mode=naive --bench=syscall 2>&1 | tee "${OUTPUT_DIR}/strace_syscall_naive.txt" || true

    log_info ">>> [Syscall] Optimized (64 KiB 缓冲 write)"
    strace -c -- "${bin}" --mode=optimized --bench=syscall 2>&1 | tee "${OUTPUT_DIR}/strace_syscall_opt.txt" || true
}

main() {
    echo -e "${COLOR_BOLD}${COLOR_BLUE}================================================================${COLOR_RESET}"
    echo -e "${COLOR_BOLD}${COLOR_BLUE}   Linux-Craft Stage 8: perf 性能剖析与火焰图采集工具 (v1.0)     ${COLOR_RESET}"
    echo -e "${COLOR_BOLD}${COLOR_BLUE}================================================================${COLOR_RESET}"

    local perf_bin
    perf_bin="$(resolve_perf_arena "$@")"
    log_info "目标二进制: ${COLOR_YELLOW}${perf_bin}${COLOR_RESET}"
    local perf_bin_lower="${perf_bin,,}"
    if [[ "${perf_bin_lower}" == *debug* ]]; then
        log_warn "检测到 Debug 构建路径 (${perf_bin})：-O0 会严重扭曲性能基准数据，建议使用 RelWithDebInfo 构建。"
    fi

    mkdir -p "${OUTPUT_DIR}"
    log_info "产物输出目录: ${COLOR_YELLOW}${OUTPUT_DIR}${COLOR_RESET}"

    run_baseline_comparison "${perf_bin}"

    if check_perf_available; then
        run_perf_stat_suite "${perf_bin}"
        run_flamegraph_capture "${perf_bin}"
    else
        log_warn "当前环境不支持 perf（常见于 WSL2 默认内核未编译对应版本的 linux-tools/perf 或 perf_event_paranoid 受限）。"
        echo "  [WSL2 启用指引]:"
        echo "    1. 原生 Ubuntu: sudo apt install linux-tools-common linux-tools-\$(uname -r)"
        echo "    2. 权限调优:    sudo sysctl -w kernel.perf_event_paranoid=1  (仅需内核态符号时临时设为 -1，采集后请恢复)"
        echo "    3. WSL2 内核:   可从 microsoft/WSL2-Linux-Kernel 源码目录编译 tools/perf"
        echo "  当前已自动降级为高精度单调时钟基准对比 + strace 系统调用统计。"
    fi

    run_strace_fallback_summary "${perf_bin}"

    log_header "剖析流程完成"
    log_info "所有性能记录已保存至: ${COLOR_YELLOW}${OUTPUT_DIR}${COLOR_RESET}"
}

main "$@"

#!/usr/bin/env bash
# ==============================================================================
# 脚本名称: env_bootstrap_check.sh
# 模块归属: Linux-Craft 阶段一 (Week 02) Modern C23 开发环境与工具链自检脚本
# 脚本目标: 自动检测 Linux 内核/WSL2 环境、GCC/Clang 纯净 C23 编译能力、
#          CMake (>= 3.25)、Ninja/Make、GDB/clang-tidy-19/Valgrind/Binutils/tmux，
#          对缺失或版本不足的组件给出可直接复制的 Ubuntu 24.04 安装命令。
# ==============================================================================

set -euo pipefail

# 终端彩色输出定义（仅在 stdout 为交互式终端时启用 ANSI 颜色）
if [[ -t 1 ]]; then
    readonly C_RESET="\033[0m"
    readonly C_RED="\033[31m"
    readonly C_GREEN="\033[32m"
    readonly C_YELLOW="\033[33m"
    readonly C_BLUE="\033[34m"
    readonly C_CYAN="\033[36m"
    readonly C_BOLD="\033[1m"
else
    readonly C_RESET=""
    readonly C_RED=""
    readonly C_GREEN=""
    readonly C_YELLOW=""
    readonly C_BLUE=""
    readonly C_CYAN=""
    readonly C_BOLD=""
fi

readonly MIN_CMAKE_VERSION="3.25.0"

PASS_COUNT=0
WARN_COUNT=0
FAIL_COUNT=0
MISSING_PKGS=()
WORK_TMP_DIR=""

cleanup() {
    if [[ -n "${WORK_TMP_DIR}" && -d "${WORK_TMP_DIR}" ]]; then
        rm -rf "${WORK_TMP_DIR}"
    fi
}
on_sigint() { exit 130; }
on_sigterm() { exit 143; }
trap cleanup EXIT
trap on_sigint INT
trap on_sigterm TERM

print_header() {
    echo -e "\n${C_CYAN}${C_BOLD}=== $* ===${C_RESET}"
}

mark_pass() {
    PASS_COUNT=$(( PASS_COUNT + 1 ))
    echo -e "  ${C_GREEN}[PASS]${C_RESET} $*"
}

mark_warn() {
    WARN_COUNT=$(( WARN_COUNT + 1 ))
    echo -e "  ${C_YELLOW}[WARN]${C_RESET} $*"
}

mark_fail() {
    FAIL_COUNT=$(( FAIL_COUNT + 1 ))
    echo -e "  ${C_RED}[FAIL]${C_RESET} $*"
}

add_missing_pkg() {
    local pkg="$1"
    local existing
    for existing in "${MISSING_PKGS[@]+"${MISSING_PKGS[@]}"}"; do
        if [[ "${existing}" == "${pkg}" ]]; then
            return 0
        fi
    done
    MISSING_PKGS+=("${pkg}")
}

# 版本比较: version_ge "3.28.3" "3.25.0" -> 0 (true), version_ge "3.25" "3.25.0" -> 0
version_ge() {
    local current="$1"
    local required="$2"
    local IFS='.'
    local -a cur_parts=() req_parts=()
    read -r -a cur_parts <<< "${current}"
    read -r -a req_parts <<< "${required}"

    local max_len="${#cur_parts[@]}"
    if [[ "${#req_parts[@]}" -gt "${max_len}" ]]; then
        max_len="${#req_parts[@]}"
    fi

    local i cur_val req_val
    for (( i = 0; i < max_len; ++i )); do
        cur_val="${cur_parts[i]:-0}"
        req_val="${req_parts[i]:-0}"
        cur_val="${cur_val%%[^0-9]*}"
        req_val="${req_val%%[^0-9]*}"
        cur_val="${cur_val:-0}"
        req_val="${req_val:-0}"
        if (( 10#${cur_val} > 10#${req_val} )); then
            return 0
        elif (( 10#${cur_val} < 10#${req_val} )); then
            return 1
        fi
    done
    return 0
}

check_os_and_kernel() {
    print_header "1. 操作系统、内核与文件系统环境"

    local kernel_ver arch os_name=""
    kernel_ver="$(uname -r)"
    arch="$(uname -m)"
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

    mark_pass "系统: ${os_name} | 架构: ${arch} | 内核: ${kernel_ver}"

    # 检测 WSL2 vs 原生 Linux
    if [[ -r /proc/version ]] && grep -qiE 'microsoft|wsl' /proc/version; then
        if grep -qi 'WSL2' /proc/version || [[ "${kernel_ver}" == *microsoft-standard-WSL2* ]]; then
            mark_pass "运行环境: WSL2 Linux 内核"
        else
            mark_warn "检测到 WSL 环境，请确认已升级至 WSL2 以获得完整 Linux 系统调用支持"
        fi
    else
        mark_pass "运行环境: 原生 Linux 内核"
    fi

    # 检查当前工作目录是否位于 Windows 9P 挂载盘 (/mnt/c 或 /mnt/c/... 等)
    local cur_dir
    cur_dir="$(pwd)"
    if [[ "${cur_dir}" == /mnt/[a-zA-Z] || "${cur_dir}" == /mnt/[a-zA-Z]/* ]]; then
        mark_warn "当前目录位于 ${cur_dir} (跨文件系统挂载)，强烈建议将代码置于 /home/ 下以避免 I/O 性能瓶颈"
    else
        mark_pass "源码路径位于原生 Linux 文件系统: ${cur_dir}"
    fi
}

extract_compiler_version() {
    local cc_bin="$1"
    local ver=""
    ver="$("${cc_bin}" -dumpfullversion -dumpversion 2>/dev/null || true)"
    if [[ -z "${ver}" ]]; then
        ver="$("${cc_bin}" --version 2>/dev/null | awk '!found && match($0, /[0-9]+\.[0-9]+(\.[0-9]+)?/) { print substr($0, RSTART, RLENGTH); found=1 }' || true)"
    fi
    printf '%s' "${ver}"
}

# 对指定编译器执行真实 C23 语法编译与运行冒烟测试
# 参数 $3: "required" 表示失败记 FAIL，"optional" 表示失败记 WARN
# 参数 $4: 已知编译器版本（可选，用于准确区分版本过低与编译异常）
# 参数 $5: 最低要求版本（可选）
test_c23_compiler() {
    local cc_bin="$1"
    local label="$2"
    local severity="${3:-required}"
    local cc_ver="${4:-}"
    local min_ver="${5:-}"
    local c_file="${WORK_TMP_DIR}/c23_probe.c"
    local out_bin="${WORK_TMP_DIR}/c23_probe_${label}"

    cat <<'EOF' > "${c_file}"
#include <stdckdint.h>
#include <stdint.h>
#include <stdio.h>

enum ProbeErr : uint8_t {
    PROBE_OK = 0,
    PROBE_FAIL = 1,
};

struct AlignedProbe {
    alignas(16) int value;
};

static constexpr int LIMIT = 1'000;
thread_local int tls_slot = 0;

[[nodiscard]] static enum ProbeErr probe_fn(int value, [[maybe_unused]] int unused_arg) {
    auto zero = 0;
    bool ok = false;
    switch (value) {
    case 5:
        [[fallthrough]];
    default:
        ok = (value >= zero && value <= LIMIT);
        break;
    }
    return ok ? PROBE_OK : PROBE_FAIL;
}

int main() {
    constexpr int STEP = 2;
    alignas(16) struct AlignedProbe aligned = { .value = STEP };
    auto p = nullptr;
    int arr[4] = {};
    int sum = 0;
    static_assert(sizeof(enum ProbeErr) == 1);
    static_assert(alignof(struct AlignedProbe) >= 16);
    typeof(arr[0]) v = 0b0000'0101;
    bool overflow = ckd_add(&sum, v, aligned.value);
    tls_slot = sum;
    if (p != nullptr || overflow || tls_slot != 7 || probe_fn(v, 0) != PROBE_OK) {
        return 1;
    }
    return 0;
}
EOF

    local err_log="${WORK_TMP_DIR}/c23_err_${label}.log"
    if "${cc_bin}" -std=c23 -Wall -Wextra -Werror -pedantic "${c_file}" -o "${out_bin}" 2>"${err_log}"; then
        if "${out_bin}"; then
            local ver_line
            ver_line="$("${cc_bin}" --version | head -n 1)"
            mark_pass "${label} (${cc_bin}): C23 严格编译与执行通过 | ${ver_line}"
            return 0
        else
            mark_fail "${label} (${cc_bin}): C23 探针程序运行异常"
            return 1
        fi
    else
        local first_err
        first_err="$(head -n 2 "${err_log}" | tr '\n' ' ')"
        if [[ "${severity}" == "optional" ]]; then
            if [[ -n "${min_ver}" ]] && { [[ -z "${cc_ver}" ]] || ! version_ge "${cc_ver}" "${min_ver}"; }; then
                mark_warn "${label} (${cc_bin}): 版本 ${cc_ver:-未知} 低于 ${label} ${min_ver}，尚未完整支持 C23 特性（建议安装 clang-19）"
            else
                mark_warn "${label} (${cc_bin}): C23 探针编译失败 (${first_err})"
            fi
        else
            mark_fail "${label} (${cc_bin}): 不支持完整 -std=c23 严格编译 (${first_err})"
        fi
        return 1
    fi
}

check_compilers() {
    print_header "2. Modern C23 编译器检测 (GCC 14+ & Clang 19+)"

    local c23_ready=0
    local found_gcc=""
    local found_clang=""

    if command -v gcc-15 >/dev/null 2>&1; then
        found_gcc="gcc-15"
    elif command -v gcc-14 >/dev/null 2>&1; then
        found_gcc="gcc-14"
    elif command -v gcc >/dev/null 2>&1; then
        found_gcc="gcc"
    fi

    if command -v clang-21 >/dev/null 2>&1; then
        found_clang="clang-21"
    elif command -v clang-20 >/dev/null 2>&1; then
        found_clang="clang-20"
    elif command -v clang-19 >/dev/null 2>&1; then
        found_clang="clang-19"
    elif command -v clang >/dev/null 2>&1; then
        found_clang="clang"
    elif command -v clang-18 >/dev/null 2>&1; then
        found_clang="clang-18"
    fi

    if [[ -n "${found_gcc}" ]]; then
        local gcc_ver
        gcc_ver="$(extract_compiler_version "${found_gcc}")"
        if test_c23_compiler "${found_gcc}" "GCC" "required" "${gcc_ver}" "14.0.0"; then
            c23_ready=1
        elif [[ -z "${gcc_ver}" ]] || ! version_ge "${gcc_ver}" "14.0.0"; then
            add_missing_pkg "gcc-14"
        fi
    else
        mark_fail "未找到 gcc / gcc-14+ 编译器"
        add_missing_pkg "build-essential"
        add_missing_pkg "gcc-14"
    fi

    if [[ -n "${found_clang}" ]]; then
        local clang_sev="required"
        local clang_ver
        clang_ver="$(extract_compiler_version "${found_clang}")"
        if [[ "${c23_ready}" -eq 1 ]]; then
            clang_sev="optional"
        fi
        if test_c23_compiler "${found_clang}" "Clang" "${clang_sev}" "${clang_ver}" "19.0.0"; then
            c23_ready=1
        elif [[ -z "${clang_ver}" ]] || ! version_ge "${clang_ver}" "19.0.0"; then
            add_missing_pkg "clang-19"
        fi
    else
        mark_warn "未安装 clang-19（用于双编译器交叉验证；GCC 14+ 已提供完整 C23 支持）"
        add_missing_pkg "clang-19"
    fi

    if [[ "${c23_ready}" -eq 0 ]]; then
        mark_fail "当前环境尚无可用的 C23 编译器，请安装 gcc-14 或 clang-19"
    fi
}

check_build_tools() {
    print_header "3. 构建系统检测 (CMake >= 3.25 / Ninja / Make / pkg-config)"

    if command -v cmake >/dev/null 2>&1; then
        local cmake_ver
        cmake_ver="$(cmake --version | head -n 1 | awk '{print $3}')"
        if version_ge "${cmake_ver}" "${MIN_CMAKE_VERSION}"; then
            mark_pass "cmake ${cmake_ver} (>= ${MIN_CMAKE_VERSION})"
        else
            mark_fail "cmake 版本过低: ${cmake_ver} (要求 >= ${MIN_CMAKE_VERSION})"
            add_missing_pkg "cmake"
        fi
    else
        mark_fail "未找到 cmake (要求 >= ${MIN_CMAKE_VERSION})"
        add_missing_pkg "cmake"
    fi

    local has_generator=0
    if command -v ninja >/dev/null 2>&1; then
        mark_pass "ninja $(ninja --version)"
        has_generator=1
    else
        mark_warn "未找到 ninja-build（推荐安装以获得极速增量构建）"
        add_missing_pkg "ninja-build"
    fi

    if command -v make >/dev/null 2>&1; then
        mark_pass "make ($(make --version | head -n 1))"
        has_generator=1
    else
        mark_warn "未找到 make"
        add_missing_pkg "build-essential"
    fi

    if [[ "${has_generator}" -eq 0 ]]; then
        mark_fail "未找到任何底层构建执行器 (ninja 或 make)"
    fi

    if command -v pkg-config >/dev/null 2>&1; then
        mark_pass "pkg-config $(pkg-config --version)"
    else
        mark_warn "未找到 pkg-config"
        add_missing_pkg "pkg-config"
    fi
}

check_debug_and_workflow_tools() {
    print_header "4. 调试、静态分析、ELF 与效率工具 (GDB / clang-tidy-19 / Valgrind / Binutils / tmux)"

    if command -v gdb >/dev/null 2>&1; then
        mark_pass "gdb ($(gdb --version | head -n 1))"
    else
        mark_fail "未找到 gdb 调试器"
        add_missing_pkg "gdb"
    fi

    local found_tidy=""
    if command -v clang-tidy-21 >/dev/null 2>&1; then
        found_tidy="clang-tidy-21"
    elif command -v clang-tidy-20 >/dev/null 2>&1; then
        found_tidy="clang-tidy-20"
    elif command -v clang-tidy-19 >/dev/null 2>&1; then
        found_tidy="clang-tidy-19"
    elif command -v clang-tidy >/dev/null 2>&1; then
        found_tidy="clang-tidy"
    elif command -v clang-tidy-18 >/dev/null 2>&1; then
        found_tidy="clang-tidy-18"
    fi

    if [[ -n "${found_tidy}" ]]; then
        local tidy_ver
        tidy_ver="$("${found_tidy}" --version 2>/dev/null | awk '!found && match($0, /[0-9]+\.[0-9]+\.[0-9]+/) { print substr($0, RSTART, RLENGTH); found=1 }')"
        if [[ -n "${tidy_ver}" ]] && version_ge "${tidy_ver}" "19.0.0"; then
            mark_pass "${found_tidy} (LLVM ${tidy_ver}, 支持 C23 静态分析)"
        else
            mark_warn "${found_tidy} (${tidy_ver:-未知版本}) 低于 LLVM 19，无法解析 C23 constexpr（第 5 周静态分析需要 clang-tidy-19）"
            add_missing_pkg "clang-tidy-19"
        fi
    else
        mark_warn "未找到 clang-tidy-19（第 5 周静态代码分析实战所需）"
        add_missing_pkg "clang-tidy-19"
    fi

    if command -v valgrind >/dev/null 2>&1; then
        mark_pass "valgrind ($(valgrind --version))"
    else
        mark_warn "未找到 valgrind（可选，ASan/LSan 之外的内存检测补充）"
        add_missing_pkg "valgrind"
    fi

    if command -v readelf >/dev/null 2>&1 && command -v objdump >/dev/null 2>&1 && command -v nm >/dev/null 2>&1; then
        mark_pass "binutils (readelf / objdump / nm) 就绪"
    else
        mark_fail "缺少 binutils ELF 分析工具 (readelf / objdump / nm)"
        add_missing_pkg "binutils"
    fi

    if command -v tmux >/dev/null 2>&1; then
        mark_pass "tmux ($(tmux -V))"
    else
        mark_warn "未找到 tmux 终端复用器"
        add_missing_pkg "tmux"
    fi

    if command -v git >/dev/null 2>&1; then
        mark_pass "git ($(git --version))"
    else
        mark_fail "未找到 git"
        add_missing_pkg "git"
    fi
}

print_summary() {
    print_header "环境自检总结"
    echo -e "  通过: ${C_GREEN}${PASS_COUNT}${C_RESET} | 警告: ${C_YELLOW}${WARN_COUNT}${C_RESET} | 失败: ${C_RED}${FAIL_COUNT}${C_RESET}"

    if [[ "${#MISSING_PKGS[@]}" -gt 0 ]]; then
        echo -e "\n${C_YELLOW}${C_BOLD}建议在 Ubuntu 24.04 中执行以下命令补齐缺失工具:${C_RESET}"
        echo -e "  sudo apt update && sudo apt install -y ${MISSING_PKGS[*]}"
    fi

    if [[ "${FAIL_COUNT}" -gt 0 ]]; then
        echo -e "\n${C_RED}[结论] 核心构建或调试工具存在缺失，请先安装上述依赖后重新运行本脚本。${C_RESET}"
        exit 1
    else
        echo -e "\n${C_GREEN}[结论] Modern C23 Linux 开发环境已就绪，可以进入阶段二实战！${C_RESET}"
        exit 0
    fi
}

main() {
    echo -e "${C_BOLD}${C_BLUE}========================================================${C_RESET}"
    echo -e "${C_BOLD}${C_BLUE}   Linux-Craft Modern C23 开发环境与工具链自检 (v1.0)    ${C_RESET}"
    echo -e "${C_BOLD}${C_BLUE}========================================================${C_RESET}"

    WORK_TMP_DIR="$(mktemp -d)"

    check_os_and_kernel
    check_compilers
    check_build_tools
    check_debug_and_workflow_tools
    print_summary
}

main "$@"

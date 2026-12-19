# Linux-Craft: Linux 原生软件开发工程师系统化实战

> **面向目标**：全面掌握 Linux 系统编程、高并发与网络底层开发，亲手研发单节点、单线程 RESP2 持久化内存 KV 存储 `craft-kv`（支持
> WAL 与主从异步复制）  
> **教学理念**：深度内核理论剖析 + 纯粹 Modern C23 实战代码 + 故障排错演练 + 自动化测试与基准对比  
> **开发环境**：Ubuntu 24.04 LTS (WSL2 / 原生 Linux) + GCC 14+（`gcc-14`；注意 Ubuntu 24.04 默认 `gcc` 13.3 仅支持
> `-std=c2x` 且缺少 `<stdckdint.h>`）或 Clang 19+ + Modern CMake (≥ 3.25) + GDB  
> **语言标准**：全仓库统一以 **Modern C23 (ISO/IEC 9899:2024)** 为唯一基准，优先采用最新标准语法（`nullptr`、`constexpr`、原生
> `bool`/`alignas`/`thread_local`、`auto`/`typeof`、空参 `f()`、`{}` 零初始化、标准属性 `[[nodiscard]]`、定宽枚举
> `enum : uint8_t`、单引号数字分隔符 `'`），直接讲新不讲旧，彻底消除历史语法心智负担。

---

## 一、课程进阶全景与学习看板（32 周全量完结版）

|           梯度           | 阶段与理论手册                                                                               |    周期     | 核心交付物 / 实验项目                                                                                         |    状态    |
|:------------------------:|:---------------------------------------------------------------------------------------------|:-----------:|:--------------------------------------------------------------------------------------------------------------|:----------:|
|    **第一阶：筑基篇**    | [阶段一：Linux 命令行与开发环境](docs/stage01_env/README.md)                                 |  第 1~2 周  | [`labs/lab01_sys_inspect`](labs/lab01_sys_inspect/): 自动化巡检诊断与环境自检脚本                             | **已完成** |
|                          | [阶段二：C 底层心智、Modern C23、ELF 二进制与构建系统](docs/stage02_build/README.md)         |  第 3~6 周  | [`labs/lab02_craft_utils`](labs/lab02_craft_utils/): 模块化通用 C23 工具库（**TDD 留空骨架** + `solutions/`） | **已完成** |
|  **第二阶：内核交互篇**  | [阶段三：Linux 核心系统编程](docs/stage03_sysprog/README.md)                                 | 第 7~11 周  | [`labs/lab03_myshell`](labs/lab03_myshell/): 交互式 Mini-Shell（完整参考实现 + 排错与拓展）                   | **已完成** |
|                          | [阶段四：Linux 内存管理深度剖析](docs/stage04_memory/README.md)                              | 第 12~15 周 | [`labs/lab04_mempool`](labs/lab04_mempool/): 多级 Slab 内存池分配器（完整参考实现 + 排错与拓展）              | **已完成** |
| **第三阶：高并发通信篇** | [阶段五：Linux 多线程并发、C23 原子内存模型与工作窃取线程池](docs/stage05_threads/README.md) | 第 16~20 周 | [`labs/lab05_threadpool`](labs/lab05_threadpool/): Modern C23 无锁工作窃取线程池                              | **已完成** |
|                          | [阶段六：Linux 进程间通信 (IPC)](docs/stage06_ipc/README.md)                                 | 第 21~24 周 | [`labs/lab06_shm_logger`](labs/lab06_shm_logger/): 零拷贝无锁共享内存日志系统                                 | **已完成** |
|                          | [阶段七：高性能网络编程与 epoll](docs/stage07_network/README.md)                             | 第 25~28 周 | [`labs/lab07_reactor_http`](labs/lab07_reactor_http/): 高并发 `EPOLLET` Reactor HTTP/1.1 服务器               | **已完成** |
| **第四阶：工程化实战篇** | [阶段八：高级调试、守护进程与性能调优](docs/stage08_debug_perf/README.md)                    | 第 29~30 周 | [`labs/lab08_daemon_perf`](labs/lab08_daemon_perf/): 守护进程框架 + perf 调优靶场                             | **已完成** |
|                          | [阶段九：终极实战 `craft-kv`](docs/stage09_craft_kv/README.md)                               | 第 31~32 周 | [`projects/craft-kv`](projects/craft-kv/README.md): 单节点、单线程 RESP2 KV 存储（WAL 持久化 + 主从异步复制） | **已完成** |

> **练习模式说明**：**阶段二** 采用 **TDD 留空骨架模式**（`labs/lab02_craft_utils/src/*.c` 初始测试为红，完成后对照
> `solutions/lab02_craft_utils/` 复盘）；**阶段三至阶段九** 采用 **完整参考 walkthrough + 故障排错实验（`debug_exercise.md`）+
> 进阶拓展挑战** 模式。

---

## 二、全仓库 Modern C23 核心规范速查

本项目所有 `.h` / `.c` 均以 `-std=c23 -Wall -Wextra -pedantic` 严格标准编写：

- **空指针与布尔值**：统一使用原生关键字 `nullptr`、`bool`、`true`、`false`（无需额外头文件）。
- **空参数列表**：无参函数统一写作 `int main()`、`void reset()`。
- **常量与静态断言**：头文件及源文件的文件作用域使用 `static constexpr`，函数块作用域使用 `constexpr`，编译期不变量使用单参数
  `static_assert(expr);`。
- **零初始化与定宽枚举**：结构体与数组统一使用 `{}` 零初始化；枚举显式指定底层类型 `enum Status : uint8_t { ... };`。
- **标准属性与对齐**：使用 `[[nodiscard]]`、`[[maybe_unused]]`、`[[fallthrough]]`、`alignas(64)`、`alignof(...)`、
  `thread_local`。
- **字面量与类型推导**：二进制字面量与单引号数字分隔符（如 `0b1010'0101`、`1'000'000`），局部类型推导使用 `auto` 与 `typeof`。

---

## 三、快速上手：环境搭建、全量构建与测试

### 1. 安装 Ubuntu 24.04 C23 开发工具链

```bash
sudo apt update && sudo apt install -y \
    build-essential gcc-14 clang-19 clang-tidy-19 \
    cmake ninja-build gdb valgrind \
    strace pkg-config tmux curl
```

> Ubuntu 24.04 官方 `noble-updates/universe` 源已直接提供 `clang-19` 与 `clang-tidy-19`（供第 5 周静态分析与双编译器交叉验证使用）；
> **切勿**误装无版本号的默认元包 `clang` / `clang-tidy`（它们指向 `18.x`，尚未支持 C23 `constexpr`）。

运行环境自检脚本验证工具链是否就绪：

```bash
./labs/lab01_sys_inspect/env_bootstrap_check.sh
```

### 2. 全量构建所有实验与 `craft-kv`

仓库已提供 [CMakePresets.json](CMakePresets.json) 与 GitHub Actions
流水线 [.github/workflows/ci.yml](.github/workflows/ci.yml)，并支持两个关键构建开关：

- `-DCRAFT_WERROR=ON`：将编译器警告视为错误（CI 默认开启）。
- `-DCRAFT_BENCHMARKS=ON`：单独构建并注册基准测试（如 `lab04_mempool_bench`），避免单元测试被耗时压测拖慢。

```bash
# 推荐：直接使用 CMakePresets.json 配置与构建
# 1) 阶段二 TDD 留空骨架模式（lab02 测试初始为红，逐个写绿）
cmake --preset starter-debug -DCMAKE_C_COMPILER=gcc-14
cmake --build --preset starter-debug -j
ctest --preset starter-debug -R lab02_m1_err --output-on-failure -V

# 2) 官方参考实现模式（全量共 17 个 CTest 用例，含以下集成测试：
#    lab03_myshell_integration_test / lab06_shm_daemon_test /
#    lab07_http_server_test / stage09_craft_kv_integration_test）
cmake --preset solutions-debug -DCRAFT_WERROR=ON
cmake --build --preset solutions-debug -j
ctest --preset solutions-debug --output-on-failure

# 3) 等价的手工命令示例
cmake -B build-sol -G Ninja -DCMAKE_BUILD_TYPE=Debug -DCMAKE_C_COMPILER=gcc-14 \
    -DCRAFT_USE_SOLUTIONS=ON -DCRAFT_WERROR=ON
cmake --build build-sol -j && ctest --test-dir build-sol --output-on-failure

# 4) 如需额外注册并运行性能基准（如 lab04_mempool_bench）
cmake --preset solutions-relwithdebinfo
cmake --build --preset solutions-relwithdebinfo -j
ctest --preset solutions-relwithdebinfo -R lab04_mempool_bench --output-on-failure -V
```

### 3. 开启 Sanitizer 深度自检（ASan+UBSan / TSan）

```bash
# AddressSanitizer + UndefinedBehaviorSanitizer（内存越界、泄漏与未定义行为检测）
cmake --preset solutions-asan -DCRAFT_WERROR=ON
cmake --build --preset solutions-asan -j
ctest --preset solutions-asan --output-on-failure

# 若针对个人 TDD 代码（labs/lab02_craft_utils）运行 ASan+UBSan：
cmake -B build-asan -G Ninja -DCMAKE_C_COMPILER=gcc-14 -DCRAFT_ENABLE_ASAN=ON
cmake --build build-asan -j && ctest --test-dir build-asan -R lab02_ --output-on-failure -V

# ThreadSanitizer（多线程数据竞争检测；Linux 6.6+/WSL2 建议配合 setarch x86_64 -R 兼容 ASLR 映射范围）
cmake --preset solutions-tsan -DCRAFT_WERROR=ON
cmake --build --preset solutions-tsan -j
setarch x86_64 -R ctest --preset solutions-tsan \
    -R "^(lab02_|lab04_|lab05_|lab06_|lab08_|stage09_)" --output-on-failure
```

---

## 四、代码仓库完整结构

```text
linux-craft/
├── CMakeLists.txt                       # 顶层 C23 构建、CRAFT_WERROR/CRAFT_BENCHMARKS 与 CTest 编排
├── CMakePresets.json                    # 预设构建矩阵（starter/solutions/asan/tsan/clang19/relwithdebinfo）
├── .github/workflows/ci.yml             # GitHub Actions CI（ShellCheck、gcc-14/clang-19、ASan/TSan、独立构建）
├── README.md                            # 课程全景看板与总索引
├── docs/                                # 32 周全量深度理论手册（9 个阶段）
│   ├── stage01_env/                     # W01-W02: Linux 体系结构、FHS、文本三剑客与 C23 工具链
│   ├── stage02_build/                   # W03-W06: Modern C23 核心、ELF/链接器与 Modern CMake
│   ├── stage03_sysprog/                 # W07-W11: VFS/文件 I/O、进程、信号、管道与终端作业控制
│   ├── stage04_memory/                  # W12-W15: 虚拟内存、四级页表、ptmalloc2 与 Slab 内存池设计
│   ├── stage05_threads/                 # W16-W20: clone/NPTL、futex、C23 原子内存序与工作窃取调度
│   ├── stage06_ipc/                     # W21-W24: UDS/SCM_RIGHTS、POSIX SHM 与 Vyukov 无锁环形队列
│   ├── stage07_network/                 # W25-W28: TCP 内核状态机、epoll 源码级机制、Reactor 与 HTTP/1.1
│   ├── stage08_debug_perf/              # W29-W30: 守护进程化、GDB/Core Dump、perf 火焰图与 eBPF
│   └── stage09_craft_kv/                # W31-W32: craft-kv 存储引擎、WAL、RESP2 与主从复制架构
├── labs/                                # 阶段独立实战工程与排错手册
│   ├── lab01_sys_inspect/               # 阶段一：系统巡检脚本与 C23 环境自检
│   ├── lab02_craft_utils/               # 阶段二：微实验 exercises/ + TDD 留空骨架（err/str/vec/log/cli）
│   ├── lab03_myshell/                   # 阶段三：myshell（管道、重定向、引号、作业控制）
│   ├── lab04_mempool/                   # 阶段四：craft_mempool（9 级 Slab + 红区哨兵 + mmap 回收）
│   ├── lab05_threadpool/                # 阶段五：craft_threadpool（Chase-Lev 无锁双端队列 + Future）
│   ├── lab06_shm_logger/                # 阶段六：craft_shm_logger（跨进程无锁 MPSC 共享内存日志）
│   ├── lab07_reactor_http/              # 阶段七：reactor_http_server（EPOLLET + sendfile + timerfd）
│   └── lab08_daemon_perf/               # 阶段八：craft_daemon 框架 + perf_arena 调优靶场
├── solutions/                           # 参考实现区（用于完成 TDD 实战后 diff 复盘与基准校验）
│   └── lab02_craft_utils/               # 阶段二参考实现（通过 -DCRAFT_USE_SOLUTIONS=ON 切换构建）
└── projects/
    └── craft-kv/                        # 阶段九：craft-kv-server + craft-kv-cli + 完整测试集
```

---

## 五、32 周分阶段学习导航

### 阶段一：Linux 命令行与开发环境（第 1~2 周）

- 导航总览：[docs/stage01_env/README.md](docs/stage01_env/README.md)
- 第 01 周：[Linux 体系结构、FHS 与内核虚拟文件系统](docs/stage01_env/week01_linux_architecture_and_fhs.md)
- 第 02 周：[重定向管道内核机制、文本三剑客与 C23 开发环境](docs/stage01_env/week02_shell_text_and_dev_env.md)
- 实战与排错：[sys_inspect.sh](labs/lab01_sys_inspect/sys_inspect.sh)（支持 `-o <path>`
  指定报告输出路径） · [env_bootstrap_check.sh](labs/lab01_sys_inspect/env_bootstrap_check.sh) · [debug_exercise.md](labs/lab01_sys_inspect/debug_exercise.md)

### 阶段二：C 底层心智、Modern C23、ELF 二进制与构建系统（第 3~6 周）

- 导航总览：[docs/stage02_build/README.md](docs/stage02_build/README.md)（**先读此页，按“微实验 + TDD 写代码”闭环推进**）
- 第 03
  周（上）：[C 语言底层心智补基——内存、指针、生命周期与多文件模型](docs/stage02_build/week03a_c_fundamentals_bootcamp.md)
  （建议作为进入 C23 前的独立预备周）
- 第 03 周（下）：[Modern C23 核心特性与工程防错](docs/stage02_build/week03_modern_c23_core.md)（对应微实验目录
  `exercises/w03b_modern_c23/`）
- 第 04 周：[GCC 四阶段编译链、ELF 解剖与动静态链接实战](docs/stage02_build/week04_gcc_compilation_and_elf.md)
- 第 05 周：[Modern CMake 工程构建与 Sanitizers 实战猎虫](docs/stage02_build/week05_modern_cmake_and_sanitizers.md)
- 第 06 周：[lab02_craft_utils TDD 实战任务书与排错演练](docs/stage02_build/week06_lab02_design_and_debug.md)
- 实战与对照：[labs/lab02_craft_utils/](labs/lab02_craft_utils/)（微实验 +
  留空骨架） · [solutions/lab02_craft_utils/](solutions/lab02_craft_utils/)
  （参考实现） · [debug_exercise.md](labs/lab02_craft_utils/debug_exercise.md)

### 阶段三：Linux 核心系统编程（第 7~11 周）

- 导航总览：[docs/stage03_sysprog/README.md](docs/stage03_sysprog/README.md)
- 第 07 周：[VFS 三级内核表与非缓冲文件 I/O](docs/stage03_sysprog/week07_vfs_and_file_io.md)
- 第 08 周：[进程生命周期、fork COW 与 execve](docs/stage03_sysprog/week08_process_lifecycle.md)
- 第 09 周：[可靠信号机制、异步安全与终端作业控制](docs/stage03_sysprog/week09_signals_and_job_control.md)
- 第 10 周：[匿名管道、dup2 重定向与多级流水线](docs/stage03_sysprog/week10_pipes_redirection_and_tty.md)
- 第 11 周：[lab03_myshell 交互式 Mini-Shell 实战指南](docs/stage03_sysprog/week11_lab03_myshell_guide.md)
- 实战与排错：[labs/lab03_myshell/](labs/lab03_myshell/) · [debug_exercise.md](labs/lab03_myshell/debug_exercise.md)

### 阶段四：Linux 内存管理深度剖析（第 12~15 周）

- 导航总览：[docs/stage04_memory/README.md](docs/stage04_memory/README.md)
- 第 12 周：[虚拟内存、四级页表、缺页异常与 mmap](docs/stage04_memory/week12_virtual_memory_and_paging.md)
- 第 13 周：[ptmalloc2 分配器内幕、缓存行与伪共享](docs/stage04_memory/week13_allocator_internals.md)
- 第 14 周：[多级 Slab 内存池架构与红区守卫设计](docs/stage04_memory/week14_slab_mempool_design.md)
- 第 15 周：[lab04_mempool 基准压测与排错指南](docs/stage04_memory/week15_lab04_mempool_guide.md)
- 实战与排错：[labs/lab04_mempool/](labs/lab04_mempool/) · [debug_exercise.md](labs/lab04_mempool/debug_exercise.md)

### 阶段五：Linux 多线程并发、C23 原子内存模型与工作窃取线程池（第 16~20 周）

- 导航总览：[docs/stage05_threads/README.md](docs/stage05_threads/README.md)
- 第 16 周：[1:1 内核线程模型、clone 与 C23 TLS](docs/stage05_threads/week16_pthread_and_kernel_clone.md)
- 第 17 周：[futex 内核机制与经典同步原语](docs/stage05_threads/week17_synchronization_primitives.md)
- 第 18 周：[CPU 缓存一致性、C23 原子操作与六种内存序](docs/stage05_threads/week18_c23_atomics_and_memory_order.md)
- 第 19 周：[Chase-Lev 无锁双端队列与工作窃取线程池](docs/stage05_threads/week19_work_stealing_threadpool.md)
- 第 20 周：[lab05_threadpool 实战指南与 TSan 竞态排查](docs/stage05_threads/week20_lab05_threadpool_guide.md)
-
实战与排错：[labs/lab05_threadpool/](labs/lab05_threadpool/) · [debug_exercise.md](labs/lab05_threadpool/debug_exercise.md)

### 阶段六：Linux 进程间通信 (IPC)（第 21~24 周）

- 导航总览：[docs/stage06_ipc/README.md](docs/stage06_ipc/README.md)
- 第 21 周：[Linux IPC 全景、Unix 域套接字与 SCM_RIGHTS](docs/stage06_ipc/week21_ipc_landscape_and_uds.md)
- 第 22 周：[POSIX 共享内存、零拷贝映射与跨进程 ABI](docs/stage06_ipc/week22_posix_shm_and_mmap.md)
- 第 23 周：[Vyukov 无锁有界 MPSC 环形队列原理](docs/stage06_ipc/week23_lockfree_ringbuffer.md)
- 第 24 周：[lab06_shm_logger 跨进程日志系统指南](docs/stage06_ipc/week24_lab06_shm_logger_guide.md)
-
实战与排错：[labs/lab06_shm_logger/](labs/lab06_shm_logger/) · [debug_exercise.md](labs/lab06_shm_logger/debug_exercise.md)

### 阶段七：高性能网络编程与 epoll（第 25~28 周）

- 导航总览：[docs/stage07_network/README.md](docs/stage07_network/README.md)
- 第 25 周：[Socket 接口、TCP 内核状态机与关键参数调优](docs/stage07_network/week25_socket_and_tcp_internals.md)
- 第 26 周：[I/O 多路复用、epoll 内核实现与 timerfd/eventfd](docs/stage07_network/week26_io_multiplexing_and_epoll.md)
- 第 27 周：[Reactor 架构、sendfile 零拷贝与 HTTP/1.1 解析](docs/stage07_network/week27_reactor_and_http11.md)
- 第 28 周：[lab07_reactor_http 高并发压测与调优指南](docs/stage07_network/week28_lab07_reactor_http_guide.md)
-
实战与排错：[labs/lab07_reactor_http/](labs/lab07_reactor_http/) · [debug_exercise.md](labs/lab07_reactor_http/debug_exercise.md)

### 阶段八：高级调试、守护进程与性能调优（第 29~30 周）

- 导航总览：[docs/stage08_debug_perf/README.md](docs/stage08_debug_perf/README.md)
- 第 29 周：[守护进程框架、systemd、GDB 与 Core Dump 尸检](docs/stage08_debug_perf/week29_daemon_and_gdb_coredump.md)
- 第 30 周：[USE/RED 方法论、strace、perf 火焰图与 eBPF](docs/stage08_debug_perf/week30_perf_flamegraph_and_ebpf.md)
-
实战与排错：[labs/lab08_daemon_perf/](labs/lab08_daemon_perf/) · [perf_tuning_report_template.md](labs/lab08_daemon_perf/perf_tuning_report_template.md) · [debug_exercise.md](labs/lab08_daemon_perf/debug_exercise.md)

### 阶段九：终极实战 `craft-kv`（第 31~32 周）

- 导航总览：[docs/stage09_craft_kv/README.md](docs/stage09_craft_kv/README.md)
- 第 31
  周：[craft-kv 架构全景、渐进式 Rehash 引擎与 CRC32 WAL](docs/stage09_craft_kv/week31_architecture_and_storage_engine.md)
- 第 32 周：[RESP2 协议、主从异步复制与压测指南](docs/stage09_craft_kv/week32_replication_cluster_and_benchmark.md)
-
终极工程与排错：[projects/craft-kv/README.md](projects/craft-kv/README.md) · [debug_exercise.md](projects/craft-kv/debug_exercise.md)

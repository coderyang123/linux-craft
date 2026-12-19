# 阶段八（第 29~30 周）：高级 Linux 调试、守护进程化与性能调优

> **阶段定位**：从“代码能跑”迈向“可观测、可诊断、高性能”的系统工程收官训练，为阶段九 `craft-kv`
> 筑牢工程化运维与性能底座（注：本阶段实验为完整参考实现导读 + 故障演练 + 扩展挑战，并非空框架 TDD 起步工程）。  
> **语言与环境基准**：Pure ISO C23 (`-std=c23 -Wall -Wextra -pedantic`) · Ubuntu 24.04 LTS (glibc 2.39) · **GCC 14+** /
> Clang 19+ · GDB · `perf` · `strace` · `bpftrace`（Ubuntu 24.04 默认 `gcc` 13.3 仅支持 `-std=c2x` 且缺少 `<stdckdint.h>`
> ，请使用 `gcc-14`）。

---

## 阶段学习路线图

```
┌──────────────────────────────────────────────────────────────────────────────┐
│                    阶段八：生产级运维、调试与性能调优全景图                     │
├──────────────────────────────────────────────────────────────────────────────┤
│                                                                              │
│  Week 29：守护进程工程化 + GDB 事后尸检与内存排错                               │
│  ├── 经典 Daemon 化：Double-fork / setsid / umask / 重定向 / flock PID 锁     │
│  ├── 现代 systemd 托管：Type=notify / Type=simple / 资源隔离 Unit 编排        │
│  ├── 优雅热重载与退出：SIGHUP / SIGTERM + signalfd / volatile sig_atomic_t    │
│  └── 深度调试体系：Core Dump 尸检 / GDB 硬件观察点 / ASan·TSan vs Valgrind    │
│                                                                              │
│  Week 30：性能工程方法论 + perf 火焰图 + eBPF 零开销观测                        │
│  ├── 诊断方法论：Brendan Gregg USE 方法 + 微服务 RED 方法                      │
│  ├── 系统调用剖析：strace / ltrace 与 Ring 3 <-> Ring 0 切换代价               │
│  ├── 硬件 PMU 与火焰图：perf stat (IPC/Cache Miss) + FlameGraph 深度解读       │
│  └── 现代内核可观测：eBPF 架构原理 + bpftrace 生产级单行诊断命令                │
│                                                                              │
│  配套实战：labs/lab08_daemon_perf                                             │
│  ├── craft_daemon 静态库 + craft_daemon_demo（可复用 C23 守护进程框架）        │
│  ├── perf_arena（缓存局部性 / 64B 伪共享 / 系统调用开销 对比竞技场）            │
│  ├── test_daemon（CTest 自动化单测）+ run_perf_profile.sh（一键剖析脚本）       │
│  └── perf_tuning_report_template.md + debug_exercise.md（3 大排错实战）        │
└──────────────────────────────────────────────────────────────────────────────┘
```

---

## 文档与实验导航

| 模块             | 文件路径                                                                                                                   | 核心内容                                                                                                                              |
|:-----------------|:---------------------------------------------------------------------------------------------------------------------------|:--------------------------------------------------------------------------------------------------------------------------------------|
| **第 29 周理论** | [week29_daemon_and_gdb_coredump.md](week29_daemon_and_gdb_coredump.md)                                                     | 双 `fork` 守护进程原理、`flock` 排他 PID 锁、`systemd` 现代托管、信号安全处理、Core Dump 尸检、GDB 硬件观察点、Sanitizers vs Valgrind |
| **第 30 周理论** | [week30_perf_flamegraph_and_ebpf.md](week30_perf_flamegraph_and_ebpf.md)                                                   | USE/RED 方法论、`strace`/`ltrace`、硬件 PMU (`perf stat`)、CPU 火焰图生成与读图指南、eBPF & `bpftrace` 实战、JVM vs Linux Native 对照 |
| **实验工程**     | [../../labs/lab08_daemon_perf/CMakeLists.txt](../../labs/lab08_daemon_perf/CMakeLists.txt)                                 | `craft_daemon` 库、`craft_daemon_demo`、`perf_arena`（`-fno-omit-frame-pointer`）、`test_daemon`                                      |
| **性能剖析脚本** | [../../labs/lab08_daemon_perf/scripts/run_perf_profile.sh](../../labs/lab08_daemon_perf/scripts/run_perf_profile.sh)       | 一键运行 Naive vs Optimized 对比，自动探测 `perf` / `strace` 并采集性能数据                                                           |
| **调优报告模板** | [../../labs/lab08_daemon_perf/perf_tuning_report_template.md](../../labs/lab08_daemon_perf/perf_tuning_report_template.md) | 性能调优报告模板（基线、PMU、火焰图、Diff、回归对比）                                                                                 |
| **实战排错演练** | [../../labs/lab08_daemon_perf/debug_exercise.md](../../labs/lab08_daemon_perf/debug_exercise.md)                           | Core Dump 排错、缓存行伪共享 >5x 加速验证、`strace -c` 系统调用爆炸观测                                                               |

---

## 核心能力达成标准

完成本阶段学习与实验后，你应当能够独立完成以下生产级任务：

1. **编写零僵尸、防多开、可热重载的 Linux 守护进程**：透彻理解会话（Session）、进程组（Process Group）、控制终端（Controlling
   Terminal）与 `flock` 文件锁生命周期，并能为服务编写规范的 `systemd` Unit 文件。
2. **在无源码复现条件下完成崩溃事后分析（Post-Mortem）**：熟练配置 `core_pattern`，在 GDB 中通过 `bt full`、
   `thread apply all bt`、`frame`、`x/16gx` 还原崩溃瞬间寄存器与内存现场；针对隐蔽内存踩踏善用硬件观察点（`watch`）与
   Sanitizers。
3. **基于证据（而非猜测）做性能优化**：遵循 USE/RED 方法论定位瓶颈，读懂 `perf stat` 的 IPC 与 L1/LLC Cache Miss 指标，熟练生成并解读
   CPU 火焰图，通过缓存分块、`alignas(64)` 消除伪共享与批量缓冲 I/O 获取数量级加速。
4. **运用 `bpftrace` 安全诊断线上服务**：理解 eBPF Verifier 沙箱机制，用近零开销的 `bpftrace` 单行命令实时观测系统调用延迟直方图、Off-CPU
   阻塞与 TCP 重传。

---

## 快速构建与运行实验室

顶层 `CMakeLists.txt` 已默认启用 `labs/lab08_daemon_perf`（产物位于 `build/bin/craft_daemon_demo`、`build/bin/perf_arena`
与 `build/bin/test_daemon`）：

```bash
# 1. 仓库根目录配置并构建 lab08_daemon_perf（开启优化与帧指针保留，便于 perf 采样）
cmake -B build -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo
cmake --build build --target craft_daemon_demo perf_arena test_daemon -j

# 2. 运行守护进程单元测试（PID 锁排他性、释放重入、信号标志位）
ctest --test-dir build -R lab08_daemon_test --output-on-failure

# 3. 前台运行示例守护进程，并在另一终端发送 SIGHUP / SIGTERM 观测热重载与优雅退出
./build/bin/craft_daemon_demo --foreground --pid-file /tmp/craft_demo.pid

# 4. 运行性能调优竞技场（对比 Naive 与 Optimized 三大核心微架构陷阱）
./build/bin/perf_arena --mode=compare --bench=all

# 5. 一键执行完整剖析脚本（自动兼容 WSL2 与原生 Linux 内核）
./labs/lab08_daemon_perf/scripts/run_perf_profile.sh ./build/bin/perf_arena
```

> 若仅需独立构建 `lab08_daemon_perf`，也可在仓库根目录执行
> `cmake -S labs/lab08_daemon_perf -B build-lab08 -DCMAKE_BUILD_TYPE=RelWithDebInfo && cmake --build build-lab08 -j`
> （此时二进制位于 `./build-lab08/`）。

---

**上一阶段**：[阶段七：高性能 Linux 网络编程、epoll 与 Reactor HTTP/1.1 服务器](../stage07_network/README.md) ·
**下一阶段**：[阶段九：综合实战 —— 单节点 RESP2 内存数据库 `craft-kv`](../stage09_craft_kv/README.md)

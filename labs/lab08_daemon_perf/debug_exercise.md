# 阶段八实战排错演练：Core Dump 尸检、缓存行伪共享与系统调用爆炸

> **实验目标**：通过亲手完成 3 个源自真实 Linux 生产环境的深度排错与调优实验，彻底掌握 GDB Core Dump 事后尸检流程、64
> 字节缓存行伪共享量化定位，以及 `strace -c` 系统调用热点剖析。
>
> **编译器提示**：Ubuntu 24.04 默认 `gcc` 为 13.3（仅支持 `-std=c2x` 且缺少 `<stdckdint.h>`），单文件命令统一使用
> `gcc-14 -std=c23`（或 Clang 19+）。

---

## 实验前置准备：构建 `lab08_daemon_perf`

顶层 `CMakeLists.txt` 已默认启用 `labs/lab08_daemon_perf`（产物位于 `./build/bin/perf_arena` 与
`./build/bin/test_daemon`）：

```bash
# 在仓库根目录配置并构建阶段八实验室（RelWithDebInfo 保留完整调试符号与 -O2 优化）
cmake -B build -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo
cmake --build build --target perf_arena craft_daemon_demo test_daemon -j

# 验证守护进程框架单元测试全部通过
ctest --test-dir build -R lab08_daemon_test --output-on-failure
```

> 若采用单实验独立构建（
> `cmake -S labs/lab08_daemon_perf -B build-lab08 -DCMAKE_BUILD_TYPE=RelWithDebInfo && cmake --build build-lab08 -j`
> ），将下方
> `./build/bin/perf_arena` 替换为 `./build-lab08/perf_arena` 即可。

---

## 实验 1：捕获并剖析空指针解引用 Core Dump（GDB 事后尸检实战）

### 场景模拟

生产服务在凌晨偶发 `Segmentation fault (core dumped)`，无法在本地直接复现，运维只带回了崩溃二进制与一个 Core 文件。你需要通过
GDB 精准还原崩溃瞬间的源码行、调用栈与变量现场。

### 演练步骤

1. **编写并编译一个严格 C23 的最小崩溃复现程序**：
   ```bash
   cat <<'EOF' > /tmp/crash_demo.c
   #ifndef _GNU_SOURCE
   #define _GNU_SOURCE
   #endif

   #include <stdint.h>
   #include <stdio.h>

   typedef struct {
       uint64_t request_id;
       const char *client_ip;
       uint32_t *metrics_slot;
   } session_ctx_t;

   static void record_metric(session_ctx_t *ctx) {
       // 缺陷注入：未校验 metrics_slot 是否为 nullptr 即解引用写入！
       *(ctx->metrics_slot) += 1U;
   }

   static void handle_request(uint64_t req_id) {
       session_ctx_t ctx = {
           .request_id = req_id,
           .client_ip = "10.0.42.8",
           .metrics_slot = nullptr,
       };
       record_metric(&ctx);
   }

   int main() {
       printf("Simulating production request...\n");
       handle_request(2026'0801ULL);
       return 0;
   }
   EOF

   gcc-14 -std=c23 -Wall -Wextra -pedantic -g -O0 /tmp/crash_demo.c -o /tmp/crash_demo
   ```

2. **开启当前会话 Core Dump 转储并检查内核 `core_pattern`**：
   ```bash
   ulimit -c unlimited
   cat /proc/sys/kernel/core_pattern
   ```
   > 若输出为管道命令（如 `|/usr/share/apport/apport` 或 `|/usr/lib/systemd/systemd-coredump`），可在实验期间临时改为文件模式，或直接使用
   `coredumpctl gdb` 检索：
   ```bash
   # 可选：临时指定 Core 文件落盘到 /tmp
   echo "/tmp/core.%e.%p" | sudo tee /proc/sys/kernel/core_pattern
   ```

3. **触发段错误生成 Core 文件**：
   ```bash
   /tmp/crash_demo
   # 预期输出：Segmentation fault (core dumped)
   ls -lh /tmp/core.crash_demo.*
   ```

4. **使用 GDB 加载二进制与 Core 文件进行事后尸检**：
   ```bash
   gdb /tmp/crash_demo /tmp/core.crash_demo.*
   ```
   在 `(gdb)` 交互终端中依次执行以下黄金排查指令：
   ```gdb
   (gdb) bt full                  # 1. 查看完整调用栈与每层局部变量
   (gdb) frame 0                  # 2. 锁定崩溃叶帧 record_metric
   (gdb) p *ctx                   # 3. 检查结构体全部字段 -> 发现 metrics_slot = 0x0!
   (gdb) frame 1                  # 4. 向上切至调用者 handle_request，追踪空指针源头
   (gdb) info locals              # 5. 验证 request_id = 20260801, client_ip = "10.0.42.8"
   (gdb) info registers rip rsp   # 6. 查看崩溃指令地址与栈顶指针
   (gdb) x/16gx $rsp              # 7. 以 16 进制 8 字节格式检视栈顶 128 字节内存
   (gdb) quit
   ```

5. **验收标准**：你能够明确指出崩溃指令所在函数（`record_metric`）、故障地址（`0x0` 空指针写）以及传递空指针的调用链（`main` ->
   `handle_request` -> `record_metric`），并清理临时文件 `rm -f /tmp/crash_demo /tmp/crash_demo.c /tmp/core.crash_demo.*`。

---

## 实验 2：运行 `perf_arena` 观测缓存行伪共享（>5x 加速比验证）

### 场景模拟

在多线程统计模块中，4 个工作线程分别维护各自独立的原子计数槽位（彼此逻辑上完全无共享、无互斥锁），但在多核机器上吞吐却慢得离谱。

### 演练步骤

1. **单独运行 False Sharing 对比基准**：
   ```bash
   ./build/bin/perf_arena --mode=compare --bench=false-sharing
   ```
2. **观察输出结果**：
    - `naive` 布局：`sizeof(naive_counter_t) == 8`，4 个 `_Atomic uint64_t` 紧密排列在同一个 **64 字节缓存行**
      内；基准线程使用 `atomic_fetch_add_explicit(..., 1ULL, memory_order_relaxed)` 高频累加（同时通过
      `sysconf(_SC_LEVEL1_DCACHE_LINESIZE)` 探测宿主缓存行大小）。每次某核写入都会触发 MESI 协议 RFO 消息使其他 3 核的 L1
      缓存行失效，产生剧烈的缓存行乒乓弹跳（Cache-Line Ping-Pong）。
    - `optimized` 布局：使用 C23 原生 `alignas(64)` 将每个计数器独占 64 字节缓存行（`sizeof(padded_counter_t) == 64`），4
      个核心各自以 Exclusive/Modified 状态全速本地写入。
    - **预期现象**：在多核 CPU 上可稳定观测到 **5x ~ 25x** 以上的显著加速比，且两种模式最终 `checksum`（`320,000,000`）完全一致！
3. **进阶硬件计数器验证（原生 Linux 或开启 perf 的环境）**：
   > **构建与权限提示**：请使用 `RelWithDebInfo` 构建（`-O0` 的 Debug 构建会严重扭曲基准数据；`run_perf_profile.sh` 会自动探测
   Debug 路径并告警，并先探测硬件 `cycles` PMU 可用性、记录 `perf record` stderr）。若遇权限受限，建议设置
   `sudo sysctl -w kernel.perf_event_paranoid=1`（仅在需要采集内核符号时临时设为 `-1`，**采集完成后请务必恢复**）。
   ```bash
   # 对比缓存失效次数与 IPC 指标变化
   perf stat -e cycles,instructions,cache-misses,L1-dcache-load-misses -- \
     ./build/bin/perf_arena --mode=naive --bench=false-sharing

   perf stat -e cycles,instructions,cache-misses,L1-dcache-load-misses -- \
     ./build/bin/perf_arena --mode=optimized --bench=false-sharing
   ```
   也可以直接运行自动化剖析脚本采集全量对比与火焰图数据（支持传入独立构建路径 `./build-lab08/perf_arena`）：
   ```bash
   ./labs/lab08_daemon_perf/scripts/run_perf_profile.sh ./build/bin/perf_arena
   ```

---

## 实验 3：使用 `strace -c` 观测无缓冲 I/O 的系统调用爆炸

### 场景模拟

某日志组件直接逐字节调用底层 `write(fd, &ch, 1)` 写入数据，在压测时系统 CPU 的 `%sys`（内核态占比）飙升至 80%+，吞吐跌至谷底。

### 演练步骤

1. **使用 `strace -c` 统计 Naive 模式（1 字节无缓冲 `write` 循环）的系统调用画像**：
   ```bash
   strace -c ./build/bin/perf_arena --mode=naive --bench=syscall
   ```
   **预期观测结果**：在 `strace` 汇总表中，`write` 系统调用次数高达 **262,144 次**，占据 99%+ 的系统调用时间！
2. **使用 `strace -c` 统计 Optimized 模式（64 KiB 用户态批量缓冲 `write`）**：
   ```bash
   strace -c ./build/bin/perf_arena --mode=optimized --bench=syscall
   ```
   **预期观测结果**：同样写入 262,144 字节（256 KiB）数据，`write` 系统调用骤降至仅 **4 次**（加上打印终端输出极少次
   `write`）！
3. **脱离 `strace` 运行纯计时对比，量化真实加速比**：
   ```bash
   ./build/bin/perf_arena --mode=compare --bench=syscall
   ```
   观察系统调用次数减少 65,536
   倍后带来的数量级吞吐飞跃，并将三个实验的数据填入 [perf_tuning_report_template.md](perf_tuning_report_template.md)
   完成一份完整的工业级调优报告！

---

## 课后深度思考与自测

1. **守护进程原理**：经典双 `fork` 中，为什么第一次 `fork` + `setsid()` 之后，还必须进行 **第二次 `fork`**？如果不做第二次
   `fork`，在什么边界场景下会引发严重生产故障？

   <details><summary>参考提示 / 答案</summary>

   第一次 `fork()` + `setsid()` 后的子进程是**新会话首进程（Session Leader，PID == SID）**。根据 POSIX/System V 语义，无控制终端的
   Session Leader 一旦意外在未带 `O_NOCTTY` 标志的情况下 `open()` 了某个终端设备（如 `/dev/ttyS0`
   或伪终端），内核就会自动将其重新绑定为控制终端！执行第二次 `fork()` 并让中间进程退出后，真正驻留的孙进程**不再是 Session
   Leader**（PID != SID），内核从机制上永久杜绝了它重新获取控制终端、进而被终端断开 `SIGHUP` 杀死的可能。

   </details>

2. **PID 文件锁竞态**：在 `craft_daemon_acquire_pidfile()` 中，为什么 **绝对不能**在 `open()` 时携带 `O_TRUNC` 标志？而在
   `craft_daemon_release_pidfile()` 中，为什么必须先 `unlink(pid_file)` 再 `flock(LOCK_UN)` / `close()`（且获取端要配合
   `fstat`/`stat` inode 核验）？

   <details><summary>参考提示 / 答案</summary>

    - 如果 `open()` 带上 `O_TRUNC`，当已有合法守护进程正在运行时，新启动的第二个实例在调用 `flock()` 失败退出**之前**
      ，就已经把正在运行实例的 PID 文件内容清空了，导致监控/脚本读不到 PID！正确做法是拿到 `flock(LOCK_EX | LOCK_NB)` 之后再
      `ftruncate(fd, 0)`。
    - 若先 `flock(LOCK_UN)` 再 `unlink()`，在解锁与删除之间的窗口内，新实例可能已创建并锁住同名文件，随后旧实例的
      `unlink()` 会误删新实例的 PID 文件，造成双开。即使持锁先 `unlink()` 再解锁，也存在“新实例先 `open()` 旧 inode、旧实例随后
      `unlink()`”的边界窗口，因此 `labs/lab08_daemon_perf/src/daemon.c` 还在 `flock()` 成功后对比 `fstat(fd)` 与
      `stat(pid_file)` 的设备号/inode 号，不匹配则解锁重试。

   </details>

3. **异步信号安全**：为什么不能在 `SIGTERM`/`SIGHUP` 的信号处理函数里直接调用 `printf` 或 `free`？现代 Linux 服务在
   `epoll` 事件循环中如何用 `signalfd()` 彻底根除异步重入问题？

   <details><summary>参考提示 / 答案</summary>

   `printf`（持有 `stdout` 缓冲锁）与 `free`（持有 glibc 堆分配器 arena 锁）都**不是异步信号安全（Async-Signal-Safe）函数**
   。如果主线程恰好在执行 `malloc`/`printf` 持锁期间被信号异步打断，信号处理函数里再次尝试获取同一把锁，会导致
   **同线程永久自死锁**或破坏内部链表/堆元数据。使用 `signalfd()` 时，先通过 `sigprocmask(SIG_BLOCK, ...)` 阻塞目标信号，再将
   `signalfd` 作为普通非阻塞 `fd` 注册进 `epoll`——信号被转换为同步可读事件 `struct signalfd_siginfo`
   ，在主循环安全上下文中读取处理，彻底消除异步重入风险。

   </details>

4. **微架构性能诊断**：你在 `perf stat` 中看到某计算密集型服务的 **IPC 只有 0.35**，同时 `L1-dcache-load-misses` 高达
   38%。此时盲目增加 CPU 核心数或手写汇编指令有用吗？正确的优化方向是什么？

   <details><summary>参考提示 / 答案</summary>

   **没有用**，甚至可能更糟（内存带宽争抢与伪共享会加剧）。IPC 0.35 + L1d miss 38% 说明当前是典型的 **Memory-Bound /
   缓存失效瓶颈**，CPU 流水线绝大多数周期都在空等主存或跨核一致性同步。正确方向是改善数据布局与访存模式：把链表/AoS
   改为紧凑连续数组/SoA、对大矩阵/遍历引入缓存分块（Cache Blocking）、消除多核共享写字段的伪共享（`alignas(64)`
   ），并配合硬件预取器按行顺序访问。

   </details>

5. **火焰图读图防坑**：同事看着一张 CPU 火焰图说：“你看最右边这个函数是在程序最后阶段执行的，所以它是退出慢的原因。”这句话犯了什么根本性错误？

   <details><summary>参考提示 / 答案</summary>

   **误把火焰图的 X 轴当成了时间轴！** 标准 CPU 火焰图的 X 轴仅表示按函数名**字母顺序排序**聚合后的**采样占比宽度**
   ，与程序执行的先后时间顺序毫无关系；最右边只是函数字母排在后面的热点或调用分支。要定位退出慢或特定时间窗的毛刺，需结合
   `perf script` 时间戳、针对退出阶段的定向采样或 `bpftrace` 按时间/阶段打点观测。

   </details>

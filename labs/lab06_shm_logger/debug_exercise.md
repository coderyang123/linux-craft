# 阶段六实战排错演练：共享内存映射诊断、指针陷阱与背压观测

> **实验目标**：通过亲手复现 3 个高频跨进程共享内存生产故障（`/dev/shm` 残留段阻塞重启、共享内存中误存原始指针导致
> `SIGSEGV`、消费者停滞触发背压与丢弃计数激增），彻底掌握 Linux 共享内存排错与性能观测实战能力。
>
> **编译器提示**：Ubuntu 24.04 默认 `gcc` 为 13.3（仅支持 `-std=c2x` 且缺少 `<stdckdint.h>`），以下单文件命令统一使用
> `gcc-14 -std=c23`（或 Clang 19+）。

---

## 实验 1：观测 `/dev/shm` 页表映射与强杀导致的残留共享内存清理

### 场景模拟

在生产环境中，若日志守护进程遭遇 `kill -9`（`SIGKILL`）或被 OOM Killer 强杀，信号处理函数无法执行，`shm_unlink()` 不会被调用。
`/dev/shm/craft_shm_logger` 将永久残留在 tmpfs 内存中，导致下一次正常启动守护进程失败。

### 演练步骤

1. 先在仓库根目录编译 `lab06_shm_logger` 并启动守护进程（若使用独立构建目录 `build-lab06`，将下方
   `./build/bin/shm_logger_daemon` 与 `build/lib/libcraft_shm_logger.a` 分别替换为 `./build-lab06/shm_logger_daemon` 与
   `build-lab06/libcraft_shm_logger.a`）：
   ```bash
   cmake -B build -G Ninja -DCMAKE_BUILD_TYPE=Debug
   cmake --build build --target shm_logger_daemon craft_shm_logger -j
   ./build/bin/shm_logger_daemon -s /craft_debug_ex1 -o /tmp/craft_ex1.log &
   DAEMON_PID=$!
   ```
2. 实时观测 `/dev/shm` 实体文件与进程虚拟内存映射表：
   ```bash
   ls -lh /dev/shm/craft_debug_ex1
   grep craft_debug_ex1 /proc/${DAEMON_PID}/maps
   ```
   **关键观察点**：
    - 文件大小精确等于 `sizeof(shm_ring_header_t)`（`1'573'120` 字节 ≈ `1.5M`，即 `4*64 + 4096*384`）。
    - `/proc/<PID>/maps` 中的权限位为 **`rw-s`**，其中 **`s`** 表示 `MAP_SHARED`（共享页映射，而非私有 `p`）！
3. 模拟极端异常崩溃（发送不可捕获的 `SIGKILL`）：
   ```bash
   kill -9 ${DAEMON_PID}
   ls -lh /dev/shm/craft_debug_ex1
   ```
   **现象**：进程已死，但 `/dev/shm/craft_debug_ex1` 依然残留！
4. 尝试正常重启守护进程，观察 `O_CREAT | O_EXCL` 的安全拦截：
   ```bash
   ./build/bin/shm_logger_daemon -s /craft_debug_ex1 -o /tmp/craft_ex1.log
   ```
   **预期输出**：报错 `File exists`（`EEXIST`），并提示使用 `--force` 或核查残留段。
5. 确认无存活实例后，通过 `--force` 清理残留段重启，再发送 `SIGTERM` 验证优雅清理：
   ```bash
   ./build/bin/shm_logger_daemon --force -s /craft_debug_ex1 -o /tmp/craft_ex1.log &
   DAEMON_PID=$!
   sleep 1
   kill -TERM ${DAEMON_PID}
   wait ${DAEMON_PID}
   ls -lh /dev/shm/craft_debug_ex1   # 预期：No such file or directory
   ```

---

## 实验 2：为什么在共享内存中存放原始指针会立刻引发跨进程 `SIGSEGV`？

### 场景模拟

在单进程堆内存里习惯把 `const char *msg_ptr` 放进队列结构体，但在跨进程共享内存里这么做是绝对灾难——由于 Linux 开启了
**ASLR（地址空间布局随机化）**，进程 A 和进程 B `mmap()` 同一块物理页返回的虚拟基址几乎必然不同！

### 演练步骤

1. 在临时目录编写并编译下方 C23 最小复现程序 `/tmp/shm_ptr_bug.c`：
   ```c
   #ifndef _GNU_SOURCE
   #define _GNU_SOURCE
   #endif

   #include <fcntl.h>
   #include <stdint.h>
   #include <stdio.h>
   #include <string.h>
   #include <sys/mman.h>
   #include <sys/wait.h>
   #include <unistd.h>

   static constexpr size_t MAP_SIZE = 4'096U;
   static const char SHM_NAME[] = "/craft_ptr_bug_demo";

   typedef struct {
       const char *bad_ptr;   // 错误：存放进程 A 的绝对虚拟地址！
       uint32_t good_offset;  // 正确：存放相对映射基址的字节偏移量！
       char payload[64];
   } shared_demo_t;

   int main() {
       (void)shm_unlink(SHM_NAME);
       auto fd = shm_open(SHM_NAME, O_CREAT | O_EXCL | O_RDWR, 0600);
       if (fd < 0 || ftruncate(fd, (off_t)MAP_SIZE) < 0) {
           perror("shm setup");
           return 1;
       }

       auto base_a = (shared_demo_t *)mmap(
           nullptr, MAP_SIZE, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
       close(fd);

       memcpy(base_a->payload, "Hello via offset!", 18U);
       base_a->bad_ptr = base_a->payload;
       base_a->good_offset = (uint32_t)((uint8_t *)base_a->payload - (uint8_t *)base_a);

       printf("[Parent] base_a=%p bad_ptr=%p good_offset=%u\n",
              (void *)base_a, (const void *)base_a->bad_ptr, base_a->good_offset);
       fflush(stdout);

       auto pid = fork();
       if (pid == 0) {
           // 解除继承的映射并重新 mmap，模拟完全独立进程的不同虚拟地址布局
           munmap(base_a, MAP_SIZE);
           auto cfd = shm_open(SHM_NAME, O_RDWR, 0);
           // 刻意在原 base_a 位置占一块不可访问的 PROT_NONE 匿名页，强制让 base_b 映射到不同虚拟地址（模拟独立进程 ASLR）
           auto dummy = mmap(base_a, MAP_SIZE, PROT_NONE,
                             MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
           auto base_b = (shared_demo_t *)mmap(
               nullptr, MAP_SIZE, PROT_READ | PROT_WRITE, MAP_SHARED, cfd, 0);
           close(cfd);

           printf("[Child ] base_b=%p (dummy=%p)\n", (void *)base_b, dummy);

           // 1. 通过偏移量还原合法虚拟地址 -> 安全成功！
           auto safe_str = (const char *)((uint8_t *)base_b + base_b->good_offset);
           printf("[Child ] Offset read OK: %s\n", safe_str);
           fflush(stdout);

           // 2. 直接解引用父进程写入的绝对指针 -> 指向未映射地址 -> 瞬间 SIGSEGV！
           printf("[Child ] Dereferencing bad_ptr=%p ...\n", (const void *)base_b->bad_ptr);
           fflush(stdout);
           printf("[Child ] Bad read: %s\n", base_b->bad_ptr);
           _exit(0);
       }

       int status = 0;
       waitpid(pid, &status, 0);
       if (WIFSIGNALED(status)) {
           printf("[Parent] Child killed by signal %d (11 = SIGSEGV!)\n", WTERMSIG(status));
       }

       munmap(base_a, MAP_SIZE);
       shm_unlink(SHM_NAME);
       return 0;
   }
   ```
2. 编译并执行观察结果：
   ```bash
   gcc-14 -std=c23 -Wall -Wextra -pedantic /tmp/shm_ptr_bug.c -o /tmp/shm_ptr_bug -lrt
   /tmp/shm_ptr_bug
   ```
   **观察结论**：
    - 使用 `good_offset` 还原出的字符串在子进程新基址 `base_b` 上读取完全正常。
    - 直接解引用父进程写入的 `bad_ptr` 触发页表无效访问，子进程当场收到信号 **11（`SIGSEGV`）** 崩溃！

---

## 实验 3：模拟消费者停滞，观测无锁背压与 `dropped_count` 行为

### 场景模拟

当磁盘 I/O 突发卡顿或守护进程被挂起（`SIGSTOP`）时，4'096 个共享内存槽位会被高速生产者迅速填满。我们需要验证：
**此时生产者绝不会死锁或阻塞卡死，而是毫秒级非阻塞返回并准确累加 `dropped_count`！**

### 演练步骤

1. 终端 1 清理旧日志并启动守护进程（守护进程以 `O_APPEND` 打开日志，避免历史数据影响行数统计）：
   ```bash
   rm -f /tmp/craft_bp.log
   ./build/bin/shm_logger_daemon --force -s /craft_backpressure -o /tmp/craft_bp.log &
   DAEMON_PID=$!
   ```
2. 终端 2 向守护进程发送 **`SIGSTOP`**，冻结消费者模拟极端磁盘卡死：
   ```bash
   kill -STOP ${DAEMON_PID}
   ```
3. 使用下面 C23 小工具 `/tmp/burst_client.c` 向 `/craft_backpressure` 瞬时突发写入 `5'000` 条日志（超出容量 `4'096`）：
   ```c
   #ifndef _GNU_SOURCE
   #define _GNU_SOURCE
   #endif

   #include "shm_logger.h"
   #include <inttypes.h>
   #include <stdio.h>

   int main() {
       auto logger = shm_logger_connect("/craft_backpressure");
       if (logger == nullptr) {
           perror("shm_logger_connect");
           return 1;
       }

       uint32_t ok_count = 0U;
       uint32_t fail_count = 0U;
       constexpr uint32_t burst = 5'000U;
       for (uint32_t i = 0U; i < burst; ++i) {
           if (shm_logger_logf(logger, SHM_LOG_INFO, "burst_seq=%" PRIu32, i)) {
               ++ok_count;
           } else {
               ++fail_count;
           }
       }

       printf("Burst finished WITHOUT blocking! pushed=%" PRIu32 " rejected=%" PRIu32
              " shm_dropped=%" PRIu64 "\n",
              ok_count, fail_count, shm_logger_dropped(logger));

       shm_logger_disconnect(logger);
       return 0;
   }
   ```
   编译并运行：
   ```bash
   gcc-14 -std=c23 -Wall -Wextra -pedantic \
       -Ilabs/lab06_shm_logger/include \
       /tmp/burst_client.c \
       build/lib/libcraft_shm_logger.a \
       -o /tmp/burst_client -lpthread -lrt
   /tmp/burst_client
   ```
   **预期输出**：`pushed=4096 rejected=904 shm_dropped=904`，客户端在 1 毫秒内立刻返回，完全未被冻结的消费者拖死！
4. 发送 **`SIGCONT`** 恢复守护进程，再优雅停止并核对日志行数与统计输出：
   ```bash
   kill -CONT ${DAEMON_PID}
   sleep 1
   kill -TERM ${DAEMON_PID}
   wait ${DAEMON_PID}
   wc -l /tmp/craft_bp.log   # 预期：精确 4096 行完整无损落盘！
   ```

---

## 课后深度思考与自测

1. 在 `shm_ring_open()` 中，为什么在调用 `mmap()` 之前必须先调用 `fstat(fd, &st)` 检查文件类型（`S_ISREG`
   ）与文件大小，并且映射后还要自旋检查
   `atomic_load_explicit(&hdr->ready, memory_order_acquire) == 1U`（且不能调用 `atomic_init()`
   ）？如果不做这些检查，高并发冷启动时会分别发生什么故障？

   <details><summary>参考提示 / 答案</summary>

    - 不检查 `S_ISREG` 与 `st.st_size >= sizeof(shm_ring_header_t)`：若打开的是尚未执行 `ftruncate()` 的 0
      字节（或过小）共享内存文件，虽然 `mmap()` 仍可能成功返回，但首次访存超出实际文件大小时会触发 **`SIGBUS`** 直接杀死客户端进程。
    - 不等待 `ready == 1U`（或在客户端误调 `atomic_init()`）：冷启动时创建方可能尚未初始化完 `magic`/`version`/`capacity`/
      `slot_size`/`header_size`/`msg_max` 及 `4'096` 个槽位的 `sequence = i`，客户端会读到半初始化垃圾数据或误判 ABI
      校验失败；如果在打开端调 `atomic_init()` 则会直接触发数据竞争并覆盖创建方刚发布的状态。

   </details>

2. 观察 `shm_ring_try_push()` 中的三分支判断（`diff = (int64_t)(seq - pos)` 对应的 `diff == 0`、`diff < 0`、`diff > 0`
   ）：如果两个生产者几乎同时读到同一个
   `pos`，其中一个 CAS 成功但**还没来得及写完 payload 并把 `slot->sequence` 改为 `pos + 1`**
   就被操作系统抢占了，另一个生产者接下来会进入哪个分支？它会不会误判队列已满？请一步步推演！

   <details><summary>参考提示 / 答案</summary>

    - 生产者 A 与 B 都读到 `pos = p`、`seq = p`（`diff == 0`）。
    - A 执行 `CAS(&enqueue_pos, &p, p + 1)` 成功，此时 `enqueue_pos` 已变为 `p + 1`，但 A 被抢占，
      `slots[p & mask].sequence` 仍是 `p`。
    - B 执行 `CAS(&enqueue_pos, &p, p + 1)` 必然失败；同时 `atomic_compare_exchange_weak_explicit` 会把 B 的局部 `pos`
      自动更新为最新的 **`p + 1`**（若因伪失败 `pos` 仍为 `p`，则 `seq` 仍等于 `p`，下一轮重走 `diff == 0`）。
    - 下一轮循环 B 访问的是新槽位 `(p + 1) & mask`：若队列未满，该槽位 `sequence` 恰好等于 `p + 1`（`diff == 0`），B
      可立即认领写入，完全不会被 A 阻塞，也**不会误判队列已满**！仅当所有 `C` 个槽位全被占用、B 绕圈回读到尚未发布或尚未消费的旧槽位时，
      `diff < 0` 才会判定队列真满。

   </details>

3. `logger_daemon.c` 在周期 `fsync()` 判断时专门使用了 `CLOCK_MONOTONIC`，而格式化日志时间戳却使用了 `CLOCK_REALTIME`。
   如果两处都误用了 `CLOCK_REALTIME`，当运维同步 NTP 把系统时间回调了 5 分钟，会发生什么生产事故？

   <details><summary>参考提示 / 答案</summary>

   当 `CLOCK_REALTIME` 被回拨 5 分钟后，当前读取的 `now_ms` 会**小于**上一次刷盘记录的 `last_fsync_ms`，导致
   `(now_ms - last_fsync_ms)` 成为负数（或无符号回绕成巨大值取决于类型）：在有符号差值实现中，条件
   `now_ms - last_fsync_ms >= fsync_interval_ms` 在接下来的整整 **5 分钟内永远为假**，守护进程完全停止周期性 `fsync()`
   ，一旦此时掉电将丢失长达 5 分钟的全部日志数据！因此间隔计时必须用单调递增的 `CLOCK_MONOTONIC`，而人类可读墙钟时间才用
   `CLOCK_REALTIME`。

   </details>

4. 在 `shm_ring_header_t` 中，我们不仅把 `enqueue_pos`、`dequeue_pos`、`dropped_count` 用 `alignas(64)` 隔开，还在
   `shm_log_slot_t` 内部将 `sequence` 与 `timestamp_ns` 用 `alignas(64)` 隔开（单槽位 `384` 字节 = 6 条缓存行，总头
   `1'573'120` 字节）。如果去掉 `shm_log_slot_t` 的 `alignas(64)`（使其退化为 280 字节），4
   个生产者进程并发写入相邻槽位时会在 L1 Cache 层发生什么硬件现象？

   <details><summary>参考提示 / 答案</summary>

   发生严重的**伪共享（False Sharing）与缓存行乒乓（Cache-Line Bouncing）**：280 字节不是 64 的整数倍，相邻槽位 `slots[k]`
   的尾部与 `slots[k+1]` 的 `sequence`（甚至 payload）会落入**同一条 64 字节物理缓存行**。此外若 `sequence` 与
   `timestamp_ns` 未隔开，同槽位生产者写 payload 与消费者轮询 `sequence` 也会共享同一缓存行。每当某个核心写入时，MESI
   协议都会广播 RFO 使其他核心持有的该缓存行失效（`Invalid`），引发大量跨核缓存未命中与总线流量，吞吐显著下降。

   </details>

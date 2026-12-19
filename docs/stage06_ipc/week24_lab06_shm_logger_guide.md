# 阶段六（第 24 周）：综合实战指南 — `lab06_shm_logger` 零拷贝无锁共享内存日志系统

> **模块目标**：将第 21~23 周所学融会贯通，端到端剖析并运行跨进程共享内存日志系统 `lab06_shm_logger`，掌握异步落盘架构、64
> KiB 聚合缓冲、日志轮转、信号优雅排空与全链路调试技巧。

---

## 1. 系统端到端架构全景图

`lab06_shm_logger` 将“高并发业务进程写日志”与“磁盘持久化 I/O”彻底解耦到不同进程，架构如下：

```
+----------------------+  +----------------------+  +----------------------+
| 业务进程 1 (PID 101)  |  | 业务进程 2 (PID 102)  |  | 业务进程 N (PID 10N)  |
|  shm_logger_logf()   |  |  shm_logger_logf()   |  |  shm_logger_logf()   |
+----------+-----------+  +----------+-----------+  +----------+-----------+
           |                         |                         |
           |  [热路径: vDSO clock_gettime + 无锁 CAS 入队，0 次磁盘 I/O]
           ▼                         ▼                         ▼
+-----------------------------------------------------------------------------+
|            /dev/shm/craft_shm_logger  (POSIX Shared Memory / tmpfs)         |
|                                                                             |
|  [Header: magic | version | ready]   [enqueue_pos] [dequeue_pos] [dropped]  |
|  [slots[0] .. slots[4095]]  (每个槽位 384B = 6 Cache Lines，总计 1'573'120B ≈ 1.5 MiB)  |
+--------------------------------------+--------------------------------------+
                                       |
                                       |  [单消费者: shm_ring_try_pop 批量排空]
                                       ▼
+-----------------------------------------------------------------------------+
|                    消费者守护进程: shm_logger_daemon                         |
|                                                                             |
|  1. 批量循环 pop 日志 -> localtime_r + snprintf 格式化成人类可读文本行         |
|  2. 写入 64 KiB 用户态聚合缓冲区 (Staging Buffer)                             |
|  3. 缓冲满 / 队列暂空 / 退出信号 -> 合并为单次批量 write() 系统调用             |
|  4. 基于 CLOCK_MONOTONIC 周期性执行 fsync() 刷盘持久化                        |
|  5. 单文件超过轮转阈值 (默认 10 MiB) -> fsync + rename(.1) + 重新 open 新文件  |
|  6. 捕获 SIGINT / SIGTERM -> 停止休眠 -> 排空残余队列 -> 刷盘 -> shm_unlink    |
+--------------------------------------+--------------------------------------+
                                       |
                                       ▼
                        /tmp/craft_shm.log  (及轮转归档 .1)
```

---

## 2. 工程代码结构与核心模块导读

项目位于 [`labs/lab06_shm_logger/`](../../labs/lab06_shm_logger/)：

```
labs/lab06_shm_logger/
├── CMakeLists.txt              # 构建静态库 craft_shm_logger、守护进程与 CTest 集成测试
├── include/
│   ├── shm_ring.h              # Vyukov 有界无锁 MPSC 共享内存布局与核心原语接口
│   └── shm_logger.h            # 业务进程接入端 API (connect/write/logf/disconnect)
├── src/
│   ├── shm_ring.c              # shm_open/ftruncate/fstat/mmap、无锁 push/pop 实现
│   ├── logger_client.c         # 时间戳采集、vsnprintf 格式化与客户端封装
│   └── logger_daemon.c         # 守护进程：信号处理、64 KiB 聚合写、周期 fsync、日志轮转
├── tests/
│   ├── test_shm_logger.c       # FIFO/背压测试 + 绕圈测试 + 4 进程 fork() 8'000 条并发集成测试
│   └── test_shm_daemon.c       # CLI 校验（含 --force 前名验证）+ 守护进程落盘/轮转/控制字符清洗端到端测试
└── debug_exercise.md           # 3 个实战排错演练 + 课后深度自测题（含参考答案）
```

### 2.1 共享内存层（`shm_ring.h` / `shm_ring.c`）

- **ABI 强约束**：所有常量采用 C23 `static constexpr`（容量 `4'096`、消息上限 `256`、缓存行 `64`），使用 `static_assert` 锁死
  `enqueue_pos`（偏移 64）、`dequeue_pos`（偏移 128）、`dropped_count`（偏移 192）、`slots`（偏移 256）、单槽位 `384` 字节
  （`sequence` 在偏移 `0`，`timestamp_ns` 在偏移 `64`，隔离同槽位伪共享）以及头部总大小 **`1'573'120` 字节**。
- **防竞态初始化与名称校验**：`shm_ring_create()` 拒绝非法共享内存名（包括 `"/."` 与 `"/.."`），采用
  `O_CREAT | O_EXCL | O_RDWR`
  防止静默覆盖正在运行的守护进程；先初始化全部 `4'096` 个槽位的 `sequence = i`，最后以 `memory_order_release` 写入
  `hdr->ready = 1U`。
- **防 `SIGBUS` 与完整 ABI 防护**：`shm_ring_open()` 先执行 `fstat()` 并校验 `S_ISREG(st.st_mode)` 且字节数不小于
  `sizeof(shm_ring_header_t)`，映射后**不再调用 `atomic_init()`**（彻底消除冷启动竞态），自旋等待 `ready == 1U` 后校验非回文
  `magic`（兼作端序检查）、`version`、`capacity`、`slot_size`、`header_size` 与 `msg_max` 六项一致。
- **回绕安全差值**：入队与 `shm_ring_pending()` 统一使用 `(int64_t)(seq - pos)` / `(int64_t)(enq - deq)` 有符号差值判断满/空与积压。

### 2.2 生产者客户端层（`shm_logger.h` / `logger_client.c`）

- `shm_logger_connect(shm_name)`：附加到已有共享内存段。
- `shm_logger_write(logger, level, msg, msg_len)`：通过 Linux **vDSO** 用户态快速读取
  `clock_gettime(CLOCK_REALTIME, &ts)` 纳秒级时间戳，记录当前 `getpid()`（**注意**：自 glibc 2.25 起——含 Ubuntu 24.04 的
  glibc 2.39——`getpid()` 不再做用户态缓存，而是真实发起 `SYS_getpid` 系统调用；不像 `clock_gettime()` 走 vDSO！），调用
  `shm_ring_try_push()` 入队。
- `shm_logger_logf(logger, level, fmt, ...)`：使用 `vsnprintf` 在栈上直接完成格式化并写入共享内存， **全程零 `malloc`/
  `free` 堆分配**！

### 2.3 消费落盘守护进程（`logger_daemon.c`）

重点关注以下 6 个工程细节：

1. **64 KiB 用户态聚合缓冲（Staging Buffer）**：单条日志约 80~120 字节，如果每 pop 一条就调一次 `write()`，每秒 50 万条日志会触发
   50 万次系统调用！通过先格式化聚合到 64 KiB 缓冲区再一次性 `write_all()`，可将系统调用次数骤降 **500 倍以上**。
2. **双时钟策略**：
    - 日志文本里的可读日期时间采用 `CLOCK_REALTIME` + 线程安全重入函数 `localtime_r()`。
    - 定期 `fsync()` 的时间间隔统计采用单调递增的 **`CLOCK_MONOTONIC`**，免疫 NTP 校时回拨引发的刷盘停滞！
3. **短写与 `EINTR` 防御**：`write_all()` 循环处理部分写入（Partial Write）与信号中断（`EINTR`），杜绝日志行被拦腰截断。
4. **原地轮转（Log Rotation）与错误检查**：当累计写入字节数达到上限（默认 `10 MiB`，可通过 `-r` 配置）时，按动态构造的轮转路径依次执行：刷空
   Staging Buffer ->
   `fsync()` -> `close()` -> `rename(path, backup_path)`（检查 `fsync`/`rename` 返回值）-> 重新
   `open(O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC)`。
5. **安全校验与控制字符清洗**：守护进程在执行 `--force` 清理前先校验共享内存名合法性（防止误删非法路径）；写入文本日志前将
   `< 0x20` 及 `0x7F` 控制字节替换为空格，防御日志注入/终端转义攻击。
6. **优雅关闭（Graceful Shutdown）**：通过 `sigaction()` 注册 `SIGINT`/`SIGTERM`（不设 `SA_RESTART`，使空闲 `nanosleep`
   立即被唤醒），退出主循环后先彻底排空共享内存中所有尚未消费的日志条目，再刷盘并 `shm_ring_close(ring, true)` 自动清理
   `/dev/shm` 映射。

---

## 3. 构建、运行与自动化测试指南

### 3.1 编译与运行 CTest 集成测试

顶层 `CMakeLists.txt` 已默认包含 `labs/lab06_shm_logger`（产物位于 `build/bin/shm_logger_daemon`、
`build/bin/test_shm_logger` 与 `build/lib/libcraft_shm_logger.a`）：

```bash
# 仓库根目录统一构建与测试
cmake -B build -G Ninja -DCMAKE_BUILD_TYPE=Debug
cmake --build build --target shm_logger_daemon test_shm_logger test_shm_daemon -j

# 运行全套多进程与守护进程集成测试（包含 4 个并发 fork 子进程共 8'000 条消息压测）
ctest --test-dir build -R "lab06_shm_(logger|daemon)_test" --output-on-failure -V
```

> 若仅需独立构建，也可在仓库根目录执行
>
> `cmake -S labs/lab06_shm_logger -B build-lab06 && cmake --build build-lab06 -j && ctest --test-dir build-lab06 --output-on-failure -V`
> （此时可执行文件位于 `./build-lab06/shm_logger_daemon`）。

预期测试输出包含三个通过用例：

- `[PASS] test_single_process_fifo_and_backpressure`（验证 4'096 满载 + 10 条丢弃统计 + 严格 FIFO）
- `[PASS] test_ring_wraparound`（验证多轮绕圈 `sequence` 票据递增无错乱）
- `[PASS] test_multiprocess_mpsc_integrity`（验证 4 进程并发 8'000 条消息零丢失、零重复、零损坏、PID 精确匹配及 `/dev/shm`
  彻底清理）

### 3.2 启动守护进程实战观测

```bash
# 终端 1：启动守护进程（指定共享内存名、输出日志文件、轮转阈值与 fsync 周期）
./build/bin/shm_logger_daemon \
    -s /craft_shm_logger \
    -o /tmp/craft_shm.log \
    -r 1048576 \
    -f 1000

# 终端 2：查看 /dev/shm 中的共享内存实体与进程虚拟内存映射
ls -lh /dev/shm/craft_shm_logger
pidof shm_logger_daemon
grep craft_shm_logger /proc/$(pidof shm_logger_daemon)/maps

# 优雅停止守护进程（触发排空与自动 shm_unlink）
kill -TERM $(pidof shm_logger_daemon)
ls -lh /dev/shm/craft_shm_logger   # 预期：No such file or directory
```

---

## 4. 常用排错工具箱速查

| 观测目标                   | 核心命令                                                                      | 你将看到什么                                                             |
|:---------------------------|:------------------------------------------------------------------------------|:-------------------------------------------------------------------------|
| 检查共享内存实体与大小     | `ls -lh /dev/shm/`                                                            | 看到 `craft_shm_logger` 约 `1.5M`（`1'573'120` 字节）                    |
| 检查共享内存所属页表映射   | `grep shm /proc/<PID>/maps`                                                   | 看到 `rw-s` 权限标记（`s` 代表 `MAP_SHARED`！）及虚拟起止地址            |
| 统计守护进程实际系统调用   | `strace -c -p <DAEMON_PID>`                                                   | 验证海量日志被批量聚合为极少数次 `write()` 与周期 `fsync()`              |
| 验证强制杀进程后的残留故障 | `kill -9 <DAEMON_PID> && ls /dev/shm/`                                        | 残留文件依然存在，重启守护进程会收到 `EEXIST`（需 `--force` 或手动清理） |
| GDB 检视共享内存头原子计数 | `gdb -p <DAEMON_PID>` -> `bt` 并 `frame <N>` 切到 `main` -> `p *ring->header` | 实时查看 `enqueue_pos`、`dequeue_pos`、`dropped_count` 与积压水位        |

> 下一步：立即前往完成 [`labs/lab06_shm_logger/debug_exercise.md`](../../labs/lab06_shm_logger/debug_exercise.md) 中的 3
> 个实战排错演练！

---

## 5. Java/Web 开发者心智转换对照：异步共享内存日志系统

| 架构维度     | Java (Log4j2 AsyncLogger / Logback)                                                                            | Linux Native (`lab06_shm_logger`)                                                                                                                                                                                                                                  |
|:-------------|:---------------------------------------------------------------------------------------------------------------|:-------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------|
| **进程模型** | 应用线程与落盘线程同处一个 JVM；若应用进程 OOM/Crash，内存队列里尚未落盘的最后几千条关键崩溃日志随之灰飞烟灭！ | **业务进程与落盘守护进程物理隔离**：**已经完成 `sequence = pos + 1` 发布**的日志仍安全保留在 `/dev/shm` 中，可由守护进程完整落盘（但需注意：若生产者恰在 CAS `enqueue_pos` 与更新 `sequence` 之间被 `SIGKILL`，消费者会停滞于该未发布槽位，详见第 23 周第 1 节）。 |
| **队列同步** | Disruptor RingBuffer（堆内对象数组）                                                                           | 共享内存 Vyukov 无锁 MPSC RingBuffer（跨进程零拷贝、零堆分配）                                                                                                                                                                                                     |
| **磁盘刷写** | `BufferedOutputStream` + `FileChannel.force()`                                                                 | 64 KiB 预分配（启动时一次性 `calloc`）用户态 Staging Buffer + `write_all()` + 基于 `CLOCK_MONOTONIC` 的定时 `fsync()`                                                                                                                                              |
| **优雅停机** | JVM `Runtime.addShutdownHook()`                                                                                | `sigaction` 拦截 `SIGINT`/`SIGTERM` + `volatile sig_atomic_t` 标志位排空残余队列并 `shm_unlink`                                                                                                                                                                    |

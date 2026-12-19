# 阶段六：Linux 进程间通信（IPC）深度剖析与零拷贝共享内存实战（第 21~24 周）

> **阶段定位**：承接阶段四虚拟内存映射（`mmap`）与阶段五多线程原子同步，从单进程跨入多进程协作领域，彻底打通 Linux
> 内核态与用户态跨进程通信全景，最终研读并验证**零拷贝无锁共享内存日志系统（`lab06_shm_logger`）**（完整参考实现导读 +
> 故障演练 + 扩展挑战，并非空框架 TDD 起步工程）。
> **语言基准**：Pure Modern C23（ISO/IEC 9899:2024，`-std=c23 -Wall -Wextra -pedantic`，Ubuntu 24.04 请使用 `gcc-14` 或
> Clang 19+）。

---

## 学习路线与文档导航

|  周次   | 核心主题                                    | 理论手册                                                             | 关键知识点与内核机制                                                                                                                                                                |
|:-------:|:--------------------------------------------|:---------------------------------------------------------------------|:------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------|
| **W21** | Linux IPC 全景、Unix 域套接字与 `eventfd`   | [week21_ipc_landscape_and_uds.md](week21_ipc_landscape_and_uds.md)   | 7 种 Linux IPC 延迟/吞吐矩阵、`AF_UNIX`（`SOCK_STREAM`/`SOCK_SEQPACKET`）、抽象命名空间、`sendmsg`/`recvmsg` + `SCM_RIGHTS` 跨进程传递文件描述符、`eventfd` 轻量级事件通知          |
| **W22** | POSIX 共享内存与零拷贝物理页映射            | [week22_posix_shm_and_mmap.md](week22_posix_shm_and_mmap.md)         | `/dev/shm` tmpfs 内核支撑、`shm_open` -> `ftruncate` -> `mmap(MAP_SHARED)` 虚拟页到同一物理帧映射、零拷贝 vs 管道双拷贝、生命周期与 `shm_unlink`、跨进程结构体 ABI 安全与偏移量寻址 |
| **W23** | 跨进程无锁环形缓冲区（Vyukov MPSC）         | [week23_lockfree_ringbuffer.md](week23_lockfree_ringbuffer.md)       | Dmitry Vyukov 有界无锁 MPSC Ring Buffer、每槽位 `_Atomic uint64_t sequence` 票据机制、C23 Acquire-Release 内存序证明、`alignas(64)` 消除伪共享（False Sharing）、非阻塞丢弃背压统计 |
| **W24** | 综合实战：`lab06_shm_logger` 架构与调优指南 | [week24_lab06_shm_logger_guide.md](week24_lab06_shm_logger_guide.md) | 多进程 Producer -> `/dev/shm` 无锁 MPSC 队列 -> Consumer Daemon -> 64 KiB 用户态聚合缓冲 + 批量 `write()` + 周期 `fsync()` + 日志轮转、`SIGINT`/`SIGTERM` 优雅排空与排错工具链      |

---

## 阶段六交付物与实验索引

- **实验工程目录**：[`labs/lab06_shm_logger/`](../../labs/lab06_shm_logger/)
    - 构建配置：[`CMakeLists.txt`](../../labs/lab06_shm_logger/CMakeLists.txt)
    - 无锁共享内存环形队列：[`include/shm_ring.h`](../../labs/lab06_shm_logger/include/shm_ring.h)、[
      `src/shm_ring.c`](../../labs/lab06_shm_logger/src/shm_ring.c)
    - 生产者日志客户端：[`include/shm_logger.h`](../../labs/lab06_shm_logger/include/shm_logger.h)、[
      `src/logger_client.c`](../../labs/lab06_shm_logger/src/logger_client.c)
    - 异步落盘消费者守护进程：[`src/logger_daemon.c`](../../labs/lab06_shm_logger/src/logger_daemon.c)
    - 多进程 `fork()` 并发集成测试：[`tests/test_shm_logger.c`](../../labs/lab06_shm_logger/tests/test_shm_logger.c)（
      `lab06_shm_logger_test`）
    - 守护进程端到端与 CLI 校验测试：[`tests/test_shm_daemon.c`](../../labs/lab06_shm_logger/tests/test_shm_daemon.c)（
      `lab06_shm_daemon_test`）
    - 排错实战演练：[`debug_exercise.md`](../../labs/lab06_shm_logger/debug_exercise.md)

---

## 阶段能力验收标准

完成本阶段学习与实验后，你应当能够清晰回答并亲手实现以下内容：

1. 能够根据吞吐量、延迟、消息边界、跨进程句柄共享需求，在 Pipe、FIFO、POSIX MQ、UDS、POSIX SHM、`eventfd`、`memfd_create`
   之间做出精准架构选型。
2. 能够编写基于 `AF_UNIX` + `SCM_RIGHTS` 的跨进程文件描述符传递代码，理解内核如何在目标进程 `fdtable` 中安装指向同一
   `struct file` 的新 FD。
3. 能够手绘两个独立进程通过 MMU 多级页表映射同一块 `/dev/shm` tmpfs 物理内存帧的完整链路，并解释为何共享内存中绝对禁止存放原始虚拟指针。
4. 能够完整推导 Vyukov 有界无锁 MPSC 环形队列中 `enqueue_pos`、`dequeue_pos` 与每槽 `sequence` 的状态机转换及 C23
   Acquire-Release Happens-Before 关系。
5. 能够构建并通过 `lab06_shm_logger` 的 4 进程并发 8'000 条消息无损压测，使用 `/dev/shm`、`/proc/<pid>/maps`、`strace` 与
   GDB 独立诊断共享内存映射与背压问题。

---

**上一阶段**：[阶段五：Linux 多线程并发、C23 原子内存模型与工作窃取线程池](../stage05_threads/README.md) ·
**下一阶段**：[阶段七：高性能 Linux 网络编程、epoll 与 Reactor HTTP/1.1 服务器](../stage07_network/README.md)

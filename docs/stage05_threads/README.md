# 阶段五（第 16~20 周）：Linux 多线程并发、C23 原子内存模型与工作窃取线程池

> **阶段定位**：从单进程系统调用正式迈入多核并发工程领域。深入剖析 Linux 1:1 线程内核实现（`clone` / `task_struct` /
> TLS）、用户态-内核态协同同步机制（`futex` / `pthread`）、硬件缓存一致性与 C23 内存序，最终以纯 **Modern C23** 亲手构建工业级
> **Chase-Lev 工作窃取线程池 (`lab05_threadpool`)**。
>
> **语言与工具链基准**：ISO C23 (`-std=c23 -Wall -Wextra -pedantic`)、GCC 13/14 / Clang 19+、Ubuntu 24.04 (glibc 2.39)
> 、ThreadSanitizer (`-fsanitize=thread`)、GDB、`perf`。

---

## 阶段学习路线图

|     周次     | 核心主题                            | 关键技术与内核机制                                                                                                                | 理论文档                                                                         |
|:------------:|:------------------------------------|:----------------------------------------------------------------------------------------------------------------------------------|:---------------------------------------------------------------------------------|
| **第 16 周** | Linux 线程模型与 `clone()` 内核剖析 | 1:1 线程模型、`task_struct`、TGID vs TID、线程栈与 Guard Page、C23 `thread_local` (`%fs` TLS)、CPU 亲和性                         | [week16_pthread_and_kernel_clone.md](week16_pthread_and_kernel_clone.md)         |
| **第 17 周** | `futex` 与 POSIX 同步原语深潜       | `futex` 快慢路径、`pthread_mutex_t`、`pthread_cond_t` 虚假唤醒、`pthread_rwlock_t`、`pthread_barrier_t`、Coffman 死锁四条件与锁序 | [week17_synchronization_primitives.md](week17_synchronization_primitives.md)     |
| **第 18 周** | CPU 内存架构与 C23 `<stdatomic.h>`  | Store Buffer、Invalidate Queue、MESI、编译器与 CPU 重排、6 种内存序、Acquire-Release 同步证明、CAS 与 ABA/EBR                     | [week18_c23_atomics_and_memory_order.md](week18_c23_atomics_and_memory_order.md) |
| **第 19 周** | 无锁工作窃取线程池架构设计          | 全局队列锁竞争瓶颈、Chase-Lev 双端队列（LIFO 本地 / FIFO 窃取）、`alignas(64)` 伪共享隔离、Dekker 休眠唤醒、`craft_future_t`      | [week19_work_stealing_threadpool.md](week19_work_stealing_threadpool.md)         |
| **第 20 周** | `lab05_threadpool` 实战精讲与调优   | 源码全链路导读、TSan 零竞争验证、ASan/UBSan 检查、`perf` 缓存与锁竞争剖析                                                         | [week20_lab05_threadpool_guide.md](week20_lab05_threadpool_guide.md)             |

---

## 阶段核心交付物（`labs/lab05_threadpool`）

```
labs/lab05_threadpool/
├── CMakeLists.txt           # CMake 静态库 craft_threadpool 与 CTest 集成
├── include/
│   ├── deque.h              # 缓存行隔离的定长 Chase-Lev 无锁工作窃取双端队列接口
│   └── threadpool.h         # 线程池生命周期、任务提交与引用计数 Future/Promise API
├── src/
│   ├── deque.c              # 严格遵循 C23 内存模型与 seq_cst 栅栏的 Chase-Lev 实现
│   └── threadpool.c         # Per-Worker Deque + 全局回退队列 + Dekker 休眠唤醒 + TLS 递归投递
├── tests/
│   └── test_threadpool.c    # 单线程/多窃取者压测、10'000 并行求和、Future、嵌套窃取、优雅停机
└── debug_exercise.md        # TSan 数据竞争、GDB AB-BA 死锁剖析与 alignas(64) 伪共享压测
```

---

## 本阶段验收标准

1. **理论达标**：能够手绘 `clone()` 共享资源拓扑图、`futex` 用户态/内核态切换路径图、Store Buffer / MESI 导致 Store-Load
   重排的时序图，以及 Chase-Lev `pop_bottom` 与 `steal_top` 的并发竞争证明。
2. **代码达标**：`labs/lab05_threadpool` 在 `-std=c23 -Wall -Wextra -pedantic` 下零警告编译通过，全部 6 项测试用例通过。
3. **并发洁净**：使用 `-fsanitize=thread`（TSan）和 `-fsanitize=address,undefined`（ASan + UBSan）运行 `test_threadpool`
   全量测试， **0 数据竞争、0 内存泄漏、0 未定义行为**。
4. **排错达标**：独立完成 [debug_exercise.md](../../labs/lab05_threadpool/debug_exercise.md) 中的 3 项实战演练与 4 道自测题。

---

**上一阶段**：[阶段四：Linux 内存管理深度剖析与高性能 Slab 内存池实战](../stage04_memory/README.md) ·
**下一阶段**：[阶段六：Linux 进程间通信（IPC）深度剖析与零拷贝共享内存实战](../stage06_ipc/README.md)

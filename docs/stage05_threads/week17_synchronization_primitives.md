# 阶段五（第十七周）：`futex` 内核协同机制与 POSIX 同步原语深度剖析

> **模块目标**：揭开 Linux 高性能同步的基石——`futex`（Fast Userspace
> Mutex）用户态快路径与内核等待队列慢路径的协同原理，全面掌握互斥锁、条件变量（虚假唤醒与惊群）、读写锁、屏障的正确范式，理解死锁
> Coffman 四条件与全局锁序法则，厘清有锁与无锁架构的真实工程边界。

---

## 1. Linux 同步机制的灵魂：`futex`（Fast Userspace Mutex）

如果每次加锁和解锁都必须发起一次系统调用陷入内核（Ring 3 -> Ring 0），那么即便完全没有其他线程竞争，一次无冲突加锁也要耗费数百纳秒。

Linux 从内核 2.6 引入了 **`futex`**（Fast Userspace Mutex），将所有同步原语（`pthread_mutex_t`、`pthread_cond_t`、
`pthread_rwlock_t`、`sem_t`、Go 的 `runtime.futexsleep`、C++ 的 `std::mutex`）统一建立在同一个核心思想之上：

> **无竞争时，100% 在用户态通过单条原子指令（CAS）完成，零系统调用；仅当真正发生锁竞争时，才通过 `SYS_futex` 陷入内核挂起当前线程，释放
CPU！**

### 1.1 `futex` 三态状态机与快慢路径全景图

以典型的三态互斥锁状态字 `int32_t state`（`0 = UNLOCKED`，`1 = LOCKED_NO_WAITERS`，`2 = LOCKED_CONTENDED`）为例：

```
                       用户态 (User Space - Ring 3)
  +-------------------------------------------------------------------+
  |  pthread_mutex_lock()                                             |
  |     │                                                             |
  |     ▼                                                             |
  |  [快路径 Fast Path] 原子 CAS(&state, 0 -> 1)                       |
  |     ├── 成功 ──────────────────────────────────► 立即获得锁！(0 syscall)
  |     │                                                             |
  |     └── 失败 (锁已被持有)                                          |
  |            │                                                      |
  |            ▼                                                      |
  |         原子交换 state = 2 (标记存在等待者)                         |
  |            │                                                      |
  |            ▼                                                      |
  |         syscall(SYS_futex, &state, FUTEX_WAIT_PRIVATE, 2, nullptr)|
  +------------│------------------------------------------------------+
               │ 陷入内核 (Ring 3 -> Ring 0)
               ▼
                       内核态 (Kernel Space - Ring 0)
  +-------------------------------------------------------------------+
  |  [慢路径 Slow Path]                                                |
  |  1. 计算 &state 对应的内核 futex_hash_bucket 哈希桶并加桶自旋锁      |
  |  2. 二次校验内核中 *(&state) 是否仍等于 2：                         |
  |     ├── 若已不等于 2（解锁刚刚抢先发生）─► 立即返回 -EAGAIN (防丢唤醒)|
  |     └── 若仍等于 2 ─► 将当前 task_struct 挂入等待队列，置为          |
  |                       TASK_INTERRUPTIBLE，触发 schedule() 让出 CPU  |
  |                                                                   |
  |  ... 直到持锁线程在 pthread_mutex_unlock() 中看到 state == 2，       |
  |      将其置 0 并调用 syscall(SYS_futex, &state, FUTEX_WAKE_PRIVATE, 1)
  |      内核从哈希桶摘下一个等待者重新放回就绪队列！                     |
  +-------------------------------------------------------------------+
```

### 1.2 为什么 `FUTEX_WAIT` 必须传入期望值 `val`？

思考经典竞态：线程 B 看到 `state == 2` 准备进入内核休眠，就在 `syscall` 执行前的一瞬间，线程 A 完成了 `unlock()`（把 `state`
改为 `0` 并调用 `FUTEX_WAKE`——此时内核等待队列里还没有线程 B！）。

`FUTEX_WAIT` 在内核持有哈希桶锁的临界区内原子地再次检查 `*uaddr == val`：

- 发现 `*uaddr` 已经变成 `0`（不等于 `2`），内核 **拒绝将线程 B 挂起**，直接返回 `-EAGAIN`。
- 线程 B 回到用户态重新尝试 CAS 抢锁，彻底杜绝“丢失唤醒（Lost Wakeup）”导致的永久睡眠！

---

## 2. `pthread_mutex_t` 深度解析

### 2.1 互斥锁类型与适用场景

| 属性常量                    | 行为特征                                               | 工程建议                                 |
|:----------------------------|:-------------------------------------------------------|:-----------------------------------------|
| `PTHREAD_MUTEX_NORMAL`      | 默认最快，不检测重入死锁与跨线程解锁                   | 生产环境默认首选                         |
| `PTHREAD_MUTEX_ERRORCHECK`  | 同线程重复加锁返回 `EDEADLK`，非持有者解锁返回 `EPERM` | Debug / 测试构建强烈推荐                 |
| `PTHREAD_MUTEX_RECURSIVE`   | 允许同线程嵌套加锁（维护递归计数）                     | 谨慎使用：往往掩盖架构分层不清的问题     |
| `PTHREAD_MUTEX_ADAPTIVE_NP` | 竞争失败先短时自旋再陷入 `futex`                       | 极短临界区（数十纳秒）下可降低上下文切换 |

### 2.2 优先级反转（Priority Inversion）与优先级继承

在实时线程调度（`SCHED_FIFO` / `SCHED_RR`）场景下，若低优先级线程 L 持有锁，高优先级线程 H 等待该锁，而中优先级线程 M 不断抢占
L 的 CPU，就会导致 H 被无关的 M 无限阻塞。可通过 `pthread_mutexattr_setprotocol(&attr, PTHREAD_PRIO_INHERIT)` 启用内核
PI-Futex，临时将 L 的优先级提升至与 H 相同，直到 L 释放锁。

---

## 3. `pthread_cond_t`：为何 `while (!predicate)` 是铁律

条件变量用于让线程在 **某个共享条件尚未满足时原子地释放互斥锁并休眠**，待生产者改变条件后再将其唤醒。

### 3.1 正确范式（Modern C23）

```c
/* 消费者等待队列非空 */
pthread_mutex_lock(&q->mutex);
while (q->count == 0 && !q->shutdown) {
    pthread_cond_wait(&q->not_empty, &q->mutex);
}
if (q->count > 0) {
    auto item = pop_locked(q);
    pthread_mutex_unlock(&q->mutex);
    process(item);
} else {
    pthread_mutex_unlock(&q->mutex);
}
```

### 3.2 禁止使用 `if (!predicate)` 的两大根本原因

1. **虚假唤醒（Spurious Wakeup）**：
   POSIX 标准明确允许 `pthread_cond_wait()` 在没有任何线程调用 `signal`/`broadcast` 的情况下返回（例如内核信号中断
   `EINTR` 后重启、多核 `futex` 竞争路径上的边界优化）。若用 `if`，线程将在条件根本不成立时直接访问空队列，导致空指针解引用或数组越界！
2. **被窃取的唤醒（Stolen Wakeup / Intercepted Signal）**：
   设想队列从 0 变为 1，生产者调用 `pthread_cond_signal()` 唤醒正在休眠的消费者 C1。在 C1 醒来重新竞争 `q->mutex`
   的短暂窗口内，一个原本就在运行态的消费者 C2 抢先拿到 `q->mutex` 并消费掉了那唯一一个元素。待 C1 最终拿到 `q->mutex` 从
   `pthread_cond_wait()` 返回时，队列 **早已再次变空**！唯有 `while` 循环重检谓词才能保证不变量成立。

### 3.3 `signal` vs `broadcast` 与惊群效应（Thundering Herd）

- `pthread_cond_signal()`：仅唤醒等待队列中的 **一个**线程。当新到达 1 个任务且所有等待线程消费逻辑等价时（例如
  `lab05_threadpool` 提交单个任务唤醒一个休眠 Worker），必须使用 `signal` 避免无谓的惊群效应。
- `pthread_cond_broadcast()`：唤醒 **全部**等待线程。以下场景必须使用 `broadcast`：
    - 状态广播（如 `craft_tp_destroy()` 设置 `shutdown = true`，必须唤醒所有工作线程退出）。
    - 多个等待者等待不同条件，或 `craft_future_t` 多个消费者同时等待同一个异步结果就绪。
- **Unlock-before-signal 优化**：在 `signal` 时，如果唤醒的线程立即去抢同一个尚未释放的 `mutex`，会被立刻再次挂起（称为
  *Wait Morphing* 的代价；现代 glibc `futex_requeue` 对 `broadcast` 已在内核直接将等待队列搬移到 mutex
  队列）。对于局部或生命周期明确受控的条件变量，先改状态、再 `signal`、再 `unlock` 最安全（避免对象在 `unlock` 后被立刻销毁导致对已销毁
  `cond` 调用 `signal` 的 UAF——这正是 `lab05_threadpool` 中 `craft_future_complete()` 选择持锁 `broadcast` 且配合引用计数的原因！）。

---

## 4. 读写锁 `pthread_rwlock_t` 与屏障 `pthread_barrier_t`

### 4.1 读写锁的“写者饥饿”陷阱

`pthread_rwlock_t` 允许多个读者并发进入临界区，而写者独占访问。但 glibc 默认属性 `PTHREAD_RWLOCK_PREFER_READER_NP` 存在隐患：

- 当写者阻塞等待时，新到达的读者仍可插队获取读锁。
- 在高并发读多写少场景下，如果读锁始终不断流， **写者可能被无限期饿死**！

解决方案：显式设置为写者优先：

```c
pthread_rwlockattr_t rwattr = {};
pthread_rwlockattr_init(&rwattr);
pthread_rwlockattr_setkind_np(&rwattr, PTHREAD_RWLOCK_PREFER_WRITER_NONRECURSIVE_NP);
pthread_rwlock_init(&rwlock, &rwattr);
pthread_rwlockattr_destroy(&rwattr);
```

> **性能真相**：在极短临界区（如仅读取一个 8 字节字段）中，`pthread_rwlock_t` 往往 **比普通 `pthread_mutex_t` 更慢**
> ！因为每个读者进入和离开都必须对共享读计数执行原子 RMW，引发所有核心对同一缓存行的剧烈写失效（Cache-Line
> Bouncing）。仅当读操作本身耗时较长（如遍历一棵 B-Tree 或序列化大对象）且读比例远高于写时，读写锁才有正收益。

### 4.2 线程屏障 `pthread_barrier_t`

屏障用于多阶段并行计算（如分阶段矩阵运算、基准测试让所有压测线程“同一瞬间起跑”）：

```c
pthread_barrier_t start_gate = {};
pthread_barrier_init(&start_gate, nullptr, (unsigned int)NUM_THREADS);

/* 每个线程到达此处阻塞，直到第 NUM_THREADS 个线程抵达后全体同时放行 */
int rc = pthread_barrier_wait(&start_gate);
if (rc == PTHREAD_BARRIER_SERIAL_THREAD) {
    /* 保证每一轮恰好只有一个线程收到此返回值，可用于单次阶段汇总 */
}
```

---

## 5. 死锁剖析与工程根治纪律

### 5.1 死锁的四个 Coffman 必要条件

死锁发生 **当且仅当**以下四个条件同时成立：

1. **互斥（Mutual Exclusion）**：资源同一时刻只能被一个线程占有。
2. **占有并等待（Hold and Wait）**：线程持有至少一把锁的同时，又去请求另一把被他人持有的锁。
3. **不可剥夺（No Preemption）**：已获得的锁不能被外部强制抢走，只能由持有者主动释放。
4. **循环等待（Circular Wait）**：存在线程闭环 $T_1 \to T_2 \to \dots \to T_n \to T_1$，每个线程都在等待下一个线程持有的锁。

### 5.2 生产级防死锁三条铁律

1. **严格全局锁序（Lock Hierarchy / Lock Ordering）**：破坏条件 4（循环等待）。为系统中每一把互斥锁赋予固定层级号（Level 1 <
   Level 2 < Level 3），规定任何调用路径只能按层级严格递增顺序加锁；若对同类型两个对象同时加锁（如银行账户转账 `from` ->
   `to`），按指针地址升序 `(uintptr_t)a < (uintptr_t)b` 加锁。
2. **绝不持锁调用外部回调（Never Call User Callbacks Under Lock）**：在调用 `task->fn(task->arg)`
   之前必须释放所有内部互斥锁！否则用户回调如果再次调用 `craft_tp_submit()` 就会引发同线程重入自死锁（在
   `lab05_threadpool` 中，`global_mutex`、`park_mutex`、`future->mutex` 三者从不嵌套，且执行任务前全部释放）。
3. **持锁范围最小化**：将内存分配、日志 I/O、耗时计算移出临界区，仅在临界区内修改共享指针与状态字段。

### 5.3 有锁（Lock-Based）vs 无锁（Lock-Free）工程权衡

| 评估维度         | 基于互斥锁 (`pthread_mutex_t` / `futex`)                            | 基于原子指令的无锁数据结构 (`<stdatomic.h>`)                                |
|:-----------------|:--------------------------------------------------------------------|:----------------------------------------------------------------------------|
| **正确性复杂度** | 低：临界区内呈现串行语义，易于代码评审                              | 极高：需严格证明内存序、ABA 问题与安全内存回收                              |
| **高竞争吞吐**   | 锁持有者若被 OS 调度器抢占，所有等待者陷入队头阻塞（Convoy Effect） | 保证至少一个线程在有限步内推进（系统级进度保证）                            |
| **低竞争延迟**   | 快路径仅 1 次 CAS（~10~20 ns），几乎无开销                          | 单次原子操作 ~5~15 ns，但失败重试在极端冲突下可能消耗大量 CPU               |
| **最佳适用场景** | 95% 的业务逻辑、慢路径休眠唤醒、复杂多字段事务状态                  | 极热点单队列/双端队列（如 Chase-Lev Deque）、无锁计数器、RCU 读多写少路由表 |

---

## 6. Java / Go 开发者心智转换对照：同步原语

| 概念         | Java 视角                                                                              | Go 视角                                                        | Linux Native C23 底层视角                                                                   |
|:-------------|:---------------------------------------------------------------------------------------|:---------------------------------------------------------------|:--------------------------------------------------------------------------------------------|
| **互斥锁**   | `synchronized`（偏向/轻量/重量级锁膨胀）或 `ReentrantLock`（AQS + `LockSupport.park`） | `sync.Mutex`（正常模式 + 饥饿模式 + 休眠调用 `futex`）         | `pthread_mutex_t`：用户态 CAS 快路径 + `SYS_futex(FUTEX_WAIT/WAKE)` 慢路径                  |
| **条件变量** | `Object.wait()/notify()` 或 `Condition.await()/signal()`（同样要求 `while` 循环）      | `sync.Cond`（同样要求 `for !cond { c.Wait() }`）或 `chan` 通信 | `pthread_cond_t` + `pthread_mutex_t`，必须用 `while (!predicate)` 防虚假/窃取唤醒           |
| **读写锁**   | `ReentrantReadWriteLock` / `StampedLock`（乐观读）                                     | `sync.RWMutex`（原生阻止写者饥饿）                             | `pthread_rwlock_t`（需设 `PREFER_WRITER_NONRECURSIVE_NP` 防写者饥饿）                       |
| **死锁诊断** | `jstack <PID>` 自动检测死锁环并打印持锁信息                                            | 运行时仅检测“全部 Goroutine 休眠”型全局死锁                    | `gdb -p <PID>` 执行 `thread apply all bt` 结合 `mutex.__data.__owner` 精确定位持锁 TID 闭环 |

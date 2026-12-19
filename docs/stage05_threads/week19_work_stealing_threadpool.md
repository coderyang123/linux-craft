# 阶段五（第十九周）：工作窃取线程池（Work-Stealing Thread Pool）架构设计

> **模块目标**：透彻剖析传统单队列线程池在多核扩展下的锁竞争与缓存行抖动瓶颈，掌握高性能工作窃取调度器（Chase-Lev
> 无锁双端队列 + 全局回退队列 + Dekker 零丢唤醒机制 + 引用计数 Future/Promise）的完整系统架构与内存序证明。
>
> **前置阶梯**：若尚未完成 Acquire-Release
> 实战练习，建议先完成 [第 18 周 SPSC 过渡微练习](week18_c23_atomics_and_memory_order.md#32-过渡微练习spsc-acquire-release-无锁环形队列衔接第-19-周-chase-lev)
> ，再进入本节 Chase-Lev `seq_cst` 证明。

---

## 1. 为什么传统单队列线程池会在高核数下崩溃？

最朴素的线程池实现是“1 个全局任务队列 + 1 把 `pthread_mutex_t` + N 个工作线程”。在 2~4 核且任务粒度较粗（毫秒级）时表现尚可；一旦进入
16/32/64 核且任务为微秒级细粒度计算（如分治递归、异步 RPC 回调、LSM-Tree 并发查表），全局队列立即成为灾难性瓶颈：

```
  [Submitter] ──┐
  [Worker 0]  ──┼──► [ Global Mutex + Global Queue Head/Tail ] ◄── 全部核心争抢同一缓存行！
  [Worker 1]  ──┤         ▲
  ...           │         └── 1. 互斥锁串行化：N 个核轮流排队进临界区
  [Worker 31] ──┘         └── 2. MESI 缓存行乒乓：head/tail 缓存行在 32 核间疯狂 RFO 失效
                          └── 3. 缓存局部性尽失：刚生成的子任务被毫无亲和性的远端核取走
```

实测表明：在微秒级任务负载下，超过 8 个工作线程后，单队列线程池的总吞吐量不仅不再上升，反而因为锁自旋与 `futex` 上下文切换急剧
**倒退**。

---

## 2. 工作窃取（Work-Stealing）核心架构全景图

为了实现接近线性的多核扩展，现代高性能运行时（Java `ForkJoinPool`、Go GMP 调度器、Rust Tokio / Rayon）不约而同选择了
**Work-Stealing（工作窃取）** 架构——这也是我们 `lab05_threadpool` 的核心架构：

```
  外部提交线程 (External Threads)
       │
       ▼  craft_tp_submit() / craft_tp_submit_future()
  +---------------------------------------------------------------+
  |         Global MPMC Fallback Injector Queue (FIFO)            |
  |        (保护锁: global_mutex；承载外部提交与本地队列溢出)         |
  +---------------------------------------------------------------+
       │ (定期公平轮询: 每 61 次本地任务抽检 1 次，或本地空时拉取)
       ▼
  +-------------------+    +-------------------+    +-------------------+
  |     Worker 0      |    |     Worker 1      |    |     Worker N-1    |
  |  tls_worker_id=0  |    |  tls_worker_id=1  |    | tls_worker_id=N-1 |
  |                   |    |                   |    |                   |
  |  [LIFO 本地热路径]  |    |  [LIFO 本地热路径]  |    |  [LIFO 本地热路径]  |
  |  push_bottom() ◄──┼─┐  |  push_bottom()    |    |  push_bottom()    |
  |  pop_bottom()  ───┼─┘  |  pop_bottom()     |    |  pop_bottom()     |
  |  ┌─────────────┐  |    |  ┌─────────────┐  |    |  ┌─────────────┐  |
  |  │  top  (64B) │◄─┼────┼──┤ steal_top() │  |    |  │  top  (64B) │  |
  |  ├─────────────┤  |    |  ├─────────────┤  |    |  ├─────────────┤  |
  |  │ bottom(64B) │  |    |  │ bottom(64B) │  |    |  │ bottom(64B) │  |
  |  ├─────────────┤  |    |  ├─────────────┤  |    |  ├─────────────┤  |
  |  │buffer[1'024]│  |    |  │buffer[1'024]│  |    |  │buffer[1'024]│  |
  |  └─────────────┘  |    |  └─────────────┘  |    |  └─────────────┘  |
  +-------------------+    +-------------------+    +-------------------+
            ▲                        │
            └──── 空闲线程随机窃取 ───┘
               FIFO steal_top() (无锁 CAS)
```

### 2.1 为什么“本地 LIFO + 窃取 FIFO”是神来之笔？

每个 Worker 独占一个 **Chase-Lev 无锁双端队列（Deque）**，两端采取**不对称策略**：

1. **拥有者端（Bottom）—— LIFO（后进先出）**：
    - **极致缓存局部性**：Worker 刚刚通过递归生成的子任务，其参数和关联内存正热乎地躺在当前核的 L1/L2 缓存中；紧接着从
      `bottom` 立刻 `pop` 出来执行，缓存命中率极高！
    - **无竞争快路径**：绝大多数情况下队列元素大于 1，拥有者执行 `push_bottom()` 和 `pop_bottom()` 根本不会与窃取者争夺同一个索引。
2. **窃取者端（Top）—— FIFO（先进先出）**：
    - **最小化冲突**：窃取者从队列另一端 `top` 动手，与拥有者的 `bottom` 在物理上与缓存行上完全隔离。
    - **窃取最大子树**：在分治递归树中，越早压入队列（越靠近 `top`）的任务粒度越粗（代表整棵尚未展开的大子树）！空闲 Worker 偷走
      1 个 `top` 任务，就能分裂出成百上千个子任务填满自己的本地队列，大幅降低后续窃取频率！
3. **随机起始受害者（Randomized Victim Selection）**：
    - 每个 Worker 维护独立的 `xorshift64` 伪随机数种子，空闲窃取时从随机下标开始环状探测其余兄弟队列，防止所有空闲线程同时涌向
      Worker 0 造成 CAS 惊群。

---

## 3. Chase-Lev 无锁双端队列的内存序严格证明

`labs/lab05_threadpool/include/deque.h` 定义了定长 2 的幂次容量（`1'024`）的无锁环形双端队列：

```c
typedef struct ws_deque {
    alignas(WS_CACHE_LINE_SIZE) _Atomic int64_t top;
    alignas(WS_CACHE_LINE_SIZE) _Atomic int64_t bottom;
    alignas(WS_CACHE_LINE_SIZE) _Atomic ws_item_t buffer[WS_DEQUE_CAPACITY];
} ws_deque_t;

static_assert(alignof(ws_deque_t) == WS_CACHE_LINE_SIZE);
static_assert(sizeof(ws_deque_t) % WS_CACHE_LINE_SIZE == 0);
static_assert(offsetof(ws_deque_t, bottom) - offsetof(ws_deque_t, top) >= WS_CACHE_LINE_SIZE);
static_assert(offsetof(ws_deque_t, buffer) - offsetof(ws_deque_t, bottom) >= WS_CACHE_LINE_SIZE);
```

### 3.1 三个关键工程细节缺一不可

1. **缓存行隔离与过对齐堆分配**：
    - `top`、`bottom` 与 `buffer` 通过 C23 `alignas(64)` 严格隔离在独立的 64 字节缓存行中，拥有者高频改写 `bottom`
      不会使窃取者轮询 `top` 发生伪共享。
    - 由于 `alignof(ws_deque_t) == 64` 大于 `alignof(max_align_t)`（x86-64 为 16），在堆上分配 `ws_deque_t`、
      `craft_worker_t` 与 `craft_threadpool_t` 时，**必须使用 `aligned_alloc(alignof(T), size)`** 而不能使用 `malloc()`！
2. **环形数组元素采用 `_Atomic ws_item_t` 消除回绕期的数据竞争**：
    - 在定长环形队列中，窃取者在执行 CAS 之前会推测性读取 `buffer[t & MASK]`。若此时窃取者恰好被内核抢占，而拥有者飞速绕环
      `1'024` 次覆盖了同一槽位，非原子数组读写会触发真实的数据竞争（UB / TSan 报错）。
    - 将槽位声明为 `_Atomic ws_item_t` 并采用 `memory_order_relaxed` 原子读写，既在硬件上与普通指针指令等速，又保证了 C23
      内存模型下 **100% 无数据竞争**——一旦发生回绕，`top` 必然远大于 `t`，窃取者随后的 CAS 必将失败（返回
      `WS_STEAL_ABORT`），
      绝不会解引用过期指针！
3. **`pop_bottom()` 与 `steal_top()` 间的 `seq_cst` 全内存栅栏（Lê et al. 2013）**：
   考虑队列恰好只剩 **1 个元素**（`top = 0, bottom = 1`），拥有者调用 `pop_bottom()` 与窃取者调用 `steal_top()` 同时发生：

```
        Owner: pop_bottom()                              Thief: steal_top()
  ┌─────────────────────────────────────┐         ┌──────────────────────────────────────┐
  │ 1. bottom = 0  (release)            │         │ A. t = load(top, acquire)    // 0    │
  │ 2. atomic_thread_fence(seq_cst) ◄───┼─────────┼──► B. atomic_thread_fence(seq_cst)   │
  │ 3. t = load(top, relaxed)           │         │ C. b = load(bottom, acquire)         │
  │ 4. 若 t == b (0 == 0):              │         │ D. 若 t < b (0 < 1):                 │
  │      CAS(&top, 0 -> 1, seq_cst)     │         │      CAS(&top, 0 -> 1, seq_cst)      │
  └─────────────────────────────────────┘         └──────────────────────────────────────┘
```

- **若删掉 `seq_cst` 栅栏会发生什么？** 根据 Lê et al. (2013)《Correct and Efficient Work-Stealing for Weak Memory
  Models》的严格反例：
  在仅剩 1 个元素时删掉该栅栏并不会导致“双方误判空队列丢失任务”；真正的灾难出现在**队列中至少有 2 个元素且存在至少 2
  个窃取者（>= 2 elements, >= 2 thieves）**的并发交错下——由于 Owner 的 `1 (store bottom)` 滞留在 Store Buffer 中、
  `3 (load top)` 重排提前读到旧值 `t`，Owner 可能误判队列仍有剩余元素而直接取走槽位 `t`（跳过 CAS），与此同时某窃取者也通过
  `CAS(&top, t -> t + 1)` 抢走了同一槽位，最终导致**同一任务被重复执行两次（duplicate execution）**！
- **有 `seq_cst` 栅栏时的互斥证明**：在 `seq_cst` 全局全序中，栅栏 `2` 与栅栏 `B` 必有先后：
    - 若 `2` 先于 `B`：Thief 的 `C` 必读到 `bottom == 0`，判定 `t >= b` 直接返回 `WS_STEAL_EMPTY`；Owner 独占该元素。
    - 若 `B` 先于 `2`：Thief 尝试 `D` 的原子 CAS (`0 -> 1`)；Owner 的 `3` 若读到 `0` 则同样走 `4` 的原子 CAS (`0 -> 1`)，
      硬件保证两者**有且仅有唯一胜者**；若 Owner 读到 `1`（Thief 已胜出），Owner 恢复 `bottom = 1` 并返回空。
- **为什么 `pop_bottom` 的 `store(bottom, b)` 使用 `memory_order_release` 而非 `relaxed`？**
  如果拥有者连续压入任务 A（`bottom=1`）和任务 B（`bottom=2`），随后弹出 B 将 `bottom` 改回 `1`。若这次回退是 `relaxed`，窃取者以
  `acquire` 读到 `bottom == 1` 时，在 C23 内存模型中无法与最初压入 A 的 `release` 建立同步边！使用 `memory_order_release`
  写入 `b` 可确保之前压入的所有任务载荷均对窃取者严格 Happens-Before。

---

## 4. Park / Unpark 零丢唤醒协议与 ~0% 空闲 CPU

无锁工作窃取队列若在队列为空时死循环空转（Busy Spin），空闲线程池将瞬间打满所有核心 100% CPU。`lab05_threadpool` 采用
**Dekker `seq_cst` 休眠唤醒协议**（与 Go/Tokio/Rayon 原理同源）配合 `pthread_cond_t` 实现空闲时 **~0% CPU 占用**且
**数学可证零丢失唤醒**：

> **实现要点**：提交线程在**推入任务之前**就先执行 `queued_tasks.fetch_add(1, seq_cst)`，避免高速窃取者刚取走任务就将
> `queued_tasks` 递减为短暂负值；同时还以独立缓存行隔离的 `active_submitters` 计数器建立第二组 Dekker `seq_cst` 门控，防止
> `submit*()` 与 `craft_tp_shutdown()` 并发竞态（注意：调用方仍不得在 `craft_tp_destroy()` 释放 `tp` 内存后再调用
> `submit*()`）。

```
        Submitter (发布新任务)                             Worker (无任务准备休眠)
  ┌─────────────────────────────────────┐         ┌──────────────────────────────────────┐
  │ 1. 推入本地 deque 或全局队列          │         │ A. lock(park_mutex)                  │
  │ 2. queued_tasks.fetch_add(1,seq_cst)│         │ B. sleeping_workers.fetch_add(1,     │
  │                                     │         │        memory_order_seq_cst)         │
  │ 3. if (sleeping_workers.load(       │         │ C. while (!shutdown &&               │
  │          seq_cst) > 0):             │         │        queued_tasks.load(seq_cst)<=0)│
  │      lock(park_mutex)               │         │      pthread_cond_wait(work_cond)    │
  │      pthread_cond_signal(work_cond) │         │ D. sleeping_workers.fetch_sub(1,     │
  │      unlock(park_mutex)             │         │        memory_order_seq_cst)         │
  └─────────────────────────────────────┘         │ E. unlock(park_mutex)                │
                                                  └──────────────────────────────────────┘
```

**为什么绝不会发生“任务已入队但所有 Worker 永久沉睡”的丢失唤醒？**
反证：在 `seq_cst` 全局全序中，对比提交者的 `2 -> 3` 与最后一个准备休眠的 Worker 的 `B -> C`：

- 若 `2` 先于 `C`：Worker 在 `C` 必定读到 `queued_tasks >= 1`，**根本不会进入休眠**，直接解锁去取任务！
- 若 `C` 先于 `2`：则必有 `B` 先于 `3`，提交者在 `3` 必定读到 `sleeping_workers >= 1`！提交者去抢 `park_mutex` 时，Worker
  要么已进入 `pthread_cond_wait` 释放了锁（提交者随即精准唤醒它），要么已醒来退出。
- **高负载零开销**：当所有 Worker 都在忙碌时，`sleeping_workers == 0`，提交线程在步骤 `3` 仅执行一次只读原子加载即直接返回，
  **完全不碰 `park_mutex`，零系统调用**！

---

## 5. 引用计数 Future/Promise (`craft_future_t`) 与优雅停机

### 5.1 为什么 `craft_future_t` 必须使用原子引用计数？

考虑以下经典生命周期竞态：

1. Worker 执行完任务，在 `craft_future_complete()` 中写入结果并调用 `pthread_cond_broadcast(&fut->cond)`。
2. 就在 Worker 尚未执行 `pthread_mutex_unlock(&fut->mutex)` 时，主线程从 `craft_future_get()` 返回（或提前决定不再关心结果），立即调用
   `craft_future_destroy(fut)` 释放了 `fut`！
3. Worker 紧接着对已释放的内存执行解锁 -> **Use-After-Free 崩溃**！

`lab05_threadpool` 的解法与现代工业标准完全一致：

- 创建 `craft_future_t` 时将 `_Atomic uint32_t ref_count` 初始化为 **`2`**（调用方持 1 份，任务节点持 1 份）。
- Worker 在解锁 `fut->mutex` 之后释放自身引用；调用方在 `craft_future_destroy()` 中释放自身引用。
- 谁将 `ref_count` 通过 `atomic_fetch_sub_explicit(&fut->ref_count, 1, memory_order_acq_rel)` 从 `1` 减到 `0`，就由谁销毁
  `cond`/`mutex` 并 `free(fut)`。即使调用方在任务完成前提前调用 `craft_future_destroy()`，也绝无 UAF 且绝无内存泄漏！

### 5.2 优雅停机（Graceful Shutdown）与 `craft_tp_wait_idle()`

- `inflight_tasks` 追踪所有**已受理但尚未执行完毕**的任务总数（包含排队中与正在执行中；父任务在自身完成前就递增子任务的
  `inflight_tasks`，因此不会提前归零）。
- `craft_tp_shutdown()`（可单独提前调用）与 `craft_tp_destroy()` 的停机流程：
    1. 将 `accepting` 置为 `false`（拒绝新的外部提交，但仍允许运行中的 Worker 提交完成当前计算所需的嵌套子任务）。
    2. 通过 Dekker `seq_cst` 门控等待所有正在进行外部提交的线程退出 `active_submitters == 0`（防止在途提交与排空竞态）。
    3. 调用 `craft_tp_wait_idle()` 等待所有在途任务与嵌套子任务彻底排空（`inflight_tasks == 0`）。
    4. 持 `park_mutex` 置 `shutdown = true` 并调用 `pthread_cond_broadcast(&work_cond)` 唤醒所有休眠 Worker。
    5. `craft_tp_destroy()` 逐个 `pthread_join()` 回收全部工作线程，销毁全部同步原语与对齐内存（调用方必须确保没有线程在
       `destroy()` 释放 `tp` 后再调用 `submit*()`）。

---

## 6. Java / Go 开发者心智转换对照：工作窃取调度器

| 架构组件         | Java `ForkJoinPool`                                      | Go GMP 调度器                                            | `lab05_threadpool` (Modern C23)                                          |
|:-----------------|:---------------------------------------------------------|:---------------------------------------------------------|:-------------------------------------------------------------------------|
| **本地队列**     | `WorkQueue`（数组双端队列，支持 LIFO / FIFO 模式）       | 每个 `P` 的 `runq[256]` 无锁环形队列 + `runnext` 槽      | 每个 Worker 独占 `ws_deque_t`（`1'024` 定长 Chase-Lev 无锁双端队列）     |
| **全局回退队列** | 外部提交槽（Submission Queues，按线程哈希分散）          | `sched.runq` 全局运行队列（每 61 个 tick 公平抽检 1 次） | `global_head/tail` MPMC 队列（每 `61` 次本地执行公平抽检 1 次）          |
| **递归身份识别** | `Thread.currentThread() instanceof ForkJoinWorkerThread` | 运行时直接从 `%fs` 读取当前 `g -> m -> p`                | C23 `static thread_local` 保存 `tls_worker_pool` 与 `tls_worker_id`      |
| **异步结果抽象** | `ForkJoinTask<V>` / `CompletableFuture<V>`               | 带缓冲单元素 `chan Result`                               | 引用计数 `craft_future_t`（`craft_future_get` / `craft_future_destroy`） |
| **空闲节电机制** | `LockSupport.park()` + 64 位 ctl 计数器状态机            | `futex` 休眠 `M` + `nmspinning` 自旋窃取限制             | Dekker `seq_cst` 计数 + `pthread_cond_wait(&work_cond)`                  |

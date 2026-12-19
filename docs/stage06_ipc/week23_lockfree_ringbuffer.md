# 阶段六（第 23 周）：跨进程无锁环形缓冲区（Vyukov 有界 MPSC Ring Buffer）深度剖析

> **模块目标**：彻底掌握经典的 **Dmitry Vyukov 有界无锁 MPSC 环形队列**原理、每槽位 `sequence` 票据状态机、C23
> Acquire-Release 内存屏障证明，以及 `alignas(64)` 缓存行隔离消除伪共享的工程实践，同时客观认识其在生产者 `SIGKILL`
> 崩溃下的边界限制。

---

## 1. 为什么跨进程共享内存应尽量避开互斥锁？

把 `pthread_mutex_t`（配置 `PTHREAD_PROCESS_SHARED`）直接放进共享内存看似简单，但在高吞吐、多进程日志系统中存在三大硬伤：

1. **进程崩溃导致永久死锁**：若某业务进程在持有共享内存互斥锁期间被 OOM Killer 或 `kill -9` 强杀，锁永远不会被释放！除非额外启用重量级的
   `PTHREAD_MUTEX_ROBUST` 并实现复杂的状态修复协议，否则全机所有业务进程将瞬间卡死。
2. **高并发锁竞争引发 `futex` 陷入内核**：多核高并发写日志时，互斥锁退化为 `futex(FUTEX_WAIT / FUTEX_WAKE)`
   系统调用与线程上下文切换，彻底葬送共享内存的纳秒级优势。
3. **优先级反转与尾延迟抖动**：低优先级生产者持锁被调度器抢占，导致所有高优先级业务进程被迫排队等待。

**常用方案及其真实边界**：在正常运行的跨进程日志热路径中，**无锁（Lock-Free）有界 MPSC（Multi-Producer
Single-Consumer）环形队列**
消除了 `futex` 阻塞与锁竞争；**但必须诚实指出：纯 Vyukov MPSC 并不是针对 `SIGKILL` 的“防崩溃终极解法”！**
如果某个生产者进程恰巧在 `CAS(&enqueue_pos, pos -> pos + 1)` 成功之后、**执行 `store(&slot->sequence, pos + 1, release)`
之前**被
`kill -9` 或 OOM Killer 强杀，该槽位的 `sequence` 将永远停留在 `pos`，导致单消费者在该票号处**永久停滞（stalled
head-of-line）**，后续绕圈的生产者也会最终填满队列开始丢弃。
生产环境中若需容忍生产者任意时刻硬崩溃，通常需叠加额外工程机制：

- **每生产者独立 SPSC 队列**（崩溃仅影响单一进程分片，互不阻塞）。
- **租约 / 心跳与槽位超时跳过**（记录写入者 PID/纪元与启动时间，守护进程检测到 PID 死亡或超时后标记该槽为“毒槽”并推进游标）。

---

## 2. 为什么朴素的 `head` / `tail` 环形队列在多生产者场景下会彻底崩坏？

单生产者单消费者（SPSC）队列只需要两个原子游标 `head` 和 `tail` 即可无锁运行。但一旦有 **2 个及以上生产者并发写入**，朴素
`head`/`tail` 立即失效：

```
错误示范（朴素原子 fetch_add head，无槽位状态位）：
  1. 生产者 A 执行 pos_a = atomic_fetch_add(&head, 1) -> 拿到 slot[0]，此时 head = 1
  2. 生产者 A 刚拿到下标，突然被操作系统抢占（尚未写入 slot[0] 数据！）
  3. 生产者 B 执行 pos_b = atomic_fetch_add(&head, 1) -> 拿到 slot[1]，此时 head = 2
  4. 生产者 B 飞速写完 slot[1] 数据
  5. 消费者检查 head(2) > tail(0) -> 误以为 slot[0] 和 slot[1] 都已就绪！
     ──> 消费者读出了 slot[0] 中残缺的脏数据 / 未初始化垃圾！ 💥
```

**根本症结**：全局 `enqueue_pos` 推进仅表示“槽位已被 **认领（Claimed）**”，绝不等于“数据已被 **写完发布（Published）**”！

---

## 3. Vyukov 有界无锁 MPSC 核心设计：每槽位独立 `sequence` 票据

俄罗斯并发大师 Dmitry Vyukov 给出了极其优雅的解答： **让环形数组中的每一个槽位（Slot）都自带一个
`_Atomic uint64_t sequence` 票据号！**

假设队列容量为 $C$（必须为 2 的幂，例如 `4'096`，以便用位运算 `pos & (C - 1)` 代替昂贵的整数取模 `%`）。

### 3.1 初始状态与票据不变量（Invariant）

初始化时：

- `enqueue_pos = 0`（单调递增的全局入队票号，永不回绕取模）
- `dequeue_pos = 0`（单调递增的全局出队票号，永不回绕取模）
- 对于每个槽位 `i`（`0 <= i < C`）：`slots[i].sequence = i`

对于任意票号 `pos`，它映射到的物理槽位是 `slot = &slots[pos & (C - 1)]`。该槽位的 `sequence` 严格遵循如下
**四态轮回状态机**：

```
                   +----------------------------------------------------------+
                   |              槽位 slots[i] (第 k 轮，票号 pos = k*C + i)    |
                   +----------------------------------------------------------+
                   |                                                          |
  [状态 1: 空闲可写]  sequence == pos                                           |
                   |   └─ 生产者通过 CAS(enqueue_pos: pos -> pos + 1) 独占认领   |
                   ▼                                                          |
  [状态 2: 写入中]    enqueue_pos 已变为 pos + 1，但 sequence 仍 == pos           |
                   |   ├─ 消费者看到 sequence != pos + 1 -> 安全等待，绝不读脏数据！|
                   |   ├─ 生产者自由拷贝 payload (timestamp, pid, level, msg)    |
                   |   └─ 写完后 atomic_store(sequence, pos + 1, release)      |
                   ▼                                                          |
  [状态 3: 就绪可读]  sequence == pos + 1                                       |
                   |   ├─ 其他绕圈赶来的生产者看到 sequence < pos + C -> 判定满！ |
                   |   ├─ 单消费者 acquire 读取 sequence == pos + 1 -> 安全消费！ |
                   |   └─ 读完拷贝到用户态后:                                    |
                   |        dequeue_pos = pos + 1                             |
                   |        atomic_store(sequence, pos + C, release)          |
                   ▼                                                          |
  [状态 4: 回收就绪]  sequence == pos + C  (即下一轮的新票号 pos' !)  ------------+
```

### 3.2 图解多生产者乱序完成时的严格顺序保障

设容量 $C = 4$，初始 `enqueue_pos = 0`, `dequeue_pos = 0`, `slots[].sequence = [0, 1, 2, 3]`：

```
时刻 T1: 生产者 A 与 B 同时 CAS 认领槽位
  A 赢得 pos = 0 (slots[0])，B 赢得 pos = 1 (slots[1])，全局 enqueue_pos = 2
  slots[].sequence = [ 0,   1,   2,   3 ]
                       ▲    ▲
                 A 写入中  B 写入中

时刻 T2: B 抢先写完并发布 slots[1].sequence = 1 + 1 = 2；A 仍被抢占未写完
  slots[].sequence = [ 0,   2,   2,   3 ]
                       ▲    ▲
                   未发布  已发布
  此时消费者检查 dequeue_pos = 0 -> 查看 slots[0].sequence:
    读到 0 != (0 + 1) -> 返回 false（绝不越过未写完的 slot[0]！）

时刻 T3: A 恢复执行，写完数据并发布 slots[0].sequence = 0 + 1 = 1
  slots[].sequence = [ 1,   2,   2,   3 ]
  消费者检查 dequeue_pos = 0 -> slots[0].sequence == 1 -> 成功消费 slot[0]！
    -> dequeue_pos 推进至 1，回收 slots[0].sequence = 0 + 4 = 4
  消费者紧接着检查 dequeue_pos = 1 -> slots[1].sequence == 2 -> 成功消费 slot[1]！
    -> dequeue_pos 推进至 2，回收 slots[1].sequence = 1 + 4 = 5

时刻 T4: 队列状态（已空，前两槽准备好迎接下一轮票号 4 和 5）
  enqueue_pos = 2, dequeue_pos = 2
  slots[].sequence = [ 4,   5,   2,   3 ]
```

### 3.3 队列判满的严格数学证明

当某生产者读取当前 `pos = enqueue_pos` 并检查 `seq = slots[pos & mask].sequence` 时，计算**回绕安全差值**
`int64_t diff = (int64_t)(seq - pos);`（避免直接比较无符号 `seq < pos` 在极长运行周期回绕后出错），存在且仅存在三种情况：

1. **`diff == 0`（即 `seq == pos`）**：该槽位正好等待本轮票号 `pos` 写入 -> 立即执行 `CAS(&enqueue_pos, &pos, pos + 1)`
   争抢认领。若 CAS 失败，
   `pos` 自动被更新为最新的 `enqueue_pos`，直接进入下一轮循环。
2. **`diff < 0`（等价于未回绕时的 `seq < pos`）**：该槽位上还停留在上一轮的票号（`pos - C` 正在写入中，或 `pos - C + 1`
   尚未被消费者读走）。且因为
   `enqueue_pos` 只有在槽位 `sequence >= ticket` 后才会推进，若 `diff < 0` 则 `pos` **不可能过时**，队列**严格已满**！
   生产者原子递增 `dropped_count` 并立即非阻塞返回 `false`。
3. **`diff > 0`（即 `seq > pos`）**：说明其他生产者早已抢走 `pos` 并推进发布了后续票号，当前局部 `pos` 已经过时 -> 重新读取
   `enqueue_pos`
   重试。

---

## 4. C23 `<stdatomic.h>` 内存序（Acquire-Release）严谨证明

在弱内存序架构（如 ARM64）或编译器指令重排下，若全部使用 `memory_order_relaxed`，CPU 可能会把 `slot->sequence = pos + 1` 重排到
`memcpy(slot->msg, ...)` 之前，导致消费者读到半成品！反之，全部使用 `memory_order_seq_cst` 会在热路径引入不必要的全内存栅栏（
`mfence`/`dmb ish`）。

Vyukov 环形队列只需要精准的 **Acquire-Release 配对** 即可建立完备的 **Happens-Before** 偏序链：

```
生产者 (Producer)                                消费者 (Consumer)
=================                                =================
1. seq = load(&slot->sequence, acquire)  <----+  (同步自上一轮消费者的 release 回收，
   [确保上一轮消费者已彻底读完旧数据]            |   防止新写入覆盖旧读取！)
                                              |
2. CAS(&enqueue_pos, pos -> pos+1, relaxed)   |
   [仅仲裁票号归属，不携带载荷依赖]               |
                                              |
3. 写入 slot->timestamp_ns / pid / msg        |
   (普通非原子写)                              |
                                              |
4. store(&slot->sequence, pos+1, release) ----+---> 5. seq = load(&slot->sequence, acquire)
   [Release 屏障：保证第 3 步所有载荷写           |      [Acquire 屏障：保证第 6 步读必然看到
    全部对消费者可见！]                           |       第 3 步全部完整写入！]
                                              |
                                              |     6. 读取 slot->timestamp_ns / pid / msg
                                              |        (普通非原子读)
                                              |
                                              +---- 7. store(&slot->sequence, pos+C, release)
                                                       [Release 屏障：保证第 6 步读取全部完成
                                                        后再把槽位交还下一轮生产者！]
```

**两条跨进程 Happens-Before 闭环**：

- **发布闭环**：`写入载荷 (3)` $\xrightarrow{\text{sequenced-before}}$
  `release(seq = pos+1) (4)` $\xrightarrow{\text{synchronizes-with}}$
  `acquire(seq == pos+1) (5)` $\xrightarrow{\text{sequenced-before}}$ `读取载荷 (6)`。
- **回收闭环**：`读取载荷 (6)` $\xrightarrow{\text{sequenced-before}}$
  `release(seq = pos+C) (7)` $\xrightarrow{\text{synchronizes-with}}$
  `acquire(seq == pos') (1)` $\xrightarrow{\text{sequenced-before}}$ `覆盖载荷 (3')`。

---

## 5. 硬件微架构杀手：伪共享（False Sharing）与 `alignas(64)` 隔离

现代 x86-64 / ARM64 CPU 以 **64 字节缓存行（Cache Line）** 为最小单位在各核 L1 Cache 之间同步。

如果把 `enqueue_pos`、`dequeue_pos`、`dropped_count` 紧挨着放在同一个 64 字节缓存行中：

- 核心 0（生产者）修改 `enqueue_pos` -> 通过 MESI 协议向全总线广播 **Invalidate**，迫使核心 1（消费者）的整条 64 字节缓存行失效！
- 紧接着核心 1 读取 `dequeue_pos` 遭遇 **L1 Cache Miss**，不得不跨核心重新拉取整条缓存行，吞吐暴跌 **5x ~ 10x**！

```
糟糕布局（未对齐，全部挤在 Cache Line 0）：
+-------------------------------------------------------------------+
| [enqueue_pos 8B][dequeue_pos 8B][dropped_count 8B][slots[0] ...] |  <-- 多核疯狂乒乓失效！
+-------------------------------------------------------------------+

参考级布局（C23 alignas(64) 彻底隔离）：
Cache Line 0 [0..63]:    [magic | version | capacity | slot_size | ready | header_size | msg_max | pad]  (只读冷数据)
Cache Line 1 [64..127]:  [enqueue_pos  (8B)] [56B padding]                          (生产者热写)
Cache Line 2 [128..191]: [dequeue_pos  (8B)] [56B padding]                          (消费者热写)
Cache Line 3 [192..255]: [dropped_count(8B)] [56B padding]                          (满载背压统计)
Cache Line 4+ [256..]:   slots[0] (384B = 6*64B) | slots[1] (384B = 6*64B) | ...    (sequence 与 payload 再隔离)
```

注意：**槽位结构体 `shm_log_slot_t` 不仅自身按 `alignas(64)` 对齐，还将 `timestamp_ns` 也放在 `alignas(64)` 的新缓存行（偏移
`64`）上**，使单槽总大小达到 `384` 字节（恰好 6 条缓存行），总头部
`sizeof(shm_ring_header_t) == 4*64 + 4096*384 == 1'573'120` 字节！这样不仅相邻槽位零伪共享，连**同一个槽位内的 `sequence`
票据与载荷字段之间**也彻底避免了伪共享！

---

## 6. Pure Modern C23 核心实现代码精读

```c
// 关键常量与槽位结构体（节选自 labs/lab06_shm_logger/include/shm_ring.h）
static constexpr uint32_t SHM_RING_CAPACITY = 4'096U;
static constexpr uint32_t SHM_RING_MASK = SHM_RING_CAPACITY - 1U;
static constexpr size_t SHM_CACHE_LINE_SIZE = 64U;
static constexpr size_t SHM_LOG_MSG_MAX = 256U;

typedef struct {
    alignas(SHM_CACHE_LINE_SIZE) _Atomic uint64_t sequence;
    /* 将 payload 与 sequence 隔离在不同缓存行，消除同槽位伪共享 */
    alignas(SHM_CACHE_LINE_SIZE) uint64_t timestamp_ns;
    int32_t pid;
    uint8_t level;
    uint8_t reserved;
    uint16_t msg_len;
    char msg[SHM_LOG_MSG_MAX];
} shm_log_slot_t;

static_assert(alignof(shm_log_slot_t) == SHM_CACHE_LINE_SIZE);
static_assert(sizeof(shm_log_slot_t) == 384U);
static_assert(sizeof(shm_log_slot_t) % SHM_CACHE_LINE_SIZE == 0U);
static_assert(offsetof(shm_log_slot_t, sequence) == 0U);
static_assert(offsetof(shm_log_slot_t, timestamp_ns) == SHM_CACHE_LINE_SIZE);
```

### 生产者入队（非阻塞、背压丢弃统计）

```c
[[nodiscard]] bool shm_ring_try_push(shm_ring_t *ring, const shm_log_entry_t *entry) {
    auto hdr = ring->header;
    auto pos = atomic_load_explicit(&hdr->enqueue_pos, memory_order_relaxed);

    for (;;) {
        auto slot = &hdr->slots[pos & SHM_RING_MASK];
        auto seq = atomic_load_explicit(&slot->sequence, memory_order_acquire);
        int64_t diff = (int64_t)(seq - pos);

        if (diff == 0) {
            if (atomic_compare_exchange_weak_explicit(
                    &hdr->enqueue_pos, &pos, pos + 1U,
                    memory_order_relaxed, memory_order_relaxed)) {
                // 独占槽位：拷贝载荷后以 release 发布票据 pos + 1
                slot->timestamp_ns = entry->timestamp_ns;
                slot->pid = entry->pid;
                slot->level = entry->level;
                slot->reserved = 0U;
                auto len = (entry->msg_len >= SHM_LOG_MSG_MAX)
                               ? (uint16_t)(SHM_LOG_MSG_MAX - 1U)
                               : entry->msg_len;
                slot->msg_len = len;
                if (len > 0U) {
                    memcpy(slot->msg, entry->msg, len);
                }
                slot->msg[len] = '\0';

                atomic_store_explicit(&slot->sequence, pos + 1U, memory_order_release);
                return true;
            }
        } else if (diff < 0) {
            // 队列已满：非阻塞背压丢弃，绝不拖垮业务主线程！
            atomic_fetch_add_explicit(&hdr->dropped_count, 1U, memory_order_relaxed);
            return false;
        } else {
            // 局部 pos 过时，重新加载最新入队票号
            pos = atomic_load_explicit(&hdr->enqueue_pos, memory_order_relaxed);
        }
    }
}
```

### 为什么日志系统选择“非阻塞丢弃 + 统计 `dropped_count`”而非阻塞等待？

在核心交易/网关进程中，**日志永远是辅助系统，绝不能因为磁盘 I/O 卡顿或日志守护进程故障而阻塞核心业务请求**！
采用非阻塞背压丢弃策略：

- 正常情况下，消费者守护进程通过 64 KiB 聚合写盘速度极快，队列几乎保持近空。
- 一旦磁盘突发抖动导致队列写满，业务进程纳秒级返回 `false` 并原子累加 `dropped_count`，业务响应延迟不受丝毫波及；待磁盘恢复后，监控系统从
  `dropped_count` 立即感知告警。

---

## 7. Java/Web 开发者心智转换对照：高性能无锁队列

| 概念               | Java 生态视角                                                               | Linux Native C23 共享内存视角                                                                             |
|:-------------------|:----------------------------------------------------------------------------|:----------------------------------------------------------------------------------------------------------|
| **无锁环形队列**   | LMAX Disruptor / JCTools `MpscArrayQueue`（仅限单个 JVM 进程内线程通信）    | 映射到 `/dev/shm` 的 Vyukov MPSC Ring Buffer，天然支持跨进程无锁高并发                                    |
| **防止伪共享**     | `@jdk.internal.vm.annotation.Contended` + 启动参数 `-XX:-RestrictContended` | C23 原生 `alignas(64)` + `static_assert(offsetof(...) == ...)` 编译期精确掌控每条缓存行                   |
| **CAS 与内存屏障** | `VarHandle.weakCompareAndSetPlain` + `getAcquire` / `setRelease`            | `<stdatomic.h>` `atomic_compare_exchange_weak_explicit` + `memory_order_acquire` / `memory_order_release` |
| **GC 停顿影响**    | 队列内对象分配与回收可能引发 Young GC 抖动                                  | 共享内存中全部为静态预分配定长结构体槽位，**零动态堆分配、零 GC 停顿**                                    |

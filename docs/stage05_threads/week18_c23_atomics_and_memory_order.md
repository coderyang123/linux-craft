# 阶段五（第十八周）：硬件内存架构、C23 `<stdatomic.h>` 与内存序深度剖析

> **模块目标**：从多核 CPU 的微架构（Store Buffer、Invalidate Queue 与 MESI 缓存一致性协议）出发，彻底理解编译器重排与硬件乱序执行的本质，系统掌握
> C23 `<stdatomic.h>` 全部原子操作接口与 6 种内存序（Memory Order）的 Happens-Before 语义，攻克无锁 CAS 循环与 ABA 问题的工程解法。

---

## 1. 硬件内存架构：为什么“代码顺序”不等于“内存可见顺序”

程序员直觉中的计算机是“多个 CPU 核心直连同一块主存”。但真实的现代 CPU 主频与 DRAM 访存延迟相差 **200~300 倍**，
为此硬件设计师引入了多级缓存、**Store Buffer（写缓冲区）**与 **Invalidate Queue（失效队列）**：

```
       +---------------------------+           +---------------------------+
       |        CPU Core 0         |           |        CPU Core 1         |
       |  [Registers / Out-of-Order|           |  [Registers / Out-of-Order|
       |   Execution Pipeline]     |           |   Execution Pipeline]     |
       +-------------+-------------+           +-------------+-------------+
                     │                                       │
          +----------+----------+                 +----------+----------+
          │  Store Buffer (写缓冲)│                 │  Store Buffer (写缓冲)│
          │  (挂起尚未刷入 L1 的写)│                 │  (挂起尚未刷入 L1 的写)│
          +----------+----------+                 +----------+----------+
                     │                                       │
          +----------+----------+                 +----------+----------+
          │  L1d Cache (32~48KB)│                 │  L1d Cache (32~48KB)│
          │  [MESI 状态机: 64B行]│                 │  [MESI 状态机: 64B行]│
          +----------+----------+                 +----------+----------+
                     │                                       │
          +----------+----------+                 +----------+----------+
          │ Invalidate Queue    │                 │ Invalidate Queue    │
          │ (延迟处理远端失效消息)│                 │ (延迟处理远端失效消息)│
          +----------+----------+                 +----------+----------+
                     │                                       │
                     +===================+===================+
                                         │  MESI 缓存一致性互联总线 (Ring / Mesh)
                                         ▼
                        +----------------------------------+
                        |   Shared L3 Cache (LLC) & DRAM   |
                        +----------------------------------+
```

### 1.1 MESI 缓存一致性协议与性能代价

L1/L2 缓存以 **64 字节缓存行（Cache Line）** 为单位维护四种状态：

- **M (Modified)**：仅当前核心缓存了该行且已被修改（脏数据），与主存不一致。
- **E (Exclusive)**：仅当前核心缓存了该行且与主存一致，可静默升级为 M。
- **S (Shared)**：多个核心同时缓存了只读副本。任何核心要写入该行前，必须广播 **RFO（Read For Ownership / Invalidate）**
  使其他核心副本变为 I。
- **I (Invalid)**：该缓存行副本已失效，读取必须重新从其他核心或 L3/DRAM 拉取。

### 1.2 Store Buffer 与 Invalidate Queue 如何制造硬件级重排

1. **Store Buffer 导致 Store-Load 重排（x86-64 与 ARM64 均存在！）**：
   Core 0 执行 `x = 1; r1 = y;` 时，为了不傻等 `x` 的 RFO 确认消息，Core 0 先把 `x = 1` 丢进自己的私有 Store
   Buffer，随即继续向下执行 `r1 = y`（从 L1 读出旧值 `0`）。此时 Core 1 执行 `y = 1; r2 = x;` 同样把 `y = 1` 放进 Core 1 的
   Store Buffer，并读出 `x == 0`。最终出现惊人的 **`r1 == 0 && r2 == 0`**！
   > 这正是 `lab05_threadpool` 中 Chase-Lev 双端队列 `pop_bottom()` 必须使用 `atomic_thread_fence(memory_order_seq_cst)`
   > （x86-64 编译为 `mfence` / `lock` 语义刷空 Store Buffer）的根本硬件原因！
2. **Invalidate Queue 导致 Load-Load / Load-Store 重排（ARM64 / RISC-V 弱内存序架构显著）**：
   Core 1 收到 `x` 的失效消息后，为加速回应 ACK，先把失效请求塞进 Invalidate Queue，稍后再真正作废 L1 里的旧 `x`。如果 Core
   1 在清空 Invalidate Queue 之前读取了 `x`，即便它已经看到了后发布的 `flag == 1`，仍可能读到陈旧的 `x == 0`！
3. **编译器重排（Compiler Reordering）**：
   在 `-O2` 优化下，只要不改变**单线程视角**的最终语义，GCC/Clang
   可以自由重排普通变量的读写指令、把循环中的普通变量缓存进寄存器（导致永远看不到其他线程的修改），甚至消除冗余访存。

| CPU 架构            | 内存模型         | 允许的硬件重排                                             | `acquire` / `release` 代价                               | `seq_cst` Store/Fence 代价                                   |
|:--------------------|:-----------------|:-----------------------------------------------------------|:---------------------------------------------------------|:-------------------------------------------------------------|
| **x86-64**          | TSO（强内存序）  | 仅 **Store-Load** 重排                                     | 仅需编译器屏障（普通 `mov` 即具备 Acquire/Release 语义） | `xchg` 或 `mov + mfence`（刷空 Store Buffer，约 15~30 周期） |
| **ARM64 (AArch64)** | Weak（弱内存序） | Load-Load / Load-Store / Store-Store / Store-Load 全部允许 | `ldar`（Load-Acquire） / `stlr`（Store-Release）         | `seq_cst` Store 仅需 `stlr`；独立全栅栏编译为 `dmb ish`      |

---

## 2. C23 `<stdatomic.h>` 核心接口与用法规范

C23 通过 `_Atomic` 类型限定符与 `<stdatomic.h>` 提供了跨平台、严格定义内存模型的原子编程接口。

### 2.1 初始化与无锁验证

- 直接在声明处初始化，或对动态分配的堆对象使用 `atomic_init()`（初始化阶段尚无并发访问）：
  ```c
  #include <stdatomic.h>
  #include <stdint.h>

  _Atomic uint64_t g_requests = 0;          /* 静态/局部直接初始化 */

  typedef struct stats {
      _Atomic int64_t count;
      _Atomic bool active;
  } stats_t;

  static void stats_init(stats_t *s) {
      atomic_init(&s->count, (int64_t)0);   /* 动态对象初始化 */
      atomic_init(&s->active, true);
  }
  ```
- 编译期核查硬件无锁性：
  ```c
  static_assert(ATOMIC_POINTER_LOCK_FREE == 2); /* 2 = 始终无锁，无隐藏自旋锁 */
  static_assert(ATOMIC_LLONG_LOCK_FREE == 2);
  ```

### 2.2 核心显式内存序 API 速查

工程实践强烈推荐一律使用 `*_explicit` 版本显式声明所需的最小内存序，避免隐式 `seq_cst` 带来的无谓总线开销：

```c
/* 1. 原子读 / 写 */
auto val = atomic_load_explicit(&counter, memory_order_acquire);
atomic_store_explicit(&counter, (int64_t)42, memory_order_release);

/* 2. 原子读-改-写 (RMW)：fetch_add / fetch_sub / fetch_or / fetch_and / exchange */
int64_t old = atomic_fetch_add_explicit(&counter, (int64_t)1, memory_order_relaxed);
bool prev = atomic_exchange_explicit(&flag, true, memory_order_acq_rel);

/* 3. 比较并交换 (Compare-And-Swap, CAS) */
int64_t expected = 10;
bool ok = atomic_compare_exchange_strong_explicit(
    &counter, &expected, (int64_t)11,
    memory_order_acq_rel,   /* 成功时的内存序 */
    memory_order_acquire    /* 失败时的内存序：不可强于成功序，不可为 release/acq_rel */
);
```

### 2.3 `compare_exchange_weak` vs `compare_exchange_strong`

- **`weak`**：允许在 `*obj == expected` 时仍发生**伪失败（Spurious Failure）**。原因在于 ARM64/RISC-V 的
  LL/SC（Load-Linked / Store-Conditional，`ldxr`/`stxr`）指令对：只要两次指令间发生中断或同缓存行其他访问，硬件就会让 `stxr`
  失败。在 `while (!cas_weak(...))` **重试循环**中优先使用 `weak`（避免处理器额外生成内层重试循环）。
- **`strong`**：保证仅当 `*obj != expected` 时才返回 `false`，绝无伪失败。在**单次判定分支**中必须使用 `strong`（例如
  `lab05_threadpool` 的 Chase-Lev `pop_bottom` 最后元素争夺与 `steal_top` 的一次窃取尝试）。

---

## 3. 深入掌握 C23 六种内存序（Memory Order）

| 内存序常量             | 语义强度  | 保证内容与典型用途                                                                                                                                                  |
|:-----------------------|:---------:|:--------------------------------------------------------------------------------------------------------------------------------------------------------------------|
| `memory_order_relaxed` |   最弱    | 仅保证单变量自身的原子性与修改顺序一致，**无跨变量同步约束**。适用于统计计数、进度指标。                                                                            |
| `memory_order_consume` |  依赖序   | 仅对数据依赖链（如通过原子指针解引用成员）建立排序。**在 ISO C23 中仍保留且未被弃用**，但现代编译器普遍将其提升等价于 `acquire`，工程中直接使用 `acquire`。         |
| `memory_order_acquire` |  获取序   | 用于**读操作**（Load / RMW）。保证本操作之后的任何内存读写都不得重排到本操作之前。与 `release` 配对建立跨线程可见性。                                               |
| `memory_order_release` |  释放序   | 用于**写操作**（Store / RMW）。保证本操作之前的任何内存读写都不得重排到本操作之后。用于“发布”共享数据。                                                             |
| `memory_order_acq_rel` | 获取+释放 | 用于 **RMW 操作**（CAS / `fetch_sub` 等）。读取阶段具备 `acquire`，写入阶段具备 `release`。典型应用：引用计数递减（`craft_future_release`）。                       |
| `memory_order_seq_cst` |   最强    | 除具备 `acquire`/`release`/`acq_rel` 外，还强制所有线程对全部 `seq_cst` 操作观测到**唯一一致的全局全序**。典型应用：Dekker 唤醒协议、Chase-Lev `pop`/`steal` 栅栏。 |

### 3.1 Acquire-Release 同步与 Happens-Before 传递证明

这是无锁并发编程中最常用的黄金模式——**消息发布（Message Passing）**：

```
        Producer Thread (Core 0)                      Consumer Thread (Core 1)
  ┌──────────────────────────────────┐          ┌──────────────────────────────────┐
  │ 1. payload.x = 100;              │          │                                  │
  │ 2. payload.y = 200;              │          │                                  │
  │    (sequenced-before ↓)          │          │                                  │
  │ 3. atomic_store_explicit(        │          │ 4. while (atomic_load_explicit(  │
  │        &ready, true,             │ ═══════► │        &ready,                   │
  │        memory_order_release);    │ synchronizes │    memory_order_acquire)     │
  └──────────────────────────────────┘  -with   │        == false) {}              │
                                                │    (sequenced-before ↓)          │
                                                │ 5. assert(payload.x == 100);     │
                                                │ 6. assert(payload.y == 200);     │
                                                └──────────────────────────────────┘
```

**数学推导**：

1. 线程 0 内：`1, 2` *sequenced-before* `3`。
2. 跨线程：当 `4` 读到 `3` 写入的 `true` 时，`3`（`release`） *synchronizes-with* `4`（`acquire`）。
3. 线程 1 内：`4` *sequenced-before* `5, 6`。
4. 由传递性得出：`1, 2` **happens-before** `5, 6`！因此 `payload.x` 与 `payload.y` 即使是非原子普通变量，在消费者读取时也
   **100% 可见且绝无数据竞争**！

### 3.2 过渡微练习：SPSC Acquire-Release 无锁环形队列（衔接第 19 周 Chase-Lev）

在直接挑战 Chase-Lev 双端队列的 `seq_cst` 全栅栏之前，先用最小 **单生产者单消费者（SPSC）** 环形队列巩固 Acquire-Release
配对：

```c
#include <stdatomic.h>
#include <stddef.h>
#include <stdint.h>

static constexpr size_t SPSC_CAP = 1'024U;
static constexpr size_t SPSC_MASK = SPSC_CAP - 1U;

typedef struct {
    alignas(64) _Atomic size_t head; // 仅消费者推进
    alignas(64) _Atomic size_t tail; // 仅生产者推进
    alignas(64) uint64_t buf[SPSC_CAP];
} spsc_ring_t;

[[nodiscard]] static bool spsc_push(spsc_ring_t *r, uint64_t val) {
    auto tail = atomic_load_explicit(&r->tail, memory_order_relaxed);
    auto head = atomic_load_explicit(&r->head, memory_order_acquire); // 同步自消费者释放槽位
    if (tail - head >= SPSC_CAP) return false;
    r->buf[tail & SPSC_MASK] = val;
    atomic_store_explicit(&r->tail, tail + 1U, memory_order_release); // 发布载荷写
    return true;
}

[[nodiscard]] static bool spsc_pop(spsc_ring_t *r, uint64_t *out) {
    auto head = atomic_load_explicit(&r->head, memory_order_relaxed);
    auto tail = atomic_load_explicit(&r->tail, memory_order_acquire); // 同步自生产者发布载荷
    if (head == tail) return false;
    *out = r->buf[head & SPSC_MASK];
    atomic_store_explicit(&r->head, head + 1U, memory_order_release); // 释放槽位供下轮覆盖
    return true;
}
```

**动手验证任务**：编写 2 线程测试（1 生产 + 1 消费传递 `1'000'000` 个递增整数），分别在以下两种条件下用
`gcc-14 -std=c23 -O1 -g -fsanitize=thread -pthread` 运行并对比：

1. 保持上述 `acquire`/`release` 配对：验证 TSan **0 告警**、序列严格递增且无丢失。
2. 将 `spsc_push` 的 `tail` 存储与 `spsc_pop` 的 `tail` 读取暂时改为 `memory_order_relaxed`：观察 TSan 立刻捕获 `buf[]`
   上的数据竞争！（提示：为什么 SPSC 无需 `seq_cst` 而第 19 周的 Chase-Lev 却需要？因为 SPSC 两端绝不争夺同一个元素槽位。）

> **为什么 `craft_future_release()` 必须用 `memory_order_acq_rel`？**
> 线程 A 使用完 `future` 执行 `fetch_sub(1, acq_rel)`（返回 2），随后线程 B 执行 `fetch_sub(1, acq_rel)`（返回 1，触发
> `free(future)`）。`release` 确保线程 A 对 `future` 的所有读写都在递减前完成，而线程 B 的 `acquire` 与线程 A 的 `release`
> 形成释放序列同步，保证线程 A 的全部访问 **happens-before** 线程 B 的 `free(future)`，避免析构竞态！

---

## 4. 无锁 CAS 循环与 ABA 问题深度攻防

### 4.1 经典无锁 CAS 模板（Treiber 无锁栈 Push）

```c
typedef struct lf_node {
    void *data;
    struct lf_node *next;
} lf_node_t;

static void lf_stack_push(_Atomic(lf_node_t *) *head, lf_node_t *node) {
    lf_node_t *old_head = atomic_load_explicit(head, memory_order_relaxed);
    do {
        node->next = old_head;
    } while (!atomic_compare_exchange_weak_explicit(
        head, &old_head, node,
        memory_order_release,   /* 发布 node->data 与 node->next */
        memory_order_relaxed));
}
```

### 4.2 致命陷阱：ABA 问题时序图

CAS 仅比较“**当前值是否仍等于旧值**”，却无法感知“**中间是否经历过 A -> B -> A 的篡改**”。在无锁栈 `pop()` 中这会导致链表断裂或
Use-After-Free：

```
  初始栈:  head ──► [A] ──► [B] ──► [C]

  t1: Thread 1 开始 pop(): 读出 old_head = A, next = B；随即被 OS 抢占暂停！
  t2: Thread 2 弹出 A，再弹出 B，释放 B，然后重新分配内存恰好复用了原地址 A，
      并将新的 [A] 压回栈顶: head ──► [A] ──► [C]
  t3: Thread 1 恢复执行 CAS(&head, A -> B):
      检查 *head == A ？成立！CAS 竟然成功！
      结果: head ──► [B (已释放的悬垂内存!)] ──► 进程崩溃或静默数据损坏！
```

### 4.3 解决 ABA 问题的三大工业级方案

1. **带版本号的标签指针（Tagged Pointer / Double-Width CAS）**：
   将指针与单调递增的 64 位版本号 `tag` 打包成 128 位结构体（x86-64 利用 `cmpxchg16b`，或在 64 位虚拟地址仅使用 48
   位有效位的平台上将高 16 位作短版本号），每次修改指针必定令 `tag += 1`。即便地址 `A` 被复用，`(A, tag=1) != (A, tag=3)`，
   CAS 立刻失败！
2. **安全内存回收（Epoch-Based Reclamation, EBR / Hazard Pointers）**：
   线程访问无锁数据结构前先宣告进入当前全局纪元 `epoch = E`，节点被逻辑摘除后不立即 `free()`，而是放入待回收延迟队列；直到所有活跃线程均推进至超过
   `E` 的纪元后，才批量安全释放内存——彻底杜绝节点在被其他线程持读期间被复用，同时解决了 ABA 与 Use-After-Free 两大难题！
3. **单调递增索引隔离（Chase-Lev Deque 的巧思）**：
   `lab05_threadpool` 的 Chase-Lev 双端队列 `top` 与 `bottom` 是单调递增的 64 位有符号整数（而非复用节点指针）。哪怕每秒执行
   10 亿次操作，`int64_t` 也需要 **292 年**才会回绕，天然免疫 ABA 问题！

---

## 5. Java / Go 开发者心智转换对照：内存模型与原子操作

| 概念             | Java (JMM) 视角                                                                     | Go (Go Memory Model) 视角                                | Linux Native C23 底层视角                                                          |
|:-----------------|:------------------------------------------------------------------------------------|:---------------------------------------------------------|:-----------------------------------------------------------------------------------|
| **普通并发写**   | 数据竞争不导致 UB（但可能出现撕裂与陈旧值）                                         | Data Race 属于未定义行为（可用 `go test -race` 检测）    | 非原子并发读写属于严格 **UB**（`-fsanitize=thread` 精准捕获）                      |
| **可见性与排序** | `volatile` 读/写 ≈ `acquire`/`release`；`VarHandle.getOpaque/getAcquire/setRelease` | `sync/atomic` 全部操作等价于 `seq_cst`（无弱内存序选项） | C23 `<stdatomic.h>` 精细暴露 6 种内存序，按需选用最小硬件屏障                      |
| **ABA 防护**     | 依托 JVM GC 自动阻止对象在仍有引用时被复用；显式需求可用 `AtomicStampedReference`   | 依托 Go GC 延迟回收，指针不会在活跃引用期间被复用        | 无 GC，必须依靠单调索引、Tagged Pointer 或 Epoch-Based Reclamation (EBR)           |
| **缓存行隔离**   | `@jdk.internal.vm.annotation.Contended`（需解锁内部参数）                           | 手动插入 `[64]byte` 匿名填充字段                         | C23 原生 `alignas(64)` + `aligned_alloc(64, ...)` + `static_assert(offsetof(...))` |

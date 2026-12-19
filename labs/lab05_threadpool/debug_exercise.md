# 阶段五实战排错演练：数据竞争、AB-BA 死锁与伪共享性能诊断

> **实验目标**：亲手构造并诊断高并发 Linux 程序中最隐蔽的三类致命问题——**数据竞争（Data Race）**、**AB-BA
> 经典死锁（Deadlock）**与
> **CPU 缓存行伪共享（False Sharing）**，熟练运用 ThreadSanitizer (`-fsanitize=thread`)、GDB 多线程堆栈回溯（
> `thread apply all bt`）以及 C23 `alignas(64)` 缓存行隔离技术定位与根除并发缺陷。
>
> **编译器提示**：Ubuntu 24.04 默认 `gcc` 为 13.3（仅支持 `-std=c2x` 且缺少 `<stdckdint.h>`），以下单文件命令统一使用
> `gcc-14 -std=c23`（或 Clang 19+）。

---

## 实验 1：使用 ThreadSanitizer (`-fsanitize=thread`) 捕获隐蔽数据竞争

### 1.1 场景模拟

在多核环境下，普通共享整数 `counter++` 并非原子操作，而是在机器指令层面拆分为 `LOAD -> ADD -> STORE`
三步。当多个线程并发修改同一非原子内存地址时，不仅会丢失更新，而且在 C23 内存模型下属于 **未定义行为（UB）**。

创建临时实验文件 `/tmp/race_demo.c`：

```c
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include <pthread.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

constexpr size_t NUM_THREADS = 4;
constexpr uint64_t ITERATIONS = 1'000'000;

static uint64_t g_counter = 0; /* 缺陷：非原子共享变量，无同步保护 */

static void *worker_fn(void *) {
    for (uint64_t i = 0; i < ITERATIONS; ++i) {
        g_counter += 1;
    }
    return nullptr;
}

int main() {
    pthread_t tids[NUM_THREADS] = {};
    for (size_t i = 0; i < NUM_THREADS; ++i) {
        pthread_create(&tids[i], nullptr, worker_fn, nullptr);
    }
    for (size_t i = 0; i < NUM_THREADS; ++i) {
        pthread_join(tids[i], nullptr);
    }

    printf("Observed = %llu, Expected = %llu\n",
           (unsigned long long)g_counter,
           (unsigned long long)(NUM_THREADS * ITERATIONS));
    return 0;
}
```

### 1.2 演练步骤

1. **普通编译运行（复现更新丢失）**：
   ```bash
   gcc-14 -std=c23 -Wall -Wextra -pedantic -O2 -pthread /tmp/race_demo.c -o /tmp/race_demo
   /tmp/race_demo
   ```
   **典型输出**：`Observed = 1482913, Expected = 4000000`（每次运行结果均漂移且远小于期望值）。

2. **开启 ThreadSanitizer 精准定位竞争点**（Linux 6.6+/WSL2 若遇 ASLR 映射冲突，请在运行前加 `setarch x86_64 -R`）：
   ```bash
   gcc-14 -std=c23 -Wall -Wextra -pedantic -O1 -g -fsanitize=thread -fno-omit-frame-pointer -pthread /tmp/race_demo.c -o /tmp/race_demo_tsan
   setarch x86_64 -R /tmp/race_demo_tsan
   ```
   **观察 TSan 报告关键信息**：
   ```text
   WARNING: ThreadSanitizer: data race (pid=...)
     Write of size 8 at 0x... by thread T2:
       #0 worker_fn /tmp/race_demo.c:17
     Previous write of size 8 at 0x... by thread T1:
       #0 worker_fn /tmp/race_demo.c:17
     Location is global 'g_counter' of size 8 at 0x...
   ```
   TSan 精确报告了冲突的地址、字节宽度、冲突的双方线程以及对应的源码行号。

3. **使用 C23 `<stdatomic.h>` 修复并验证零警告**：
   在文件头部加入 `#include <stdatomic.h>`，将 `g_counter` 修改为 `_Atomic uint64_t g_counter = 0;`，循环内改为：
   ```c
   atomic_fetch_add_explicit(&g_counter, (uint64_t)1, memory_order_relaxed);
   ```
   重新以 `-fsanitize=thread` 编译运行：TSan 零告警，且结果稳定等于 `4000000`。

4. **对 `lab05_threadpool` 执行全量 TSan 验证**（使用顶层 `CMakeLists.txt` 内置的 `-DCRAFT_ENABLE_TSAN=ON` 开关）：
   ```bash
   cmake -B build-tsan -G Ninja -DCMAKE_BUILD_TYPE=Debug -DCRAFT_ENABLE_TSAN=ON
   cmake --build build-tsan --target test_threadpool -j
   setarch x86_64 -R ctest --test-dir build-tsan -R lab05_threadpool_test --output-on-failure
   ```

---

## 实验 2：复现 AB-BA 经典死锁并使用 GDB `thread apply all bt` 现场剖析

### 2.1 场景模拟

当线程 T1 持锁顺序为 `Lock A -> Lock B`，而线程 T2 持锁顺序为 `Lock B -> Lock A` 时，形成**循环等待（Circular Wait）**，
满足死锁全部四个 Coffman 条件，进程永久卡死在内核 `futex(FUTEX_WAIT)` 队列中。

创建临时实验文件 `/tmp/deadlock_demo.c`：

```c
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <unistd.h>

static pthread_mutex_t g_lock_a = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t g_lock_b = PTHREAD_MUTEX_INITIALIZER;

static void *thread_ab(void *) {
    pthread_mutex_lock(&g_lock_a);
    printf("[T1] Acquired lock_a, waiting for lock_b...\n");
    usleep(50'000);
    pthread_mutex_lock(&g_lock_b);
    printf("[T1] Acquired both locks!\n");
    pthread_mutex_unlock(&g_lock_b);
    pthread_mutex_unlock(&g_lock_a);
    return nullptr;
}

static void *thread_ba(void *) {
    pthread_mutex_lock(&g_lock_b);
    printf("[T2] Acquired lock_b, waiting for lock_a...\n");
    usleep(50'000);
    pthread_mutex_lock(&g_lock_a);
    printf("[T2] Acquired both locks!\n");
    pthread_mutex_unlock(&g_lock_a);
    pthread_mutex_unlock(&g_lock_b);
    return nullptr;
}

int main() {
    pthread_t t1 = {};
    pthread_t t2 = {};
    pthread_create(&t1, nullptr, thread_ab, nullptr);
    pthread_create(&t2, nullptr, thread_ba, nullptr);
    pthread_join(t1, nullptr);
    pthread_join(t2, nullptr);
    return 0;
}
```

### 2.2 演练步骤（GDB 实时诊断死锁）

1. **编译并后台运行卡死程序**：
   ```bash
   gcc-14 -std=c23 -Wall -Wextra -pedantic -g -O0 -pthread /tmp/deadlock_demo.c -o /tmp/deadlock_demo
   /tmp/deadlock_demo &
   DEADLOCK_PID=$!
   ```
   程序打印两行 `waiting for ...` 后即永久挂起。

2. **使用 GDB 附加进程并导出全部线程调用栈**：
   ```bash
   gdb -batch -p "$DEADLOCK_PID" \
     -ex "info threads" \
     -ex "thread apply all bt" \
     -ex "p g_lock_a.__data.__owner" \
     -ex "p g_lock_b.__data.__owner"
   ```
   **关键观察点**：
    - `info threads` 显示 3 个线程（主线程 + T1 + T2），并给出各自的 Linux LWP（内核 TID）。
    - `thread apply all bt` 显示：
        - Thread 1（主线程）阻塞在 `pthread_join` -> `futex_wait`。
        - Thread 2（`thread_ab`）阻塞在 `pthread_mutex_lock(&g_lock_b)` -> `__lll_lock_wait` -> `futex`。
        - Thread 3（`thread_ba`）阻塞在 `pthread_mutex_lock(&g_lock_a)` -> `__lll_lock_wait` -> `futex`。
    - 打印 `g_lock_a.__data.__owner` 和 `g_lock_b.__data.__owner` 可直接核实： **T1 持有 `g_lock_a` 等 `g_lock_b`，T2 持有
      `g_lock_b` 等 `g_lock_a`**，形成完整闭环！

3. **清理挂起进程并应用“全局锁序（Lock Ordering）”修复**：
   ```bash
   kill -9 "$DEADLOCK_PID"
   ```
   **根治方案**：制定严格的全序加锁协议——所有代码路径按锁地址升序（或固定层级 `lock_a -> lock_b`）加锁，破坏 Coffman
   第四条件“循环等待”：
   ```c
   static void lock_pair_ordered(pthread_mutex_t *first, pthread_mutex_t *second) {
       if (first == second) {
           pthread_mutex_lock(first); /* 防止同锁地址重复加锁引发自死锁 */
           return;
       }
       if ((uintptr_t)first < (uintptr_t)second) {
           pthread_mutex_lock(first);
           pthread_mutex_lock(second);
       } else {
           pthread_mutex_lock(second);
           pthread_mutex_lock(first);
       }
   }

   static void unlock_pair_ordered(pthread_mutex_t *first, pthread_mutex_t *second) {
       pthread_mutex_unlock(first);
       if (first != second) {
           pthread_mutex_unlock(second);
       }
   }
   ```
   修改 `thread_ab` 与 `thread_ba` 均调用 `lock_pair_ordered(&g_lock_a, &g_lock_b)` / `unlock_pair_ordered(...)`
   ，重新编译运行，死锁彻底消除。

---

## 实验 3：量化测量伪共享（False Sharing）与 `alignas(64)` 性能加速比

### 3.1 场景模拟

现代 x86-64/ARM64 CPU 的缓存一致性（MESI 协议）以 **64 字节缓存行（Cache Line）** 为最小粒度。当 4 个线程各自高频累加
**逻辑完全独立**但物理上挤在同一个 64 字节缓存行里的 4 个计数器时，每个核心的写操作都会向其他核心广播 RFO（Read For
Ownership）使对方缓存行失效，导致严重的 **缓存行乒乓（Cache-Line Bouncing）**。

创建临时实验文件 `/tmp/false_sharing_bench.c`：

```c
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include <pthread.h>
#include <stdatomic.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>

constexpr size_t CACHE_LINE_SIZE = 64;
constexpr size_t NUM_THREADS = 4;
constexpr uint64_t ITERATIONS = 100'000'000;

/* 紧密排列：4 个计数器共占 32 字节，全部落入同一条 64 字节缓存行 */
typedef struct packed_counter {
    _Atomic uint64_t value;
} packed_counter_t;

/* 缓存行隔离：每个计数器独占一整条 64 字节缓存行 */
typedef struct padded_counter {
    alignas(CACHE_LINE_SIZE) _Atomic uint64_t value;
} padded_counter_t;

static_assert(sizeof(packed_counter_t) == 8);
static_assert(alignof(padded_counter_t) == CACHE_LINE_SIZE);
static_assert(sizeof(padded_counter_t) == CACHE_LINE_SIZE);

static double now_sec() {
    struct timespec ts = {};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
}

static void *inc_worker(void *arg) {
    auto counter = (_Atomic uint64_t *)arg;
    for (uint64_t i = 0; i < ITERATIONS; ++i) {
        atomic_fetch_add_explicit(counter, (uint64_t)1, memory_order_relaxed);
    }
    return nullptr;
}

static double run_bench(_Atomic uint64_t *ptrs[NUM_THREADS]) {
    pthread_t tids[NUM_THREADS] = {};
    double start = now_sec();
    for (size_t i = 0; i < NUM_THREADS; ++i) {
        pthread_create(&tids[i], nullptr, inc_worker, ptrs[i]);
    }
    for (size_t i = 0; i < NUM_THREADS; ++i) {
        pthread_join(tids[i], nullptr);
    }
    return now_sec() - start;
}

int main() {
    packed_counter_t packed[NUM_THREADS] = {};
    padded_counter_t *padded = aligned_alloc(
        alignof(padded_counter_t), NUM_THREADS * sizeof(padded_counter_t));
    if (padded == nullptr) {
        return 1;
    }

    _Atomic uint64_t *packed_ptrs[NUM_THREADS] = {};
    _Atomic uint64_t *padded_ptrs[NUM_THREADS] = {};
    for (size_t i = 0; i < NUM_THREADS; ++i) {
        atomic_init(&packed[i].value, (uint64_t)0);
        atomic_init(&padded[i].value, (uint64_t)0);
        packed_ptrs[i] = &packed[i].value;
        padded_ptrs[i] = &padded[i].value;
    }

    double t_packed = run_bench(packed_ptrs);
    double t_padded = run_bench(padded_ptrs);

    printf("False Sharing (packed 8B):  %.3f s\n", t_packed);
    printf("Cache-Aligned (alignas 64): %.3f s\n", t_padded);
    printf("Speedup:                    %.2fx\n", t_packed / t_padded);

    free(padded);
    return 0;
}
```

### 3.2 演练步骤

1. **编译并运行基准测试**：
   ```bash
   gcc-14 -std=c23 -Wall -Wextra -pedantic -O2 -pthread /tmp/false_sharing_bench.c -o /tmp/false_sharing_bench
   /tmp/false_sharing_bench
   ```
   **典型观测结果（4 核以上主机）**：
    - `packed` 版本耗时约 `1.8s ~ 3.5s`（L1d 缓存行在 4 核间剧烈失效与传递）。
    - `alignas(64)` 版本耗时约 `0.3s ~ 0.6s`，通常获得 **3x ~ 6x** 加速比！

2. **对照 `lab05_threadpool/include/deque.h`**：
   查看 `ws_deque_t` 中 `top`、`bottom` 与 `buffer` 的 `alignas(WS_CACHE_LINE_SIZE)` 声明及
   `static_assert(offsetof(...))` 静态断言——这就是为何拥有者高频修改 `bottom` 不会使窃取者高频读取的 `top` 缓存行失效的根本原因。

---

## 课后自测思考题

1. 在 `labs/lab05_threadpool/src/deque.c` 的 `ws_deque_pop_bottom()` 中，如果把
   `atomic_thread_fence(memory_order_seq_cst)` 删除或降级为 `memory_order_acq_rel`，在 x86-64 上（存在 Store Buffer 的 TSO
   模型）具体会发生哪一种指令重排，导致什么严重并发错误？

   <details><summary>参考提示 / 答案</summary>

   发生 **Store-Load 重排**：拥有者写入 `bottom` 的操作（`store bottom`）暂留在私有 Store Buffer 中尚未对其他核心可见，后续读取
   `top`（`load top`）越过它提前读出旧值 `t`。根据 Lê et al. (2013) 的分析，真正的失效模式出现在**队列至少有 2 个元素且存在至少
   2 个窃取者**的交错场景：它并非简单的“单元素任务丢失”，而是导致拥有者与窃取者对同一槽位缺乏全序互斥，最终造成
   **同一任务被重复执行（duplicate execution）**。`memory_order_acq_rel` 无法阻止独立的 `store` 后跟 `load` 跨缓冲重排，必须使用
   `atomic_thread_fence(memory_order_seq_cst)`。

   </details>

2. 为什么在堆上分配 `ws_deque_t` 和 `craft_threadpool_t` 时必须使用 `aligned_alloc(alignof(T), size)` 而不能直接使用
   `malloc()`？调用 `aligned_alloc` 时对 `size` 参数有什么强制约束？

   <details><summary>参考提示 / 答案</summary>

   x86-64 Linux 上 `malloc()` 仅保证返回 `alignof(max_align_t)`（16 字节）对齐的内存，而 `ws_deque_t` 等结构体包含
   `alignas(64)` 过对齐成员，使用 `malloc()` 会导致地址未按 64 字节对齐，不仅触发未定义行为（UBSan 告警），还可能让原本设计隔离的
   `top`/`bottom` 跨入同一条缓存行制造伪共享。调用 `aligned_alloc(alignment, size)` 时，`alignment` 必须是实现支持的有效对齐值（2
   的幂次），且在 C11/C17（及部分旧版 libc 实现）中强制要求 **`size` 必须是 `alignment` 的整数倍**，工程实践中一律按
   `alignment` 向上取整。

   </details>

3. 在 `labs/lab05_threadpool/src/threadpool.c` 中，为何 `craft_future_t` 使用了初始值为 `2` 的原子引用计数 `ref_count`，
   而不是由调用方在 `craft_future_get()` 后直接 `free(future)`？如果不使用引用计数，在什么时序下会触发 Use-After-Free？

   <details><summary>参考提示 / 答案</summary>

   两份引用分别归属**调用方**和**任务节点（Worker）**。若直接 `free(future)`：Worker 在 `craft_future_complete()` 持锁写入结果并调用
   `pthread_cond_broadcast(&fut->cond)` 后、**尚未执行 `pthread_mutex_unlock(&fut->mutex)` 之前**，调用方可能已被唤醒并从
   `craft_future_get()` 返回，立刻 `free(fut)`；随后 Worker 对已释放内存调用 `unlock()` 就会触发 **Use-After-Free**。使用
   `atomic_fetch_sub_explicit(..., 1, memory_order_acq_rel)` 后，最后一个把计数减到 `0`
   的一方才负责销毁同步原语并释放内存，彻底消除析构竞态（且支持提前放弃 Future）。

   </details>

4. 在 `worker_main()` 的休眠逻辑中，为什么要使用
   `while (!tp->shutdown && atomic_load_explicit(&tp->queued_tasks, memory_order_seq_cst) <= 0)` 而不是 `if (...)`？
   如果提交线程在 `queued_tasks += 1` 之前就去检查 `sleeping_workers > 0`，会产生什么缺陷？

   <details><summary>参考提示 / 答案</summary>

   使用 `while` 是为了防御**虚假唤醒（Spurious Wakeup）**与**被窃取的唤醒（Stolen Wakeup）**——线程醒来拿到 `park_mutex`
   时，任务可能已被其他运行中的 Worker 抢走，`queued_tasks` 再次 `<= 0`，用 `if` 会让线程误以为一定有任务或退出条件已成立。若提交线程把检查
   `sleeping_workers > 0` 提前到 `queued_tasks += 1` 之前，就会破坏 Dekker `seq_cst` 协议的对称性：Worker 可能先登记
   `sleeping_workers += 1` 并在提交者递增前读到 `queued_tasks <= 0` 决定睡下，而提交者此前又读到 `sleeping_workers == 0`
   跳过 `cond_signal()`，最终导致任务已入队但所有 Worker 永久沉睡的**丢失唤醒（Lost Wakeup）**。

   </details>

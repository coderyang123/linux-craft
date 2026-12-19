# 阶段四实战排错演练：虚拟内存观测、红区金丝雀越界捕获与伪共享剖析

> **实验目标**：通过 3 个硬核底层实战演练，亲手观测 Linux 按需分页（Demand Paging）与次缺页异常（Minor Page
> Fault）、利用红区金丝雀（Redzone Canary）在 GDB 中精准定位堆越界写和重复释放（Double-Free），以及实测多核 CPU 缓存行伪共享（False
> Sharing）导致的性能断崖与 `alignas(64)` 修复效果。

---

## 实验 1：通过 `/proc/self/statm`（与 `/proc/<pid>/maps`）及 `getrusage` 观测 `mmap` 映射与按需分页

### 场景与原理

在 Linux 上调用匿名 `mmap` 申请 64 MiB 虚拟内存时，内核 **并不会立即分配任何物理内存页框**——它仅在进程地址空间（
`mm_struct`）中插入一条 `vm_area_struct`（VMA）记录。直到程序首次向某个虚拟页写入字节，CPU MMU 触发缺页异常（Page Fault），内核才分配
4 KiB 零页并填补页表项（PTE），产生一次 **次缺页（Minor Page Fault, `ru_minflt`）**。

### 演练代码（Pure C23）

将以下实验程序保存为 `/tmp/exp01_demand_paging.c` 并编译运行：

```c
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <unistd.h>

static constexpr size_t MAP_BYTES = 64ULL * 1'024 * 1'024;  // 64 MiB

static void print_mem_snapshot(const char *tag) {
    struct rusage ru = {};
    getrusage(RUSAGE_SELF, &ru);

    FILE *fp = fopen("/proc/self/statm", "r");
    unsigned long vsz_pages = 0;
    unsigned long rss_pages = 0;
    if (fp != nullptr) {
        (void)fscanf(fp, "%lu %lu", &vsz_pages, &rss_pages);
        fclose(fp);
    }

    const long ps = sysconf(_SC_PAGESIZE);
    const size_t page_kib = (ps > 0) ? ((size_t)ps / 1'024) : 4;

    printf("[%-18s] VSZ=%6zu KiB | RSS=%6zu KiB | minflt=%ld | majflt=%ld\n",
           tag,
           (size_t)vsz_pages * page_kib,
           (size_t)rss_pages * page_kib,
           ru.ru_minflt,
           ru.ru_majflt);
}

int main() {
    const long ps = sysconf(_SC_PAGESIZE);
    const size_t page_size = (ps > 0) ? (size_t)ps : 4'096;

    print_mem_snapshot("1. before mmap");

    void *raw = mmap(
        nullptr,
        MAP_BYTES,
        PROT_READ | PROT_WRITE,
        MAP_PRIVATE | MAP_ANONYMOUS,
        -1,
        0);
    if (raw == MAP_FAILED) {
        perror("mmap");
        return 1;
    }

    print_mem_snapshot("2. after mmap");

    // 按页步长写入首字节，强制触发全部 16'384 个 4 KiB 页面的次缺页异常
    auto bytes = (uint8_t *)raw;
    for (size_t off = 0; off < MAP_BYTES; off += page_size) {
        bytes[off] = 1U;
    }

    print_mem_snapshot("3. after touch");

    // 通知内核释放物理页但保留虚拟地址区间（VMA 仍在，RSS 瞬间归零）
    (void)madvise(raw, MAP_BYTES, MADV_DONTNEED);
    print_mem_snapshot("4. after madvise");

    // 彻底解除虚拟地址映射
    (void)munmap(raw, MAP_BYTES);
    print_mem_snapshot("5. after munmap");
    return 0;
}
```

### 编译与观测步骤

```bash
gcc-14 -std=c23 -Wall -Wextra -pedantic -O2 /tmp/exp01_demand_paging.c -o /tmp/exp01_demand_paging
/tmp/exp01_demand_paging
```

### 预期观测现象

1. **`before mmap` -> `after mmap`**：`VSZ` 暴增 `65'536 KiB`（64 MiB），但 `RSS` 与 `minflt` **几乎零变化**！验证了 Linux
   延迟分配物理页的按需分页机制。
2. **`after mmap` -> `after touch`**：`RSS` 暴增 `65'536 KiB`，且 `minflt` 精确增加约 `16'384` 次（
   `64 MiB / 4 KiB = 16'384`），而 `majflt` 为 `0`（无磁盘换页 I/O）。
3. **`after madvise(MADV_DONTNEED)`**：`VSZ` 依然保持 64 MiB（VMA 未移除），但 `RSS` 瞬间回落 `65'536 KiB`！这就是
   jemalloc/tcmalloc 在保留地址空间的同时归还物理内存的核心手段。
4. **`after munmap`**：`VSZ` 也随之下降 `65'536 KiB`。你也可以在 `touch` 后暂停进程并执行
   `grep -E "rw-p 00000000" /proc/<pid>/maps` 亲眼看到这块匿名 VMA。

---

## 实验 2：利用红区金丝雀（Redzone Canary）触发并定位堆溢出与 Double-Free

### 场景模拟

在网络协议解析或缓冲区拷贝中，最隐蔽的内存 bug 莫过于 **1 字节越界写（Off-by-one Overflow）**——使用普通 `malloc` 时，多写 1
个字节往往落入对齐填充区，程序当下完全不崩溃，却在几小时后在毫不相干的模块里离奇段错误。

启用 `craft_mempool_create(true)` 后，分配器会在 `user_ptr + requested_size` 处精确写入 8 字节红区金丝雀
`0xDE'AD'BE'EF'CA'FE'BA'BEULL`。

### 演练代码（Pure C23）

将以下代码保存为 `/tmp/exp02_redzone_trap.c`（链接 `lab04_mempool` 的静态库）：

```c
#include "mempool.h"

#include <stdio.h>
#include <string.h>

int main() {
    auto pool = craft_mempool_create(true);
    if (pool == nullptr) {
        return 1;
    }

    // 申请 20 字节缓冲区（内部落入 32B Size Class，但红区金丝雀紧贴在偏移 20 处！）
    auto buf = (char *)craft_mempool_alloc(pool, 20);
    if (buf == nullptr) {
        craft_mempool_destroy(pool);
        return 1;
    }

    // 故意制造 1 字节 off-by-one 越界写（写入第 21 个字节 buf[20]）
    memcpy(buf, "01234567890123456789", 20);
    buf[20] = '\0';  // 精准踩碎金丝雀最低字节 0xBE -> 0x00！

    printf("准备释放已越界写入的缓冲区 %p ...\n", (const void *)buf);
    craft_mempool_free(pool, buf);  // 立即触发诊断告警并 abort()！

    craft_mempool_destroy(pool);
    return 0;
}
```

### 编译、运行与 GDB 现场验尸

先在仓库根目录完成 CMake 构建产出 `build/lib/libcraft_mempool.a`（若采用独立构建则替换为对应路径如
`build-lab04/libcraft_mempool.a`）：

```bash
cmake -B build -G Ninja -DCMAKE_BUILD_TYPE=Debug -DCMAKE_C_COMPILER=gcc-14
cmake --build build --target craft_mempool -j

gcc-14 -std=c23 -Wall -Wextra -pedantic -g \
    -Ilabs/lab04_mempool/include \
    /tmp/exp02_redzone_trap.c \
    build/lib/libcraft_mempool.a \
    -o /tmp/exp02_redzone_trap

/tmp/exp02_redzone_trap
```

**预期输出**：

```text
准备释放已越界写入的缓冲区 0x7f...0050 ...
[craft_mempool FATAL] err=3 ptr=0x7f...0050: buffer overflow detected: redzone canary expected=0xdeadbeefcafebabe observed=0xdeadbeefcafeba00
Aborted (core dumped)
```

注意观察 `observed` 值：`0xdeadbeefcafeba00`！在小端序（x86-64）下，最低字节 `0xbe` 被 `buf[20] = '\0'` 精确改写为 `0x00`！

**使用 GDB 进阶验尸**：

```bash
gdb -q /tmp/exp02_redzone_trap
(gdb) run
(gdb) bt
(gdb) frame <N>                     # 根据 bt 输出切换到 craft_mempool_free 栈帧
(gdb) x/4gx (uint8_t *)ptr - 16     # 查看 16 字节 slot_header_t（owner/magic/req_size/state）
(gdb) x/4gx ptr                   # 查看用户载荷与紧随其后的红区金丝雀
```

**拓展演练（Double-Free 与 UAF 毒药）**：

1. 删除 `buf[20] = '\0';`，改为连续调用两次 `craft_mempool_free(pool, buf);`，观察 `err=2`（`CRAFT_MEMPOOL_ERR_DOUBLE_FREE`
   ）的即刻拦截效果。
2. 释放后向 `buf[12]`（注意避开前 `0..7` 字节——那里存放侵入式空闲链表 `next` 指针）写入数据并再次
   `craft_mempool_alloc(pool, 20)`，观察守卫模式检出 `err=4`（`CRAFT_MEMPOOL_ERR_UAF_POISON_CORRUPTED`
   ）；此外若注册的非终止回调在红区损坏后直接返回，该受损槽位会被隔离（Quarantine），不再回收入空闲链表或 `munmap`。

---

## 实验 3：多核缓存行伪共享（False Sharing）与 `alignas(64)` 性能实测

### 场景与原理

现代 x86-64 CPU 的缓存一致性协议（MESI）以 **64 字节缓存行（Cache Line）** 为最小同步粒度。如果两个线程各自高频递增两个彼此独立、但地址相邻的
`uint64_t` 计数器，它们会落入 **同一个 64 字节缓存行**，导致两个 CPU 核心不断互发 `Invalidate` 消息使对方 L1
缓存失效（缓存行乒乓 / Cache-Line Ping-Pong），性能暴跌数倍！

### 演练代码（Pure C23）

将以下程序保存为 `/tmp/exp03_false_sharing.c` 并编译运行：

```c
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <time.h>

static constexpr uint64_t ITERATIONS = 100'000'000ULL;
static constexpr uint64_t NS_PER_SEC = 1'000'000'000ULL;

typedef struct unaligned_pair {
    _Atomic uint64_t a;
    _Atomic uint64_t b;  // 与 a 相距仅 8 字节，共处同一 64B 缓存行！
} unaligned_pair_t;

typedef struct aligned_pair {
    alignas(64) _Atomic uint64_t a;
    alignas(64) _Atomic uint64_t b;  // 强制隔离在两个独立 64B 缓存行！
} aligned_pair_t;

static_assert(sizeof(unaligned_pair_t) == 16);
static_assert(sizeof(aligned_pair_t) == 128);

static uint64_t now_ns() {
    struct timespec ts = {};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * NS_PER_SEC + (uint64_t)ts.tv_nsec;
}

static void *worker_inc(void *arg) {
    auto counter = (_Atomic uint64_t *)arg;
    for (uint64_t i = 0; i < ITERATIONS; i++) {
        atomic_fetch_add_explicit(counter, 1ULL, memory_order_relaxed);
    }
    return nullptr;
}

static double bench_pair(_Atomic uint64_t *c1, _Atomic uint64_t *c2) {
    pthread_t t1 = {};
    pthread_t t2 = {};
    const uint64_t t0 = now_ns();
    if (pthread_create(&t1, nullptr, worker_inc, c1) != 0) {
        fprintf(stderr, "pthread_create(t1) failed\n");
        return -1.0;
    }
    if (pthread_create(&t2, nullptr, worker_inc, c2) != 0) {
        fprintf(stderr, "pthread_create(t2) failed\n");
        (void)pthread_join(t1, nullptr);
        return -1.0;
    }
    (void)pthread_join(t1, nullptr);
    (void)pthread_join(t2, nullptr);
    const uint64_t elapsed = now_ns() - t0;
    return (double)elapsed / 1'000'000.0;
}

int main() {
    unaligned_pair_t bad = {};
    aligned_pair_t good = {};

    const double bad_ms = bench_pair(&bad.a, &bad.b);
    const double good_ms = bench_pair(&good.a, &good.b);
    if (bad_ms < 0.0 || good_ms <= 0.0) {
        return 1;
    }

    printf("False Sharing (same 64B cache line): %7.2f ms (a=%lu, b=%lu)\n",
           bad_ms,
           (unsigned long)atomic_load(&bad.a),
           (unsigned long)atomic_load(&bad.b));
    printf("alignas(64)   (isolated cache lines): %7.2f ms (a=%lu, b=%lu)\n",
           good_ms,
           (unsigned long)atomic_load(&good.a),
           (unsigned long)atomic_load(&good.b));
    printf("Speedup from eliminating false sharing: %.2fx\n", bad_ms / good_ms);
    return 0;
}
```

### 编译与观测步骤

```bash
gcc-14 -std=c23 -Wall -Wextra -pedantic -O2 -pthread /tmp/exp03_false_sharing.c -o /tmp/exp03_false_sharing
/tmp/exp03_false_sharing
```

通常在多核机器上，仅添加 `alignas(64)` 即可获得 **2x ~ 5x** 的纯硬件缓存加速。注：当前 `lab04_mempool` 为**单线程内存池**
，其中对 `slab_t` 与 `slab_cache_t` 使用 `alignas(64)` 主要是为了让元数据严格落入单条 64 字节缓存行、避免跨行访问（Cache
Line Split）；多核伪共享（False Sharing）仅在未来扩展为每尺寸类独立锁或每线程/每核缓存（TLS Cache）时才会出现。

### 清理临时文件

```bash
rm -f /tmp/exp01_demand_paging.c /tmp/exp01_demand_paging \
      /tmp/exp02_redzone_trap.c /tmp/exp02_redzone_trap \
      /tmp/exp03_false_sharing.c /tmp/exp03_false_sharing
```

---

## 课后思考与自测

1. **按需分页与 OOM**：如果一个进程通过 `mmap` 申请了 10 GiB 匿名内存但从未写入，在仅有 8 GiB 物理内存且关闭 Swap 的 Linux
   机器上会立刻失败吗？为什么？这与内核参数 `/proc/sys/vm/overcommit_memory` 有什么关系？
2. **内存池膨胀与回收**：为什么 `craft_mempool_free()` 在某个 64 KiB Slab 的 `in_use` 降为 0 时，选择先将其挂入
   `cache->empty` 链表，而不是立刻调用 `munmap()`？在什么业务场景下应该主动调用 `craft_mempool_shrink()`？
3. **16 字节对齐的刚性约束**：为什么 `craft_mempool_alloc()` 返回的所有用户指针都必须满足
   `(uintptr_t)ptr % alignof(max_align_t) == 0`？如果不满足 16 字节对齐，现代 GCC/Clang 在 `-O2` 自动向量化生成 SSE/AVX
   `movaps` 指令时会发生什么硬件异常？
4. **红区金丝雀的局限性**：`craft_mempool` 的红区金丝雀（Redzone Canary）能捕获 **越界写（Buffer Overflow）**，但它能否在写入发生的
   **瞬间**立即中断？它能否捕获 **越界读（Buffer Over-read）**？与 Linux `mprotect(..., PROT_NONE)` 哨兵页（Guard
   Page）相比，两者各有什么性能与覆盖面权衡？

<details>
<summary>参考提示 / 答案</summary>

1. **`overcommit_memory` 与单次 10 GiB `mmap`**：取决于 `/proc/sys/vm/overcommit_memory`：
    - **`0`（Linux 默认，Heuristic 启发式检查）**：虽然按需分页不立即分配物理页，但内核会对**单次超大申请**做启发式合理性校验；在
      8 GiB RAM、无 Swap 的机器上，单次申请 10 GiB 很可能会被内核直接拒绝并返回 `MAP_FAILED`（`ENOMEM`），而分多次小额 `mmap`
      累计超过 8 GiB 则可能先成功、直到真实写入耗尽物理页时才触发 OOM Killer。
    - **`1`（Always overcommit）**：直接成功建立 VMA，不检查剩余 RAM。
    - **`2`（Never overcommit）**：严格受 `CommitLimit`（默认 `Swap + RAM × overcommit_ratio%`）限制，超额立即返回 `ENOMEM`。
2. **缓存空 Slab 与 `shrink()`**：避免跨 Slab 边界反复申请/释放引发的 **Thrashing 抖动**（频繁 `mmap`/`munmap` +
   次缺页异常）。在业务流量波谷、定时回收任务或大批量临时对象释放完毕后，应主动调用 `craft_mempool_shrink()` 将 `empty` 链表中的
   Slab 归还给 OS 以压低 RSS。
3. **16 字节对齐**：C23 标准要求通用分配器返回地址满足 `alignof(max_align_t)`（x86-64/ARM64 为 16B）；若未按 16B 对齐，SSE/AVX
   对齐指令（如 `movaps`/`movdqa`）会直接触发 CPU **`#GP`（General Protection Fault）**，被 Linux 投递为 `SIGSEGV` 导致进程崩溃。
4. **红区金丝雀 vs Guard Page**：红区金丝雀**无法**在越界写发生瞬间中断（只能延迟到 `craft_mempool_free()` 时校验），也
   **无法**捕获越界读；但它开销极低（仅 8B 魔数 + `free()` 时一次比对），适合紧贴变长对象末尾检测 1 字节越界。
   `mprotect(..., PROT_NONE)` Guard Page 依赖硬件 MMU 页保护，可**瞬间拦截读写越界**，但粒度粗（至少 4 KiB）、每对象额外消耗
   VMA/页表且系统调用昂贵，适合大块分配或调试期隔离。

</details>

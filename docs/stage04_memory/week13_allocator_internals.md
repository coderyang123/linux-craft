# 阶段四（第十三周）：通用分配器 `ptmalloc2` 内核机理、CPU 缓存行与对齐算术

> **模块目标**：拆解 glibc 默认内存分配器 `ptmalloc2` 的 Arena、Chunk 与多级 Bin 架构，看透通用 `malloc`
> 在高频小对象与高并发场景下的碎片与锁竞争根源；建立面向硬件的 CPU Cache 层次思维，掌握 64 字节缓存行、空间局部性与伪共享（False
> Sharing）的本质；精通 2 的幂次位运算对齐公式与 C23 编译期约束。

---

## 1. glibc `ptmalloc2` 内部架构深度解剖

在 Ubuntu 24.04（glibc 2.39）上，每次调用 `malloc()`/`free()`，底层驱动这一切的是衍生自 `dlmalloc` 的 **`ptmalloc2`**
。理解它的内部结构，你才能明白为什么高频基础设施（Nginx、Redis、Linux 内核 SLUB、游戏引擎与我们的 `craft-kv`）都要自研专用内存池。

### 1.1 多 Arena 并发模型与 Chunk 内存布局

为了缓解多线程争抢同一把全局堆锁，`ptmalloc2` 引入了 **Arena（分配区）**：

- **Main Arena**：主线程默认使用，底层同时利用 `brk` 与 `mmap` 扩展内存，全局唯一。
- **Non-Main Arenas**：当多线程并发竞争锁时，动态创建额外的分配区（64 位下默认上限为 `8 × CPU 核数`），底层全部通过 64 MiB
  对齐的 `mmap` 区块（`heap_info`）管理。每个 Arena 内部仍由一把**互斥锁（Mutex）**保护。

无论已分配还是空闲，每个堆块在 `ptmalloc2` 中都被称为 **Chunk**，其前部带有 16 字节元数据头（64 位下按 16 字节对齐，因此
`size` 的最低 3 位恒为 0，被复用为 3 个标志位 `A | M | P`）：

```text
+-------------------------------------------------------------------+
| prev_size (8 bytes): 若前驱 Chunk 空闲，记录其大小；否则被前驱数据复用 |
+---------------------------------------------------------+---+--+--+
| size (61 bits): 本 Chunk 总字节数 (16B 对齐)              | A | M| P|
+---------------------------------------------------------+---+--+--+
| <--- malloc() 返回给用户的指针 (16 字节对齐)                        |
|                                                                   |
|   [已分配时]：用户 Payload 数据区                                   |
|   [空闲时]：前 16 字节复用为 fd / bk 双向链表指针 (Large bin 含树指针)|
+-------------------------------------------------------------------+
标志位：
  P (PREV_INUSE, bit 0)      : 前驱相邻 Chunk 是否正在使用（决定 free 时能否向低地址合并）
  M (IS_MMAPPED, bit 1)      : 本块是否直接由独立 mmap 分配（>= 128 KiB，即 M_MMAP_THRESHOLD）
  A (NON_MAIN_ARENA, bit 2)  : 是否归属于非主 Arena
```

### 1.2 七级查找与缓存流水线（Tcache -> Bins -> Top Chunk -> `mmap`）

调用 `malloc(size)` 时，`ptmalloc2` 按如下优先级瀑布式寻找可用 Chunk：

```text
malloc(size)
   |
   +--> [1] Tcache (Per-Thread Cache, 无锁单链表)
   |        64 个尺寸桶（64 位 payload 24B ~ 1032B，对应 chunk 总大小 32B ~ 1040B，步长 16B），每桶最多缓存 7 个 Chunk
   |        命中直接 O(1) 返回 —— 无需任何 Arena 锁！
   |
   +--> (Miss -> 竞争并持有 Arena Mutex 锁!)
   |
   +--> [2] Fastbins (单链表，不合并相邻空闲块；64 位最小 chunk 32B，默认上限 128B，可调最高 160B)
   |
   +--> [3] Small Bins (62 个精确尺寸双向链表，< 1024B，FIFO)
   |
   +--> [4] Unsorted Bin (刚释放块的中转站；遍历整理并分类到 Small/Large Bin，可能触发块合并)
   |
   +--> [5] Large Bins (63 个范围桶，>= 1024B，按尺寸降序排列 + skip-list 查找 Best-Fit 并切分剩余)
   |
   +--> [6] Top Chunk (Wilderness，堆顶大块空白区域；不足则调用 brk 扩容)
   |
   +--> [7] Direct mmap (单次申请 >= M_MMAP_THRESHOLD，初始 128 KiB，动态可升至 32 MiB)
```

### 1.3 通用 `malloc` 的四大工程痛点

尽管 `ptmalloc2` 极度通用，但在追求微秒级确定性延迟的系统软件中仍存在明显短板：

1. **外部碎片（External Fragmentation）**
   ：不同生命周期、不同尺寸的对象混居在同一连续堆区中。大对象与小对象交替分配释放后，空闲内存被切割成大量不连续的“瑞士奶酪”小洞，总空闲量充足却无法满足大块申请，也导致
   Top Chunk 无法回缩归还 OS。
2. **内部碎片与元数据膨胀（Internal Fragmentation）**：每次小对象（如 16B
   节点）分配都要额外付出头部与对齐开销；而当请求跨越多个不同桶时，块分裂（Splitting）与合并（Coalescing）增加了额外的内存读写和分支预测失败。
3. **跨线程 Arena 锁竞争**：一旦工作集超过 Tcache 单桶 7 个上限，或发生 **生产者线程分配、消费者线程释放**（Cross-Thread
   Free）模式，Tcache 命中率骤降，线程频繁撞上 Arena 互斥锁引发上下文切换与尾延迟毛刺（Tail Latency Spikes）。
4. **不可控的延迟抖动**：释放某个块进入 Unsorted Bin 或触发 `malloc_consolidate()` 合并 Fastbins 时，原本期望 O(1)
   的操作会突然退化为遍历链表的 O(N) 抖动。

---

## 2. 面向硬件的编程：CPU Cache 层次、64B 缓存行与伪共享

写现代 C23 高性能分配器，不能只看算法时间复杂度 $O(1)$，必须敬畏真实 CPU 的存储层级延迟鸿沟：

| 存储层级            | 典型容量（每核/整片）  | 访问延迟（CPU 周期 / 纳秒） | 相对 L1 的速度倍率 |
|:--------------------|:----------------------:|:---------------------------:|:------------------:|
| CPU 通用寄存器      |         ~1 KiB         |    0 ~ 1 cycle (~0.3 ns)    |         1x         |
| **L1d / L1i Cache** | 32 KiB + 32 KiB / Core |      ~4 cycles (~1 ns)      |         1x         |
| **L2 Cache**        | 256 KiB ~ 1 MiB / Core |    ~12 cycles (~3~4 ns)     |     3x ~ 4x 慢     |
| **L3 Cache (LLC)**  | 16 MiB ~ 128 MiB 共享  |   ~40 cycles (~12~15 ns)    |       10x 慢       |
| **主存 DRAM**       |     16 GiB ~ 1 TiB     |  ~200+ cycles (~60~100 ns)  |  **50x ~ 80x 慢**  |

### 2.1 64 字节缓存行（Cache Line）与空间局部性

CPU 从主存加载数据时， **绝不会只搬运你请求的 1 个或 8 个字节**，而是以 **64 字节（Cache Line）** 为最小传输与缓存单元整行读入
L1 Cache！

- **空间局部性（Spatial Locality）**：如果你的 Slab 分配器能将同尺寸热对象紧凑排列在连续地址中，且按 **地址递增顺序**
  分发空闲槽位，硬件预取器（Hardware Prefetcher）会自动提前把下一个 64 字节缓存行拉入 L1，使循环遍历快出数倍。
- **跨行分裂惩罚（Cache Line Split）**：若一个高频访问的 64 字节元数据结构体未按 64 字节对齐，跨越两个缓存行边界，单次访问会触发两次
  Cache 查找甚至原子操作锁总线惩罚。

### 2.2 多核性能杀手：伪共享（False Sharing）

当两个核心（Core 0 与 Core 1）各自高频修改 **逻辑上完全独立**的两个变量 `counter_a` 和 `counter_b`，但它们恰好落入 **同一个
64 字节缓存行**时，灾难就发生了：

```text
错误布局（无对齐）：sizeof(struct) == 16，a 与 b 共处同一条 64B Cache Line！

          +---------------------------------------------------------------+
          |  Cache Line (64 Bytes)                                        |
          |  [ counter_a (8B) ][ counter_b (8B) ][     其他 48B ...      ] |
          +----------+-------------------+--------------------------------+
                     ^                   ^
              Core 0 写入 a       Core 1 写入 b
                     |                   |
                     v                   v
       +--------------------+     +--------------------+
       | Core 0 L1 Cache    |     | Core 1 L1 Cache    |
       | State: M -> I -> M |<===>| State: I -> M -> I |
       +--------------------+     +--------------------+
            MESI 缓存一致性总线疯狂互发 RFO (Read-For-Ownership) 与 Invalidate!
            两条核沦为串行等待，吞吐暴跌 3x ~ 5x！

正确布局（C23 alignas(64) 隔离）：各独占一条完整 64B Cache Line！

   +-----------------------------------+   +-----------------------------------+
   | Cache Line #1 (64 Bytes)          |   | Cache Line #2 (64 Bytes)          |
   | [ counter_a (8B) ][ 56B Padding ] |   | [ counter_b (8B) ][ 56B Padding ] |
   +-----------------+-----------------+   +-----------------+-----------------+
                     ^                                       ^
              Core 0 独占 M 态                        Core 1 独占 M 态
                     |                                       |
              零总线失效风暴，100% 满速并行！
```

#### Modern C23 根除伪共享的标准写法

在 ISO C23 中，`alignas` 作为原生关键字放置在结构体成员声明上（而非 `struct` 关键字之后），编译器会自动在成员间填充字节，并可通过单参数
`static_assert` 在编译期锁死布局：

```c
#include <stdatomic.h>
#include <stddef.h>
#include <stdint.h>

static constexpr size_t CACHE_LINE_BYTES = 64;

typedef struct aligned_counters {
    alignas(CACHE_LINE_BYTES) _Atomic uint64_t producer_ops;
    alignas(CACHE_LINE_BYTES) _Atomic uint64_t consumer_ops;
} aligned_counters_t;

static_assert(alignof(aligned_counters_t) == CACHE_LINE_BYTES);
static_assert(sizeof(aligned_counters_t) == 2 * CACHE_LINE_BYTES);
```

在我们的 `lab04_mempool` 中，每个 `slab_t` 与 `slab_cache_t` 都采用 `alignas(CRAFT_MEMPOOL_CACHE_LINE)` 严格对齐至 64
字节边界，既避免元数据跨行访问，也为未来扩展多线程每核缓存（Per-CPU / Per-Thread Slab Cache）扫清伪共享隐患。

---

## 3. 内存对齐算术与 C23 编译期不变量验证

### 3.1 为什么返回指针必须满足 `alignof(max_align_t)`？

C23 规定通用分配器返回的地址必须满足任何基本标量类型的最严格对齐要求 —— `alignof(max_align_t)`（在 x86-64 与 ARM64 Linux
上均为 **16 字节**）。

- 硬件层面：x86-64 SSE/AVX 对齐向量加载指令（如 `movaps`、`movdqa`）要求操作数严格 16 字节对齐，违例会直接触发 `#GP` 通用保护异常导致
  `SIGSEGV`！
- 编译器层面：GCC/Clang 在 `-O2` 自动向量化时有权假设分配器返回的指针满足 16 字节对齐。

### 3.2 2 的幂次向上对齐位运算推导

当对齐粒度 `align` 是 2 的幂次（$2^k$，如 16、64、4096）时，无需昂贵的整数除法或取模指令，仅需 3 条单周期 ALU 指令即可算出大于等于
`n` 的最小 `align` 倍数：

$$\text{align\_up} (n, \text{align}) = (n + \text{align} - 1) \ \& \ \sim (\text{align} - 1)$$

**按位直观推导**（以 `align = 16 = 0b1'0000` 为例）：

1. `align - 1 = 15 = 0b0'1111`（低 4 位全为 1 的掩码）。
2. `~(align - 1) = ...1111'0000`（清除低 4 位，即向下截断到 16 的倍数）。
3. 将 `n` 加上 `15`：
    - 若 `n` 本身就是 16 的倍数（低 4 位 `0000`），`n + 15` 不会向第 4 位进位，清除低 4 位后恰好仍是 `n`！
    - 若 `n` 低 4 位非零（`0001` ~ `1111`），`n + 15` 必定产生恰好 1 次进位，清除低 4 位后精准落在下一个 16 的倍数！

#### Pure C23 实现与编译期校验

```c
#include <stddef.h>
#include <stdint.h>

static constexpr size_t MIN_ALIGN = alignof(max_align_t);
static constexpr size_t PAGE_SIZE = 4'096;

static_assert((MIN_ALIGN & (MIN_ALIGN - 1)) == 0);
static_assert((PAGE_SIZE & (PAGE_SIZE - 1)) == 0);

static inline size_t align_up(size_t n, size_t align) {
    return (n + align - 1) & ~(align - 1);
}
```

> [!IMPORTANT]
> **溢出防御**：若传入极大 `n`（接近 `SIZE_MAX`），`n + align - 1` 会发生无符号整数回绕（Wrap-around）变成极小值，导致 `mmap`
分配出远小于请求大小的危险内存块！因此在 `lab04_mempool` 的大块分配路径中，我们在调用 `align_up` 之前显式检查
`if (size > SIZE_MAX - overhead - pool->page_size) return nullptr;`。

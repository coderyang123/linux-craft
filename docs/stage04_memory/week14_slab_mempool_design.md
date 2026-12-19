# 阶段四（第十四周）：高性能多尺寸分级 Slab 内存池架构设计

> **模块目标**：借鉴 Linux 内核 SLUB 与 jemalloc 的核心思想，从零设计一套纯 Modern C23、直接构建在 `mmap`/`munmap` 之上的
> **单线程**多尺寸分级
> Slab 内存池（`craft_mempool`）。透彻掌握尺寸分级映射、64 KiB Slab 页对齐元数据、O(1) 侵入式空闲链表、三链表状态机、红区金丝雀安全防御与确定性
> OS 内存回收机制。

---

## 1. 整体架构：多尺寸分级 + 大块直通 `mmap`

解决通用 `malloc` 外部碎片与 O(N) 查找抖动的根本之道，是 **按尺寸分桶隔离（Segregated Size Classes）**：同一块 64 KiB
内存页（Slab）内只存放相同规格的槽位（Slot），永不切分、永不合并，从而消除 Slab 内部与合并桶之间的外部碎片（代价是尺寸向上取整带来的
**内部碎片**与空置预留槽位的占用），并将分配与释放严格锁定在 **O(1)** 常数时间！

```text
                         craft_mempool_alloc(pool, size)
                                        |
                    +-------------------+-------------------+
                    | size <= 4'096 B                       | size > 4'096 B
                    v                                       v
         size_to_class(size) -> idx [0..8]       alloc_large(pool, size)
                    |                                       |
                    v                                       v
       +-------------------------+             +---------------------------+
       | caches[0]:   16 B Class |             | Direct Anonymous mmap()   |
       | caches[1]:   32 B Class |             | 挂入 pool->large_list     |
       | caches[2]:   64 B Class |             | 释放时直接 O(1) munmap()  |
       | caches[3]:  128 B Class |             +---------------------------+
       | caches[4]:  256 B Class |
       | caches[5]:  512 B Class |
       | caches[6]: 1024 B Class |
       | caches[7]: 2048 B Class |
       | caches[8]: 4096 B Class |
       +------------+------------+
                    |
                    v
      每个 slab_cache_t 维护三条 O(1) 双向链表:
        partial -> [Slab] <-> [Slab]   (优先分配来源：保持内存紧凑)
        empty   -> [Slab] <-> [Slab]   (备用池：避免 thrashing；shrink() 时批量 munmap)
        full    -> [Slab] <-> [Slab]   (已满隔离：alloc 时彻底跳过，绝不线性扫描!)
```

### 1.1 O(1) 无循环尺寸分级映射

`craft_mempool` 定义了 9 个 2 的幂次尺寸类（`16, 32, 64, 128, 256, 512, 1'024, 2'048, 4'096`）。对于 `[0, 4'096]`
区间内的任意请求字节数 `size`，利用二分移位（仅 3 次定长判断，无循环）在 O(1) 时间内精准定位桶索引：

```c
static inline size_t size_to_class(size_t size) {
    if (size <= CRAFT_MEMPOOL_MIN_CLASS_SIZE) {
        return 0;  // 0..16 B -> Class 0 (16B)
    }
    size_t v = (size - 1) >> 4;  // 压缩到 [1, 255]
    size_t idx = 1;
    if (v >= 16) { v >>= 4; idx += 4; }
    if (v >= 4)  { v >>= 2; idx += 2; }
    if (v >= 2)  {          idx += 1; }
    return idx;
}
```

---

## 2. 64 KiB Slab 内部内存布局与 O(1) 侵入式空闲链表

每次需要扩容某个尺寸类时，我们直接通过匿名 `mmap` 向内核申请 **64 KiB**（`65'536` 字节，恰好 16 个 4 KiB 物理页）。因为
`mmap` 返回的地址天然 4 KiB 页对齐，因此也必然满足 64 字节缓存行对齐与 16 字节 `max_align_t` 对齐。

### 2.1 Slab 物理排布全景图

```text
Offset 0 (4 KiB Page Aligned, 64B Cache-Line Aligned)
+-----------------------------------------------------------------------------+
| slab_t 元数据头 (严格 64 字节 = 1 条 CPU Cache Line, alignas(64))             |
|   prev | next | free_list | mapped_size | class_idx | capacity | in_use ... |
+-----------------------------------------------------------------------------+
Offset 64 (16B Aligned) -> Slot 0
+----------------------------+-------------------------------+----------------+
| slot_header_t (16 B)       | User Payload (class_size B)   | [Guard: 16 B]  |
|  - owner: slab_t * (8B)    |                               | (enable_guard  |
|  - magic: "CRFT"   (4B)    | 当状态为 SLOT_FREE 时：         |  为 true 启用) |
|  - req_size        (2B)    |   前 8 字节原位嵌入 free_node_t |                |
|  - state / kind    (2B)    |   struct free_node *next;     | 紧贴 req_size  |
|                            |   (零额外链表节点内存开销!)     | 后写 8B 金丝雀  |
+----------------------------+-------------------------------+----------------+
^                            ^
slot_base (16B 对齐)          user_ptr (16B 对齐 -> 返回给调用方!)
+-----------------------------------------------------------------------------+
Offset 64 + slot_stride -> Slot 1 ... 直到 Slot (capacity - 1)
+-----------------------------------------------------------------------------+
```

### 2.2 三个关键设计亮点

1. **严格的 16 字节对齐不变量（编译期 `static_assert` 锁死）**：
    - `sizeof(slab_t) == 64`（16 的倍数）
    - `sizeof(slot_header_t) == 16`（16 的倍数）
    - `class_size` 为 `16..4'096`（全部是 16 的倍数）
    - 可选红区步长 `GUARD_REDZONE_STRIDE = 16`（16 的倍数）
    - 推论：无论是否开启 Guard 模式、无论哪个尺寸类，**每一个槽位的 `user_ptr` 恒定满足
      `(uintptr_t)user_ptr % alignof(max_align_t) == 0`**！

2. **侵入式空闲链表（Intrusive Freelist）与顺序局部性初始化**：
    - 槽位处于空闲态时，其 Payload 区前 8 字节无人使用，直接就地存放 `free_node_t { struct free_node *next; }`。分配与归还都只是
      2 条指针赋值（LIFO 栈顶出栈/入栈）， **零额外节点分配开销**。
    - **逆序建链技巧**：`slab_create()` 初始化新 Slab 时，按索引从 `capacity - 1` 倒序压栈至 `0`，使 **Slot 0 位于
      `free_list` 栈顶**。这样首次批量连续申请时，对象按 `Slot 0 -> Slot 1 -> Slot 2 ...` 线性递增分布，完美契合 CPU
      硬件顺序预取器！

3. **统一 O(1) `craft_mempool_free(pool, ptr)` 分发**：
    - 调用方归还 `ptr` 时，通过 `auto hdr = (slot_header_t *)((uint8_t *)ptr - sizeof(slot_header_t));` 仅做一次减 16
      字节指针偏移，即可瞬间读取：
        - `hdr->magic`（是否合法池内指针）
        - `hdr->state`（是否重复释放）
        - `hdr->kind`（是 `SLOT_KIND_SLAB` 还是 `SLOT_KIND_LARGE`）
        - `hdr->owner`（直达所属 `slab_t *` 或 `large_block_t *`， **完全无需遍历任何全局链表或哈希表**！）

### 2.3 大块分配（`> 4'096 B`）布局

对于大于 4 KiB 的大请求，直接调用 `mmap` 映射独立页面，并在页首布置 `large_block_t`（48 字节）+ `slot_header_t`（16 字节）：

```text
+---------------------------+---------------------------+-----------------------+--------------+
| large_block_t (48 bytes)  | slot_header_t (16 bytes)  | User Payload (size B) | [Canary: 8B] |
+---------------------------+---------------------------+-----------------------+--------------+
^                           ^                           ^                       ^
base (4 KiB Page Aligned)   base + 48 (16B Aligned)     base + 64 (64B Aligned!)| base+64+size
```

所有存活大块串联在 `pool->large_list` 双向链表中，保证 `craft_mempool_free` 时 O(1) 摘链并立即 `munmap`，同时保证
`craft_mempool_destroy` 能彻底清理所有未释放大块，实现绝对零泄漏。

---

## 3. 防御性安全机制：`enable_guard` 模式深度解析

当通过 `craft_mempool_create(true)` 启用安全守卫模式时（注意 `craft_mempool` 为**单线程契约**，不提供内置锁），分配器化身轻量级内置内存卫士，捕获
C/C++ 最致命的三类堆破坏缺陷：

| 缺陷类型                              | 检测原理                                                                                                                                                                                                                                                               | 触发时机与诊断能力                                                                                                                                                                                 |
|:--------------------------------------|:-----------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------|:---------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------|
| **堆越界写（含 1 字节 Off-by-one）**  | 分配时通过 `memcpy` 在精确偏移 **`(uint8_t *)user_ptr + req_size`** 处写入 8 字节红区金丝雀 `0xDE'AD'BE'EF'CA'FE'BA'BEULL`（使用 `memcpy` 彻底规避非对齐访存与严格别名 UB）。哪怕申请 20 字节落入 32B 桶，只要写了第 21 个字节 `buf[20]` 就会立即击碎金丝雀！          | `craft_mempool_free()` 时比对期望与实测金丝雀十六进制值，精确上报 `CRAFT_MEMPOOL_ERR_REDZONE_CORRUPTED`；若自定义回调未终止进程，受损槽位将被**隔离（Quarantine）**而不再回收入空闲链表或 `munmap` |
| **重复释放（Double-Free）**           | `slot_header_t.state` 采用双魔数状态机（`SLOT_IN_USE = 0x5A`，`SLOT_FREE = 0xA5`）。首次释放时翻转状态为 `SLOT_FREE`，再次释放立即拦截，且阻止其破坏空闲链表造成环路。                                                                                                 | 第二次 `craft_mempool_free()` 瞬间上报 `CRAFT_MEMPOOL_ERR_DOUBLE_FREE`                                                                                                                             |
| **释放后使用（Use-After-Free 检测）** | Slab 槽位释放时先用毒药字节 `0xFE` 涂抹整个 Payload 区域，随后将 `free_node_t.next` 指针写入前 8 字节（因此 `[8, class_size)` 区间保留 `0xFE` 毒药值，而 `[0, 7]` 因存放侵入式空闲链表指针属设计固有限制）；大块分配直接 `munmap` 解除映射（悬垂访问触发 `SIGSEGV`）。 | 再次分配该槽位时检查字节 `8..class_size-1` 是否仍为 `0xFE`，发现被篡改则上报 `CRAFT_MEMPOOL_ERR_UAF_POISON_CORRUPTED`                                                                              |

此外，通过 C23 定宽枚举 `enum craft_mempool_err : uint8_t` 与 `craft_mempool_set_err_handler()`，默认在违例时向 `stderr`
打印完整现场并 `abort()`（便于 GDB 捕获 Core Dump），同时允许单元测试注册自定义回调来自动化断言拦截逻辑。

---

## 4. Slab 三链表状态机与确定性内存回收

如果某个 Slab 的最后一个存活对象被 `free`，应该立刻 `munmap` 吗？ **绝对不要在 `free` 热路径上立刻 `munmap`！** 设想一个循环反复在
15 个与 16 个 4 KiB 对象间波动的场景（跨 Slab 边界）：若一空就 `munmap`，每次迭代都会触发 `mmap` + `munmap` 系统调用和 16
次次缺页异常，性能断崖式暴跌（称为 **Thrashing 抖动**）。

因此 `craft_mempool` 采用经典的三态迁移机：

```text
               alloc (首次使用)                    alloc (in_use == capacity)
  [ empty ] ---------------------> [ partial ] ---------------------------------> [ full ]
      ^                                |  ^                                           |
      |   free (in_use == 0)           |  |           free (was_full)                 |
      +--------------------------------+  +-------------------------------------------+
      |
      | craft_mempool_shrink(pool)
      v
  [ munmap() 归还全部物理页与虚拟地址给 Linux 内核! ]
```

- **常态下**：空 Slab 静置在 `cache->empty` 链表中，下次突发分配直接 O(1) 复用已预热物理页，零系统调用。
- **流量低谷 / 定时回收时**：业务层调用 `craft_mempool_shrink(pool)`，遍历 9 个尺寸类的 `empty` 链表，将所有彻底空闲的 Slab
  批量 `munmap` 归还内核，返回精确回收字节数，进程 RSS 与 VSZ 立竿见影回落。
- **销毁时**：`craft_mempool_destroy(pool)` 无条件 `munmap` 所有 `partial`、`empty`、`full` 链表中的 Slab、所有 `large_list`
  大块以及池控制块自身——连 `craft_mempool_t` 都不依赖 glibc `malloc`，全链路 100% 纯 `mmap`/`munmap` 闭环！

# 阶段四（第十五周）：`lab04_mempool` 工程实战、基准测试与排错指南

> **模块目标**：掌握 Linux 系统级微基准测试（Micro-benchmarking）的科学方法论，消除冷缺页、时钟漂移与编译器死代码消除（DCE）造成的假数据；逐模块精读
> `lab04_mempool` 的纯 Modern C23 实现；掌握使用 CTest、GDB 与 `/proc` 接口验证零泄漏与诊断内存池问题的全套工程工作流。

---

## 1. 微基准测试科学方法论（Micro-benchmarking）

性能调优的第一铁律是 **“先精准度量，再优化”**。写一个看似简单的 `malloc` vs `mempool` 对比测试，稍有不慎就会掉入三大陷阱：

### 1.1 陷阱一：时钟源选错（受 NTP 校时跳变干扰）

- 必须使用单调递增硬件时钟 **`clock_gettime(CLOCK_MONOTONIC, &ts)`**（纳秒精度，经 vDSO 在用户态直接读取 CPU TSC
  寄存器，零内核陷入开销）。
- 切忌使用受系统时间校准影响的 `CLOCK_REALTIME` 或低精度秒级函数。

```c
static constexpr uint64_t NS_PER_SEC = 1'000'000'000ULL;

static uint64_t monotonic_ns() {
    struct timespec ts = {};
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) {
        return 0;
    }
    return (uint64_t)ts.tv_sec * NS_PER_SEC + (uint64_t)ts.tv_nsec;
}
```

### 1.2 陷阱二：缺少 Warm-up 预热导致冷缺页污染数据

- 匿名 `mmap` 映射出新 Slab 后，首轮写入会触发大量次缺页异常（`minflt`），每次耗时数微秒，远高于稳态下 O(1) 空闲链表弹栈的数纳秒。
- 在 `tests/test_mempool.c` 中，我们对 `craft_mempool` 和 `glibc malloc` **均先执行 20 轮预热（
  `BENCH_WARMUP_ROUNDS = 20`）**，让 Slab 页表、CPU 分支预测器与 L1/L2 Cache 进入稳态后，再正式计时 200 轮（每轮批量申请再释放
  `2'048` 个对象，共 `409'600` 次配对操作）。

### 1.3 陷阱三：编译器死代码消除（DCE）把测试循环直接优化没了

- 在 `-O2`/`-O3` 优化级别下，如果申请了一块内存、写了几个字节却从未被外部可观测状态读取，编译器可能将整段写入甚至整个
  `malloc`/`free` 配对直接删除！
- 防护措施：对每个分配出的对象写入字节，释放前累加到一个 **`volatile uint64_t sink`** 汇聚变量中并在基准末尾打印 `sink`
  ，强制编译器忠实执行每一次内存读写。

### 1.4 进程常驻内存（RSS）实时采样

直接解析 Linux 伪文件系统 `/proc/self/statm` 的第 2 列（常驻物理页数）并乘以 `sysconf(_SC_PAGESIZE)`：

```c
static size_t read_self_rss_kib() {
    FILE *fp = fopen("/proc/self/statm", "r");
    if (fp == nullptr) {
        return 0;
    }
    unsigned long total_pages = 0;
    unsigned long resident_pages = 0;
    const int parsed = fscanf(fp, "%lu %lu", &total_pages, &resident_pages);
    fclose(fp);
    if (parsed != 2) {
        return 0;
    }
    const long ps = sysconf(_SC_PAGESIZE);
    const size_t page_size = (ps > 0) ? (size_t)ps : 4'096;
    return ((size_t)resident_pages * page_size) / 1'024;
}
```

---

## 2. `lab04_mempool` 代码精读与 Modern C23 范式盘点

本实验的全部源码位于 [`labs/lab04_mempool/`](../../labs/lab04_mempool/)：

```text
labs/lab04_mempool/
├── CMakeLists.txt          # 构建 craft_mempool 静态库、test_mempool 与 CTest 注册
├── include/
│   └── mempool.h           # 公共不透明句柄 API、统计结构、C23 static constexpr 常量与定宽枚举
├── src/
│   └── mempool.c           # 纯 mmap/munmap Slab 分配器与大块直通实现（零 malloc 依赖）
├── tests/
│   └── test_mempool.c      # 8 组全覆盖单元测试 + 性能与 RSS 基准对比程序
└── debug_exercise.md       # 3 个底层实战排错与硬件观测演练
```

### 2.1 头文件与核心 API 契约（`include/mempool.h`）

| API                                            | 核心职责与不变量                                                                                                                                                                                                   |
|:-----------------------------------------------|:-------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------|
| `craft_mempool_create(bool enable_guard)`      | 通过匿名 `mmap` 初始化单线程控制块与 9 个尺寸类缓存（非线程安全）；`[[nodiscard]]` 强制调用方判空                                                                                                                  |
| `craft_mempool_alloc(pool, size)`              | `<= 4'096 B` 走 Slab O(1) 路径（守卫模式下校验 `8..class_size-1` 字节 `0xFE` 毒药，异常报 `CRAFT_MEMPOOL_ERR_UAF_POISON_CORRUPTED`）；`> 4'096 B` 走直通 `mmap` 路径；所有返回指针严格 `alignof(max_align_t)` 对齐 |
| `craft_mempool_calloc(pool, nmemb, size)`      | 先校验 `size > SIZE_MAX / nmemb` 防乘法溢出，再仅清零 `nmemb * size` 字节（精准保护紧贴其后的红区金丝雀！）                                                                                                        |
| `craft_mempool_free(pool, ptr)`                | 严格 O(1) 归还；校验魔数、状态机防 Double-Free、校验红区金丝雀防溢出（自定义回调返回时将受损槽位隔离 Quarantine）；`ptr == nullptr` 安全无操作                                                                     |
| `craft_mempool_shrink(pool)`                   | 遍历所有尺寸类的 `empty` 链表批量 `munmap`，返回精确归还给操作系统的字节数                                                                                                                                         |
| `craft_mempool_stats(pool)`                    | 返回 `total_slabs`、`active_allocs`、`total_bytes_mapped`、`bytes_in_use`、`large_allocs`、`peak_bytes_in_use` 快照                                                                                                |
| `craft_mempool_set_err_handler(pool, handler)` | 注册或重置内存违例回调函数（传 `nullptr` 恢复默认打印诊断并 `abort()`，供单元测试验证拦截逻辑）                                                                                                                    |
| `craft_mempool_destroy(pool)`                  | 无条件 `munmap` 全部 Slab、全部大块以及控制块自身，彻底零泄漏                                                                                                                                                      |

### 2.2 本实验重点展示的 Modern C23 工程特性

- **编译期类型安全常量**：头文件全部使用 `static constexpr`（如 `CRAFT_MEMPOOL_SLAB_SIZE = 65'536`、
  `CRAFT_MEMPOOL_REDZONE_CANARY = 0xDE'AD'BE'EF'CA'FE'BA'BEULL`），配合单引号数字分隔符大幅提升大数与十六进制可读性。
- **定宽底层类型枚举**：`enum craft_mempool_err : uint8_t` 用于违例回调错误码；`enum slot_state : uint8_t` 与
  `enum slot_kind : uint8_t` 精确锁定枚举内存宽度为 1 字节，直接嵌入紧凑的 16 字节 `slot_header_t`。
- **原生关键字与零初始化**：全程使用 `nullptr`、`bool`/`true`/`false`、`alignas`/`alignof`、`static_assert(expr)`、`auto`、
  `{}` 零初始化与 `[[nodiscard]]`/`[[maybe_unused]]` 属性。
- **严格指针安全**：所有地址偏移计算一律先显式转换为 `uint8_t *` 或 `const uint8_t *`，绝不依赖非标准的 `void *`
  指针算术；红区金丝雀通过 `memcpy` 读写，零未定义行为。

---

## 3. 构建、运行与测试解读

### 3.1 Debug 与 Release 双模式编译

```bash
# 1. 仓库根目录 Debug 模式（带调试符号，产物位于 build/bin/test_mempool 与 build/lib/libcraft_mempool.a）
cmake -B build -G Ninja -DCMAKE_BUILD_TYPE=Debug -DCMAKE_C_COMPILER=gcc-14
cmake --build build --target test_mempool -j
ctest --test-dir build -R lab04_mempool_test --output-on-failure

# 2. 仓库根目录 Release 模式（-O3 优化；基准测试门控在 --bench 与 -DCRAFT_BENCHMARKS=ON 之后！）
cmake -B build-release -G Ninja -DCMAKE_BUILD_TYPE=Release -DCMAKE_C_COMPILER=gcc-14 -DCRAFT_BENCHMARKS=ON
cmake --build build-release --target test_mempool -j
ctest --test-dir build-release -R lab04_mempool_bench --output-on-failure -V
# 或直接运行：./build-release/bin/test_mempool --bench

# 3. 开启 ASan + UBSan 严格验证
cmake -B build-asan -G Ninja -DCMAKE_BUILD_TYPE=Debug -DCMAKE_C_COMPILER=gcc-14 -DCRAFT_ENABLE_ASAN=ON
cmake --build build-asan --target test_mempool -j
ctest --test-dir build-asan -R lab04_mempool_test --output-on-failure
```

> 若希望仅针对 `lab04_mempool` 独立构建，也可在仓库根目录执行
> `cmake -S labs/lab04_mempool -B build-lab04 -DCMAKE_BUILD_TYPE=Release -DCMAKE_C_COMPILER=gcc-14 && cmake --build build-lab04 -j && ./build-lab04/test_mempool --bench`。

> [!WARNING]
> **切勿在 Debug (`-O0`) 模式下对比性能基准！** 未开启优化时，函数调用与局部变量读写未内联，无法反映 `craft_mempool` 与
`glibc malloc`（系统 `libc.so.6` 是 `-O2` 编译产物）的真实差距。基准测试务必使用 `-DCMAKE_BUILD_TYPE=Release`！

### 3.2 8 组单元测试覆盖清单

| 测试函数                                | 验证的核心不变量                                                                                                                                                                           |
|:----------------------------------------|:-------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------|
| `test_null_and_edge_cases()`            | `nullptr` 安全防御、0 字节分配对齐与释放、`calloc`/`alloc` 的 `SIZE_MAX` 整数溢出拦截                                                                                                      |
| `test_all_size_classes()`               | 覆盖全部 9 个尺寸类的边界值（`1, 15, 16, 17, ..., 4095, 4096`），同时校验无守卫与守卫双模式数据无相互覆盖                                                                                  |
| `test_alignment()`                      | 遍历 `0..8192` 步长 13 字节，断言每个指针满足 `(uintptr_t)p % alignof(max_align_t) == 0`                                                                                                   |
| `test_calloc_zeroing()`                 | 先涂脏槽位再释放，利用 LIFO 复用到同一槽位验证 `calloc` 彻底清零且不破坏红区金丝雀                                                                                                         |
| `test_large_allocations()`              | 验证 `4'097 B` ~ `1 MiB` 大块直通 `mmap` 的读写完整性及 `large_allocs`/`total_bytes_mapped` 精准归零                                                                                       |
| `test_multi_slab_and_shrink()`          | 4096B 桶连续申请 50 个对象强制分裂出 4 个 Slab（3 满 + 1 半满），全部释放后验证 `shrink()` 精确回收全部映射字节                                                                            |
| `test_stress_shuffle()`                 | 确定性 `xorshift64` 伪随机执行 `40'000` 次小块+大块混合乱序申请/校验/释放与周期 `shrink()`                                                                                                 |
| `test_guard_double_free_and_overflow()` | 注册测试拦截回调，验证 20B/64B 越界与 5000B 大块越界、Double-Free、受损槽位隔离（Quarantine）以及 `8..class_size-1` 字节 UAF 毒药篡改（`CRAFT_MEMPOOL_ERR_UAF_POISON_CORRUPTED`）100% 捕获 |

---

## 4. 排错指南与常见疑难排查

### 4.1 如何用 GDB 检查自定义 Slab 与 Slot 元数据？

当 `enable_guard = true` 捕获到越界写并触发 `abort()` 时，在 GDB 中可直接反推槽位头与所属 Slab：

```gdb
(gdb) bt
(gdb) frame <N>                               # 根据 bt 输出切到 craft_mempool_free 栈帧
(gdb) p *(slot_header_t *)((uint8_t *)ptr - 16)
(gdb) p *(slab_t *)(((slot_header_t *)((uint8_t *)ptr - 16))->owner)
(gdb) p pool->stats
(gdb) x/8bx (uint8_t *)ptr + hdr->req_size    # 直接以字节查看被踩坏的 8 字节红区金丝雀!
```

### 4.2 为什么 Valgrind 对自定义 `mmap` 内存池的细粒度越界“看不见”？

Valgrind Memcheck 默认只拦截标准库的 `malloc`/`free`。由于 `craft_mempool` 直接通过 `mmap` 申请 64 KiB
大页并在内部自主切分，Valgrind 认为整块 64 KiB 都是“已合法分配的”，因此无法自动察觉同一个 Slab 内相邻槽位间的越界写！
这正是我们亲手实现 **`enable_guard` 红区金丝雀 + 毒药填充 + 状态机** 的核心价值：无需任何外部插桩工具，内存池自身就能在微秒级定位页内
1 字节越界写与 Double-Free！

### 4.3 如何在生产压测中验证绝对零内存泄漏？

双重交叉验证：

1. **逻辑层**：释放完业务对象并调用 `craft_mempool_shrink(pool)` 后，断言
   `stats.active_allocs == 0 && stats.total_slabs == 0 && stats.large_allocs == 0 && stats.total_bytes_mapped == 0`。
2. **内核 VMA 层**：调用 `craft_mempool_destroy(pool)` 前后分别比对 `wc -l /proc/<pid>/maps` 与
   `/proc/<pid>/smaps_rollup` 的 `Anonymous`/`Private_Dirty`/`Rss`，确认所有 64 KiB 匿名 VMA 均已从内核地址空间彻底抹除。

---

下一步：请打开 [`labs/lab04_mempool/debug_exercise.md`](../../labs/lab04_mempool/debug_exercise.md)，亲手完成按需分页、红区越界捕获与多核伪共享
3 项硬核排错实验！

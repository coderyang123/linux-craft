# 阶段四（第 12~15 周）：Linux 内存管理深度剖析与高性能 Slab 内存池实战

> **阶段定位**：打通从 CPU 硬件 MMU/TLB/多级页表、Linux 虚拟内存子系统（VMA/按需分页/系统调用）、glibc `ptmalloc2` 内部机理，到使用纯
> Modern C23 构建单线程多尺寸分级 Slab 内存池（`lab04_mempool`）的完整底层链路。
>
> **练习模式**：不同于阶段二（TDD 留空骨架），**阶段三至阶段九**采用 **完整参考实现 walkthrough + 故障排错实验（
> `debug_exercise.md`）+ 进阶拓展挑战** 模式。

---

## 学习路线与文档导航

|  周次   | 理论手册                                                                   | 核心硬核主题                                                                                                                               | 关键交付与技能                                                           |
|:-------:|:---------------------------------------------------------------------------|:-------------------------------------------------------------------------------------------------------------------------------------------|:-------------------------------------------------------------------------|
| **W12** | [week12_virtual_memory_and_paging.md](week12_virtual_memory_and_paging.md) | x86-64 四级页表、MMU & TLB、HugePages、按需分页（`minflt`/`majflt`）、`/proc/<pid>/smaps`、`brk` vs `mmap`/`munmap`/`madvise`              | 精准区分 VSS/RSS/PSS/USS；用 C23 直接操控匿名页与物理页回收              |
| **W13** | [week13_allocator_internals.md](week13_allocator_internals.md)             | glibc `ptmalloc2`（Arena/Chunk/Tcache/Fastbins/Bins）、内外部碎片与锁竞争、L1/L2/L3 与 64B 缓存行、伪共享（False Sharing）、幂次对齐位运算 | 洞悉通用 `malloc` 瓶颈；用 `alignas(64)` 根除多核缓存行乒乓              |
| **W14** | [week14_slab_mempool_design.md](week14_slab_mempool_design.md)             | 多尺寸分级（16B~4KiB + 大块直通 `mmap`）、64 KiB Slab 元数据与三链表状态机、O(1) 侵入式空闲链表、红区金丝雀防御与 `shrink()` 回收          | 独立设计零泄漏、严格 16B 对齐、具备越界与 Double-Free 检测的 Slab 分配器 |
| **W15** | [week15_lab04_mempool_guide.md](week15_lab04_mempool_guide.md)             | 微基准测试方法论（`CLOCK_MONOTONIC`、预热、防 DCE、RSS 观测）、`lab04_mempool` 逐模块精读与排错指南                                        | 完成单元测试、压力测试与 `craft_mempool` vs `malloc` 性能量化对比        |

---

## 实验项目导航：`labs/lab04_mempool`

- **构建配置**：[`labs/lab04_mempool/CMakeLists.txt`](../../labs/lab04_mempool/CMakeLists.txt)（静态库 `craft_mempool` +
  测试与基准程序 `test_mempool` + CTest 用例 `lab04_mempool_test`）
- **公共头文件**：[`labs/lab04_mempool/include/mempool.h`](../../labs/lab04_mempool/include/mempool.h)
- **核心实现**：[`labs/lab04_mempool/src/mempool.c`](../../labs/lab04_mempool/src/mempool.c)
- **单元测试与基准**：[`labs/lab04_mempool/tests/test_mempool.c`](../../labs/lab04_mempool/tests/test_mempool.c)
- **排错与观测演练**：[`labs/lab04_mempool/debug_exercise.md`](../../labs/lab04_mempool/debug_exercise.md)

---

## 快速构建与验证

顶层 `CMakeLists.txt` 已默认启用 `labs/lab04_mempool`（产物输出至 `build/bin/test_mempool` 与
`build/lib/libcraft_mempool.a`）。性能基准已门控在 `--bench` 与 `-DCRAFT_BENCHMARKS=ON`（`lab04_mempool_bench`
）之后，日常单元测试默认不跑耗时压测：

```bash
# 1. 仓库根目录统一构建并运行单元测试（Debug 模式）
cmake -B build -G Ninja -DCMAKE_BUILD_TYPE=Debug -DCMAKE_C_COMPILER=gcc-14
cmake --build build --target test_mempool -j
ctest --test-dir build -R lab04_mempool_test --output-on-failure -V

# 2. 运行性能基准（务必使用 Release 或 RelWithDebInfo 模式，并传 --bench 或开启 CRAFT_BENCHMARKS）
cmake -B build-release -G Ninja -DCMAKE_BUILD_TYPE=Release -DCMAKE_C_COMPILER=gcc-14 -DCRAFT_BENCHMARKS=ON
cmake --build build-release --target test_mempool -j
ctest --test-dir build-release -R lab04_mempool_bench --output-on-failure -V
# 或直接运行：./build-release/bin/test_mempool --bench

# 3. 若仅需独立构建 lab04_mempool（请在仓库根目录执行）：
cmake -S labs/lab04_mempool -B build-lab04 -DCMAKE_BUILD_TYPE=Release -DCMAKE_C_COMPILER=gcc-14
cmake --build build-lab04 -j
ctest --test-dir build-lab04 --output-on-failure -V
```

---

## 阶段四验收清单

- [ ] 能在白板上完整画出 x86-64 48 位虚拟地址经 `PGD -> PUD -> PMD -> PTE -> 4 KiB Frame` 的翻译过程，并说明 TLB 与 2 MiB
  HugePage 如何加速转换。
- [ ] 能通过 `/proc/<pid>/maps`、`/proc/<pid>/smaps` 与 `getrusage()` 准确诊断进程的 VSS、RSS、PSS、USS 以及次缺页/主缺页来源。
- [ ] 能解释 glibc `ptmalloc2` 中 `tcache`、`fastbins`、`unsorted/small/large bins` 与 `mmap` 阈值的分工，并指出高频小对象场景下的性能痛点。
- [ ] 能用 `alignas(64)` 消除多核伪共享，并熟练使用 `align_up(n, align) = (n + align - 1) & ~(align - 1)` 与
  `static_assert` 保证编译期内存布局不变量。
- [ ] 完整通过 `test_mempool` 的全部 8 组单元测试（`nullptr`/边界溢出防御、全尺寸类、16B 对齐、`calloc` 清零、大块 `mmap`、多
  Slab `shrink()` 回收、随机压测、红区金丝雀越界与 Double-Free 拦截）并完成 `debug_exercise.md` 的 3 项实战演练。

---

**上一阶段**：[阶段三：Linux 核心系统编程](../stage03_sysprog/README.md) ·
**下一阶段**：[阶段五：Linux 多线程并发、C23 原子内存模型与工作窃取线程池](../stage05_threads/README.md)

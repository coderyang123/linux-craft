# 阶段四（第十二周）：Linux 虚拟内存、多级页表与内存系统调用深度剖析

> **模块目标**：透彻理解 x86-64 四级页表寻址、MMU/TLB 硬件缓存与 HugePages 加速原理；掌握 Linux 按需分页（Demand
> Paging）、次/主缺页异常以及 `/proc/<pid>/maps` 与 `smaps` 的核心指标；精通 `brk` 与匿名 `mmap`/`munmap`/`madvise`
> 的底层控制权，完成从 JVM 托管堆到 Linux 原生虚拟内存的认知跃迁。

---

## 1. 虚拟内存全景与 x86-64 四级页表翻译

在 Linux 中，每个进程都独享一片连续、私有的 **虚拟地址空间（Virtual Address Space）**。程序代码中看到的指针（如
`0x7f8a'1234'5000`）全部是 **虚拟地址（VA）**，而非内存条上的物理地址（PA）。将虚拟地址翻译为物理地址的工作，由 CPU 内部的
**内存管理单元（MMU）** 配合内核维护的 **多级页表（Page Tables）** 自动完成。

### 1.1 为什么必须采用多级页表？

在 64 位架构下，主流 x86-64 CPU 使用 48 位规范虚拟地址（256 TiB 可寻址空间），按 4 KiB（$2^{12}$
字节）分页共有 $2^{36} = 68\text{B}$ 个虚拟页。如果采用单级线性数组存储页表项（每项 8 字节）， **仅单个进程的页表就需要 512
GiB 物理内存**！

多级页表本质上是一棵 **稀疏前缀树（Radix Tree）**：只为进程真正映射的虚拟地址区间分配下级页表页，未映射的空白区域在上级页表项中标记为
`Present = 0`，彻底省去整棵子树的内存。

### 1.2 x86-64 48 位虚拟地址四级页表走查（Page Table Walk）

Linux 内核在逻辑上抽象了 5 级页表（`PGD -> P4D -> PUD -> PMD -> PTE`）；在标准 48 位地址模式下 `P4D` 折叠为 0 位（与 `PGD`
合并），硬件实际走查 **4 级（每级 9 位索引，512 项 × 8B = 4 KiB 恰好占满 1 个物理页）**，外加 12 位页内偏移：

```text
63           48 47        39 38        30 29        21 20        12 11          0
+--------------+------------+------------+------------+------------+------------+
|  Sign Extend |  PGD Index |  PUD Index |  PMD Index |  PTE Index | Page Offset|
|   (16 bits)  |  (9 bits)  |  (9 bits)  |  (9 bits)  |  (9 bits)  |  (12 bits) |
+--------------+-----+------+-----+------+-----+------+-----+------+-----+------+
                     |            |            |            |            |
   CR3 Register      |            |            |            |            |
   (PGD 物理基址)     |            |            |            |            |
        |            v            |            |            |            |
        +-----> +---------+       |            |            |            |
                |   PGD   |       |            |            |            |
                | (P4D折叠)|       |            |            |            |
                +----+----+       |            |            |            |
                     | 物理基址     v            |            |            |
                     +------> +---------+      |            |            |
                              |   PUD   |      |            |            |
                              +----+----+      |            |            |
                                   | 物理基址    v            |            |
                                   +------> +---------+     |            |
                                            |   PMD   |     |            |
                                            +----+----+     |            |
                                                 | 物理基址   v            |
                                                 +------> +---------+    |
                                                          |   PTE   |    |
                                                          +----+----+    |
                                                               | 4KiB帧基址
                                                               v         v
                                                     +--------------------+
                                                     | 物理页框 (4 KiB RAM)|
                                                     | PA = PFN<<12 | Off |
                                                     +--------------------+
```

每一级页表项（64-bit Entry）除了存储下一级页表或物理页框的基址（PFN）外，还编码了硬件强制执行的权限位：

- `P (Present, bit 0)`：该页是否在物理内存中；若为 `0`，CPU 立即触发 `#PF`（Page Fault）异常陷入内核。
- `R/W (Read/Write, bit 1)`：为 `0` 表示只读；向只读页写入会触发保护异常（也是 Copy-on-Write 的硬件基础）。
- `U/S (User/Supervisor, bit 2)`：隔离 Ring 3 用户态与 Ring 0 内核页。
- `PS (Page Size, bit 7)`：若在 PMD 置 1，直接指向 **2 MiB HugePage**；若在 PUD 置 1，直接指向 **1 GiB HugePage**。
- `NX (No-Execute, bit 63)`：禁止将堆栈/数据页作为指令执行，阻断缓冲区溢出 Shellcode 注入。

### 1.3 MMU、TLB 硬件快表与 HugePages

若每次内存访问都要走查 4 级页表，1 次指令访存就会退化为 **5 次物理内存访问**（4 次读页表 + 1 次读数据），性能完全不可接受。

为此，MMU 内部集成了高速全相联缓存 —— **TLB（Translation Lookaside Buffer，转译后备缓冲器）**：

```text
CPU 发出虚拟地址 VA (VPN | Offset)
             |
             v
    +------------------+    Hit (~1 CPU cycle)
    |     L1/L2 TLB    | -------------------------> 直接拼接 PFN | Offset -> 访问 L1 Cache / RAM
    +------------------+
             |
             | Miss (~15 ~ 100+ cycles)
             v
    +------------------+
    | 硬件 Page Walker  | ---> 依次访存 PGD -> PUD -> PMD -> PTE ---> 回填 TLB ---> 访问目标数据
    +------------------+
             |
             | 若 Present==0 或权限违例
             v
    +------------------+
    | 触发 #PF 缺页异常  | ---> 陷入 Ring 0 内核 do_page_fault()
    +------------------+
```

**TLB 覆盖率（TLB Reach）瓶颈与 HugePages**：
假设 L1 dTLB 有 64 个表项、L2 STLB 有 1536 个表项：

- 使用标准 **4 KiB 页** 时，L2 STLB 最多仅覆盖 $1536 \times 4\text{ KiB} = 6\text{ MiB}$ 内存！对于 Redis / 数据库 /
  高性能内存池等动辄几十 GiB 的热数据工作集，随机访存将触发灾难性的 TLB Miss 风暴。
- 启用 **2 MiB HugePages**（PMD 项置 `PS=1`，跳过 PTE 层，页内偏移扩展为 21 位）后：
    1. 同样 1536 个 TLB 表项可覆盖 **$3\text{ GiB}$** 热内存（TLB Reach 扩大 **512 倍**）！
    2. 即使发生 TLB Miss，页表走查也从 4 级缩短为 3 级，且省去海量 PTE 页表自身的内存占用。
- Linux 提供两种使用方式：
    - **显式大页（`hugetlbfs` / `MAP_HUGETLB`）**：需管理员预先通过 `/proc/sys/vm/nr_hugepages` 预留，物理内存锁定不可换出，适合数据库与
      DPDK。
    - **透明大页（THP, Transparent HugePages）**：内核后台线程 `khugepaged` 自动将连续 2 MiB 对齐的匿名页合并为大页；可通过
      `madvise(addr, len, MADV_HUGEPAGE)` 向内核精准建议开启大页。

---

## 2. 按需分页、缺页异常与 `/proc` 进程内存画像

### 2.1 按需分页（Demand Paging）与次缺页 vs 主缺页

当你通过 `mmap` 申请 64 MiB 匿名内存时，Linux 内核 **绝不会**当场从物理页分配器（Buddy System）切出 16'384
个物理页框。内核只做一件事：在进程描述符 `task_struct->mm` 的红黑树/Maple Tree 中插入一个 `vm_area_struct`
（VMA），记录起止虚拟地址与读写权限，耗时仅微秒级。

真正分配物理页发生在程序 **首次读写该虚拟页**的瞬间：

| 缺页类型             | 英文名 / 指标               | 触发场景与内核处理路径                                                                                                                                                                           |       典型耗时       |
|:---------------------|:----------------------------|:-------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------|:--------------------:|
| **次缺页（软缺页）** | Minor Page Fault (`minflt`) | **无需磁盘 I/O**：<br>1. 匿名内存首次写入（分配清零物理页并填补 PTE）<br>2. Copy-on-Write（`fork` 后子进程写共享页，复制私有页框）<br>3. 文件映射页已驻留在内核 Page Cache 中，仅需建立 PTE 映射 | 1 ~ 3 $\mu\text{s}$  |
| **主缺页（硬缺页）** | Major Page Fault (`majflt`) | **必须触发块设备 I/O**：<br>1. `mmap` 映射的磁盘文件页不在 Page Cache 中，需从 SSD/HDD 读入<br>2. 匿名页此前被交换到 Swap 分区，现需从磁盘换回 RAM                                               | 0.1 ~ 10 $\text{ms}$ |
| **非法缺页**         | Invalid Page Fault          | 访问未在任何 VMA 登记的野指针（如 `nullptr` 解引用），或向只读代码段/Guard Page 写入 -> 内核向进程发送 **`SIGSEGV`** 信号                                                                        |       进程崩溃       |

> [!TIP]
> 在后续 `lab04_mempool` 基准测试中，我们必须先执行 **Warm-up 预热阶段**，让所有 64 KiB Slab 页面完成首次触碰（First-Touch）并触发完
`minflt`，才能测得内存池稳定运行时的真实热路径纳秒级延迟！

### 2.2 深度解读 `/proc/<pid>/maps` 与 `/proc/<pid>/smaps`

Linux 内核通过 `/proc/<pid>/maps` 实时暴露进程的每一条 VMA 记录：

```text
地址区间                   权限  偏移     设备   Inode   映射来源
55c8a1000000-55c8a1004000 r-xp 00001000 08:20  131088  /path/to/test_mempool  # 代码段 (.text)
55c8a2a10000-55c8a2a31000 rw-p 00000000 00:00  0       [heap]                 # brk 传统堆区
7f9a10000000-7f9a10010000 rw-p 00000000 00:00  0                              # 匿名 mmap (我们的 64 KiB Slab!)
7f9a10200000-7f9a10380000 r-xp 00028000 08:20  262151  /lib/x86_64-linux-gnu/libc.so.6
7ffc4b0e0000-7ffc4b101000 rw-p 00000000 00:00  0       [stack]                # 主线程栈
```

而排查生产环境“内存到底去哪了”必须看 `/proc/<pid>/smaps`（或汇总版 `/proc/<pid>/smaps_rollup`），精准区分以下四大核心指标：

| 指标          | 全称                  | 物理含义                                                                                   | 工程排障意义                                                                          |
|:--------------|:----------------------|:-------------------------------------------------------------------------------------------|:--------------------------------------------------------------------------------------|
| **VSS / VSZ** | Virtual Set Size      | 进程所有 VMA 的虚拟地址总跨度（含未触碰的 `mmap`、共享库、Guard Page）                     | **不能反映真实物理内存消耗**；多线程下因 glibc Arena 与线程栈常高达数 GiB             |
| **RSS**       | Resident Set Size     | 当前真实驻留在物理 RAM 中的页总和（含共享库 `libc.so` 等共享页的**全额**）                 | 最常用监控指标；但将多进程 RSS 直接相加会重复计算共享内存，导致总和大于物理内存       |
| **PSS**       | Proportional Set Size | 独占物理页 + 共享物理页按**共享进程数均摊**（若 10 个进程共享 2 MiB `libc`，各计 200 KiB） | 评估整机多进程真实物理内存占用的**黄金指标**，全系统所有进程 PSS 之和约等于总消耗内存 |
| **USS**       | Unique Set Size       | **完全由本进程独占**的物理内存（`Private_Clean + Private_Dirty`）                          | 杀死该进程后可**立刻归还给操作系统的净物理内存**，定位单进程内存泄漏的首选指标        |

---

## 3. Linux 虚拟内存核心系统调用：`brk` vs `mmap` / `munmap` / `madvise`

用户态程序（以及 glibc `malloc`、jemalloc、我们的 `craft_mempool`）向 Linux 内核索要和归还内存，全部归结为两套底层系统调用：

### 3.1 `brk` / `sbrk`：单向伸缩的传统堆边界

```text
低地址                                                              高地址
+---------+---------+---------+-----------------------+---->           +-------+
|  .text  |  .data  |  .bss   |         [heap]        |  brk 指针      | stack |
+---------+---------+---------+-----------------------+---->           +-------+
                              ^                       ^
                           start_brk                 brk
```

- `brk` 仅仅移动数据段末尾的单一边界指针（Program Break）。
- **致命缺陷（顶部钉子效应 / Heap Fragmentation）**：假设通过 `brk` 向上扩张了 100 MiB 堆内存，即使低地址的 99.9 MiB 已全部
  `free`，只要最高地址末尾还有 **区区 16 字节**对象存活，`brk` 指针就无法回缩，整整 100 MiB 物理内存被“钉死”在进程中无法归还
  OS！

### 3.2 匿名 `mmap` + `munmap` + `madvise`：现代分配器的基石

匿名私有映射（`MAP_PRIVATE | MAP_ANONYMOUS`）在虚拟地址空间的 `mmap` 映射区（位于堆与栈之间）申请相互独立的 VMA 块：

- 每一块 64 KiB Slab 或大块内存都是 **独立生命周期**的映射，空闲时可以随时精准 `munmap(addr, len)` 立即归还内核，完全不受其他存活对象牵制！
- Linux 内核保证匿名 `mmap` 首次触碰到的物理页 **严格全零初始化**（安全隔离，防止泄露前一个进程的残留数据）。
- `madvise(addr, len, MADV_DONTNEED)` 提供了比 `munmap` 更轻量的“保地址、还物理页”能力：内核立即丢弃该区间对应的物理页帧并清零
  PTE，保留 VMA 不变（无需反复修改内核 VMA 树），下次写入时再次按需触发零页分配。

#### Pure C23 匿名 `mmap` 与 `madvise` 操作示范

```c
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <sys/mman.h>
#include <unistd.h>

static constexpr size_t REGION_BYTES = 65'536;  // 64 KiB (16 × 4 KiB pages)

int main() {
    void *mem = mmap(
        nullptr,
        REGION_BYTES,
        PROT_READ | PROT_WRITE,
        MAP_PRIVATE | MAP_ANONYMOUS,
        -1,
        0);
    if (mem == MAP_FAILED) {
        perror("mmap failed");
        return 1;
    }

    // 显式转换为 uint8_t * 进行字节偏移运算（严禁对 void * 做指针算术）
    auto bytes = (uint8_t *)mem;
    bytes[0] = 0x5AU;
    bytes[REGION_BYTES - 1] = 0xA5U;

    // 立即归还物理页给 OS，同时保留虚拟地址空间；下次读取将重新获得全零页
    if (madvise(mem, REGION_BYTES, MADV_DONTNEED) != 0) {
        perror("madvise failed");
    }

    // 彻底销毁 VMA 与页表映射
    if (munmap(mem, REGION_BYTES) != 0) {
        perror("munmap failed");
        return 1;
    }
    return 0;
}
```

---

## 4. Java/JVM 开发者心智转换对照：托管堆 GC vs Linux 原生虚拟内存

| 维度             | Java / JVM (G1 / ZGC) 视角                                                                | Linux Native (C23 + `mmap`) 底层视角                                                                              |
|:-----------------|:------------------------------------------------------------------------------------------|:------------------------------------------------------------------------------------------------------------------|
| **内存申请边界** | 启动时通过 `-Xms`/`-Xmx` 一次性向 OS 预订连续大堆，由 JVM 内部切分                        | 按需调用 `mmap` 向内核申请 64 KiB Slab 或大块 VMA，零预估上限负担                                                 |
| **分配路径**     | 线程本地分配缓冲区（TLAB）内指针碰撞（Bump-the-Pointer），极快但强依赖后续压缩 GC         | 尺寸分级 Slab + O(1) 侵入式空闲链表出栈，分配/释放均无 GC 扫描代价                                                |
| **内存回收机制** | 后台并发标记 + 整理（STW 停顿或读屏障开销），归还物理内存依赖 `-XX:ZUncommitDelay` 等策略 | **确定性 O(1) 手动回收**：对象释放即刻归还 Slab，`craft_mempool_shrink()` 立刻 `munmap` 降低 RSS                  |
| **内存安全边界** | 数组访问自动插入边界检查指令，越界抛出 `ArrayIndexOutOfBoundsException`                   | 硬件仅以 4 KiB 页粒度保护（`#PF` -> `SIGSEGV`）；页内越界需依靠分配器红区金丝雀（Redzone Canary）与 ASan 主动拦截 |
| **内存监控工具** | `jstat -gc`、JFR、VisualVM（看 Eden / Old Gen / Metaspace）                               | `/proc/<pid>/maps`、`/proc/<pid>/smaps`（看 VSS/RSS/PSS/USS）、`getrusage()`（看 `minflt`/`majflt`）              |

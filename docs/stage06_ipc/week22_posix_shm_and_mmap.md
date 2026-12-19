# 阶段六（第 22 周）：POSIX 共享内存、`mmap` 零拷贝物理页映射与跨进程 ABI 安全

> **模块目标**：透彻理解 Linux `/dev/shm` tmpfs 与 MMU 页表共享机制，掌握 `shm_open` -> `ftruncate` ->
> `mmap(MAP_SHARED)` -> `shm_unlink` 完整生命周期，并建立严格的跨进程共享内存 ABI 设计规范。

---

## 1. 共享内存的内核真相：两套页表指向同一组物理页帧

Linux 中，“共享内存”并不是什么神秘的独立硬件区域，它的本质非常朴素： **两个毫无亲缘关系的进程，通过各自的 MMU
多级页表（PML4 -> PDPT -> PD -> PT），将各自不同的虚拟地址区间，映射到了完全相同的物理 RAM 页帧上。**

在现代 Linux 中，POSIX 共享内存（`shm_open`）直接构建在挂载于 **`/dev/shm`** 的 **`tmpfs`**（内存文件系统）之上：

```
进程 A (生产者 Producer)                                 进程 B (消费者 Daemon)
+-----------------------------+                         +-----------------------------+
| 虚拟地址空间 (VA_A)          |                         | 虚拟地址空间 (VA_B)          |
|  0x7f10_2000_0000 (4 KiB)  |                         |  0x7f99_8000_0000 (4 KiB)  |
|  0x7f10_2000_1000 (4 KiB)  |                         |  0x7f99_8000_1000 (4 KiB)  |
+--------------+--------------+                         +--------------+--------------+
               |                                                       |
               ▼ (MMU 查进程 A 页表)                                    ▼ (MMU 查进程 B 页表)
+--------------+--------------+                         +--------------+--------------+
| 进程 A PTE (Page Table)      |                         | 进程 B PTE (Page Table)      |
|  VA 0x7f10..0000 -> PFN 0x4A|                         |  VA 0x7f99..0000 -> PFN 0x4A|
|  VA 0x7f10..1000 -> PFN 0x8F|                         |  VA 0x7f99..1000 -> PFN 0x8F|
+--------------+--------------+                         +--------------+--------------+
               |                                                       |
               +--------------------+             +--------------------+
                                    ▼             ▼
                        +-------------------------------------+
                        |  /dev/shm/craft_shm_logger (tmpfs)  |
                        |  VFS inode -> address_space 页缓存   |
                        |                                     |
                        |  [物理帧 PFN 0x4A] [物理帧 PFN 0x8F] |
                        |       (位于物理 RAM 与 L1/L2/L3)     |
                        +-------------------------------------+
```

### 三个必须铭记的硬件事实

1. **虚拟地址几乎必然不同**：进程 A 的 `mmap()` 可能返回 `0x7f10_2000_0000`，而进程 B 的 `mmap()` 可能返回
   `0x7f99_8000_0000`（受 ASLR 地址空间随机化影响）。但它们指向的是 **同一块物理内存**！
2. **CPU 缓存一致性自动保障可见性**：当进程 A 在核心 0 写入某字节时，写入首先进入核心 0 的 L1 Cache；当进程 B 在核心 3
   读取对应地址时，硬件的 **MESI 缓存一致性协议** 自动跨核同步缓存行， **完全不需要触发任何系统调用**。
3. **缺页异常（Demand Paging）按需分配**：刚调用 `ftruncate()` 和 `mmap()` 时，内核并未立刻填满所有物理页帧；首次读写某一 4
   KiB 页时触发一次轻微缺页中断（Minor Page Fault），内核为 tmpfs 分配物理页并填入 PTE，之后所有访问纯硬件直达！

---

## 2. 为什么共享内存能实现真正的零拷贝（Zero-Copy IPC）？

对比向日志守护进程发送 1 条 256 字节日志的数据通路：

```
方案一：通过 Pipe / UDS 发送日志（每条日志 2 次用户/内核态切换 + 2 次内存拷贝）
  Producer 组装文本
     └──> write()/send() [陷入 Ring 0]
            └──> copy_from_user() 拷贝到内核 sk_buff / pipe_buffer
                   └──> 进程调度切换到 Daemon
                          └──> read()/recv() [陷入 Ring 0]
                                 └──> copy_to_user() 拷贝到 Daemon 缓冲区

方案二：POSIX 共享内存（热路径 0 次系统调用 + 0 次内核中转拷贝）
  Producer 通过原子索引直接写入 mmap 映射槽位 (纯 Ring 3 访存指令)
     └──> Daemon 直接从同一物理页读取该槽位 (纯 Ring 3 访存指令)
            └──> 攒够 64 KiB 批量一次 write() 落盘
```

**性能量化差异**：

- 单次 `write()` + `read()` 跨进程系统调用开销约 `2 ~ 5 us`（受 Meltdown/Spectre 页表隔离 KPTI 影响更甚），吞吐上限通常在
  `20 ~ 50 万条/秒`。
- 共享内存无锁写入热路径仅需 `30 ~ 80 ns`（无 Ring 3 -> Ring 0 陷入），多核并发可轻松突破 **`500 万 ~ 2'000 万条/秒`**！

---

## 3. POSIX 共享内存完整四步生命周期

POSIX 共享内存标准 API 极度简洁，仅由 4 个核心操作构成：

```
创建方 (Creator / Daemon):
  shm_open("/name", O_CREAT | O_EXCL | O_RDWR, 0660)
     ──> ftruncate(fd, map_size)        // 必须扩容！否则文件大小为 0，访存立即 SIGBUS！
     ──> mmap(nullptr, map_size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0)
     ──> close(fd)                      // mmap 成功后内核 VMA 已持有引用，可立刻关闭 fd
     ──> 初始化头结构体与数据区
     ──> [业务运行期直接读写内存...]
     ──> munmap(ptr, map_size)
     ──> shm_unlink("/name")            // 从 /dev/shm 目录摘除名字

接入方 (Client / Producer):
  shm_open("/name", O_RDWR, 0)
     ──> fstat(fd, &st)                 // 防御性校验 st.st_size >= 期望大小，杜绝 SIGBUS！
     ──> mmap(nullptr, map_size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0)
     ──> close(fd)
     ──> 校验 magic / version / ready 握手位
     ──> [业务运行期直接读写内存...]
     ──> munmap(ptr, map_size)          // Client 绝对不要 shm_unlink，除非明确接管清理权
```

### 3.1 极易踩坑的三大致命陷阱

#### 陷阱 1：忘记 `ftruncate()` 触发 `SIGBUS`（总线错误）

新创建的 `/dev/shm` 文件长度为 **0 字节**。即使 `mmap()` 传入了 `map_size = 1'573'120`
并返回成功，只要你的代码第一次解引用该指针，内核缺页处理发现偏移量超出了底层 tmpfs 文件的实际大小，会立刻向进程发送
**`SIGBUS`** 杀死进程！

- **创建方**必须先 `ftruncate(fd, (off_t)map_size)`。
- **接入方**必须先 `fstat(fd, &st)` 确认 `(size_t)st.st_size >= expected_size` 再映射。

#### 陷阱 2：`MAP_PRIVATE` vs `MAP_SHARED`

- `MAP_PRIVATE` 开启写时拷贝（Copy-on-Write）：你写入的数据只会复制到当前进程的私有匿名页，**对端进程永远看不到任何变化**！
- 进程间共享内存**必须**使用 **`MAP_SHARED`**！

#### 陷阱 3：`shm_unlink()` 的引用计数语义与残留清理

`shm_unlink("/craft_shm_logger")` 的语义与普通文件 `unlink()` 完全一致：

- 它立即从 `/dev/shm/` 目录中删除文件名， **阻止后续新进程再通过名字打开它**。
- **但是已经 `mmap()` 的进程不会受影响！** 内核会保持底层 tmpfs inode 和物理内存页有效，直到最后一个映射了该区域的进程调用
  `munmap()` 或退出，内核才真正释放这片物理内存。
- **残留风险**：如果创建方进程被 `kill -9`（`SIGKILL`）强杀，信号处理函数无法执行，`/dev/shm/craft_shm_logger`
  将永久残留在内存中直到系统重启或人工清理！因此守护进程需提供强制清理启动选项（`--force`）或巡检工具。

---

## 4. 跨进程共享内存 ABI 安全铁律

当共享内存由不同编译单元、甚至不同版本程序同时映射时，任何内存布局偏差都会导致静默数据损坏或崩溃。必须遵守以下 **5
条铁律**：

### 铁律 1：严禁在共享内存中存放原始虚拟指针！改用“字节偏移量”

这是共享内存编程第一大杀手！

```
错误做法（必定 SIGSEGV）：
  进程 A 映射基址 = 0x7f10_0000_0000
  进程 A 写入: header->next_node = &pool[1];   // 实际写入绝对地址 0x7f10_0000_0100
  进程 B 映射基址 = 0x7f99_0000_0000
  进程 B 读取: auto p = header->next_node;     // 解引用 0x7f10_0000_0100 -> 进程 B 页表无此映射 -> SIGSEGV！

正确做法（基于基址的相对偏移量）：
  进程 A 写入: header->next_offset = (uint32_t)((uint8_t *)&pool[1] - (uint8_t *)base_a); // = 256
  进程 B 读取: auto p = (node_t *)((uint8_t *)base_b + header->next_offset);              // = 0x7f99_0000_0100！
```

### 铁律 2：一律使用定宽整数，杜绝平台相关基本类型

- 结构体字段中只使用 `uint8_t`、`uint16_t`、`uint32_t`、`uint64_t`、`int32_t`、`int64_t`、`char` 与指定底层类型的 C23 枚举（如
  `enum ShmLogLevel : uint8_t`）。
- 显式填充对齐空洞（如 `uint8_t reserved;`），确保结构体内无隐式未初始化字节。

### 铁律 3：显式对齐 + 编译期 `static_assert` 锁死布局

在 C23 头文件中，用 `alignas` 指定缓存行对齐，并用单参数 `static_assert` 在编译期强制校验字段偏移与总大小：

```c
#ifndef CRAFT_SHM_ABI_DEMO_H
#define CRAFT_SHM_ABI_DEMO_H

#include <stdatomic.h>
#include <stddef.h>
#include <stdint.h>

static constexpr uint32_t DEMO_SHM_MAGIC = 0x4352'4654U; // "CRFT"
static constexpr uint32_t DEMO_SHM_VERSION = 1U;
static constexpr size_t DEMO_CACHE_LINE = 64U;

typedef struct {
    alignas(DEMO_CACHE_LINE) uint32_t magic;
    uint32_t version;
    uint32_t capacity;
    uint32_t payload_offset; // 使用相对字节偏移，绝不存原始指针！
    _Atomic uint32_t ready;
    uint32_t reserved;
} demo_shm_header_t;

static_assert(alignof(demo_shm_header_t) == DEMO_CACHE_LINE);
static_assert(sizeof(demo_shm_header_t) == DEMO_CACHE_LINE);
static_assert(offsetof(demo_shm_header_t, ready) == 16U);

#endif // CRAFT_SHM_ABI_DEMO_H
```

### 铁律 4：魔数（Magic）+ 版本号（Version）+ 完整 ABI 尺寸校验

接入方 `fstat()` 后还必须先检查 `S_ISREG(st.st_mode)` 确认目标是普通文件，再在 `mmap()` 之后第一时间验证：

1. `hdr->magic == SHM_RING_MAGIC`（`0x5348'4D4CU`，**非回文魔数**，在字节序错配时会直接失配，兼作端序校验！）。
2. `hdr->version == SHM_RING_VERSION`（确认协议版本一致，杜绝灰度升级期 ABI 错位）。
3.
`hdr->capacity == SHM_RING_CAPACITY && hdr->slot_size == sizeof(shm_log_slot_t) && hdr->header_size == sizeof(shm_ring_header_t) && hdr->msg_max == SHM_LOG_MSG_MAX`
（确认编译参数、头部总大小与消息上限完全匹配）。

### 铁律 5：发布-订阅 `ready` 握手位消除初始化竞态

创建方先完整初始化所有元数据与队列槽位，**最后一步**以 `memory_order_release` 将 `hdr->ready` 置为 `1`；接入方以
`memory_order_acquire` 确认 `hdr->ready == 1` 后再读取其余字段。同时注意冷启动竞争：创建方在 `O_CREAT | O_EXCL` +
`ftruncate()` 完成后、写入 `ready = 1` 之前，`shm_ring_open()` 绝不能对尚未发布就绪的头部调用 `atomic_init()`，而必须自旋等待
`atomic_load_explicit(&hdr->ready, memory_order_acquire) == 1U`！

---

## 5. Pure Modern C23 端到端共享内存示例

```c
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include <errno.h>
#include <fcntl.h>
#include <stdatomic.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

static constexpr uint32_t EXAMPLE_MAGIC = 0x5348'4D31U;
static constexpr size_t EXAMPLE_MAP_SIZE = 4'096U;

typedef struct {
    uint32_t magic;
    _Atomic uint32_t ready;
    _Atomic uint64_t counter;
} shm_counter_t;

[[nodiscard]] static shm_counter_t *create_counter_shm(const char *name) {
    auto fd = shm_open(name, O_CREAT | O_EXCL | O_RDWR, 0660);
    if (fd < 0) {
        return nullptr;
    }

    if (ftruncate(fd, (off_t)EXAMPLE_MAP_SIZE) < 0) {
        auto saved = errno;
        close(fd);
        shm_unlink(name);
        errno = saved;
        return nullptr;
    }

    auto mapped = mmap(
        nullptr, EXAMPLE_MAP_SIZE,
        PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    auto saved = errno;
    close(fd);

    if (mapped == MAP_FAILED) {
        shm_unlink(name);
        errno = saved;
        return nullptr;
    }

    auto state = (shm_counter_t *)mapped;
    state->magic = EXAMPLE_MAGIC;
    atomic_init(&state->ready, 0U);
    atomic_init(&state->counter, 0U);
    atomic_store_explicit(&state->ready, 1U, memory_order_release);
    return state;
}

[[nodiscard]] static shm_counter_t *open_counter_shm(const char *name) {
    auto fd = shm_open(name, O_RDWR, 0);
    if (fd < 0) {
        return nullptr;
    }

    struct stat st = {};
    if (fstat(fd, &st) < 0 || (size_t)st.st_size < sizeof(shm_counter_t)) {
        close(fd);
        errno = EINVAL;
        return nullptr;
    }

    auto mapped = mmap(
        nullptr, EXAMPLE_MAP_SIZE,
        PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    close(fd);

    if (mapped == MAP_FAILED) {
        return nullptr;
    }

    auto state = (shm_counter_t *)mapped;
    if (atomic_load_explicit(&state->ready, memory_order_acquire) != 1U ||
        state->magic != EXAMPLE_MAGIC) {
        munmap(mapped, EXAMPLE_MAP_SIZE);
        errno = EPROTO;
        return nullptr;
    }

    return state;
}
```

---

## 6. Java/Web 开发者心智转换对照：共享内存与零拷贝

| 概念                | Java / JVM 视角                                                                                           | Linux Native 底层视角                                                                  |
|:--------------------|:----------------------------------------------------------------------------------------------------------|:---------------------------------------------------------------------------------------|
| **跨进程共享状态**  | 独立 Redis / Memcached 实例，跨网络 + RESP 序列化读写                                                     | `shm_open` + `mmap(MAP_SHARED)` 直接映射同一块 `/dev/shm` 物理 RAM，零序列化、零网络   |
| **内存映射 I/O**    | `FileChannel.map(MapMode.READ_WRITE, ...)` 生成 `MappedByteBuffer`（受限于 GC 延迟释放与 2 GiB 分段上限） | 直接调用 `mmap()` + `munmap()`，精确掌控映射范围、页保护位与即时释放时机               |
| **对象引用 / 指针** | JVM 对象引用只能在同一个堆内有效，跨进程必须序列化成 JSON/Protobuf                                        | 共享内存中严禁存放虚拟内存指针，使用基于映射基址的相对字节偏移量（`uint32_t offset`）  |
| **数据可见性**      | `volatile` / `VarHandle.getAcquire/setRelease` 仅在同一 JVM 进程生效                                      | C23 `<stdatomic.h>` 原子操作作用于 `MAP_SHARED` 物理页，直接由 CPU MESI 协议跨进程生效 |

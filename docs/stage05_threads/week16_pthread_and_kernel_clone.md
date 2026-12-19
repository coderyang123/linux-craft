# 阶段五（第十六周）：Linux 1:1 线程模型、`clone()` 内核实现与线程局部存储

> **模块目标**：彻底打通用户态 POSIX 线程（`pthread`）与 Linux 内核调度实体（`task_struct`）之间的映射关系，掌握 `clone()`
> 系统调用标志位、TGID/TID 身份体系、线程栈与 Guard Page 保护机制、C23 `thread_local` 的硬件寄存器寻址原理，以及多核 CPU
> 亲和性绑定技术。

---

## 1. Linux 1:1 线程模型：内核眼中“没有线程”

在 Linux 内核调度器（CFS / EEVDF）的视角里，**并不存在独立于进程之外的“线程数据结构”**。无论是进程还是线程，在内核中都是一个一等公民——
`struct task_struct`（常称为轻量级进程，LWP）。

glibc 的 NPTL（Native POSIX Threads Library）采用严格的 **1:1 线程模型**：用户态每调用一次 `pthread_create()`，内核就通过
`clone()` 系统调用创建一个真实、可独立参与多核调度的 `task_struct`。

```
                        +--------------------------------------------+
                        |         进程地址空间 (mm_struct)            |
                        |  [Text] [Data/BSS] [Heap]  [Thread Stacks] |
                        +--------------------------------------------+
                                  ▲                        ▲
                共享 mm_struct    │                        │ 共享 mm_struct
                共享 files_struct │                        │ 共享 files_struct
                共享 sighand      │                        │ 共享 sighand
                                  │                        │
     +----------------------------+---+                +---+----------------------------+
     |      主线程 task_struct         |                |      工作线程 task_struct       |
     |  pid (内核 TID) = 4200          |                |  pid (内核 TID) = 4201         |
     |  tgid (进程 PID) = 4200         |                |  tgid (进程 PID) = 4200        |
     |  thread.fsbase = 0x7f..1000    |                |  thread.fsbase = 0x7f..9000    |
     |  独立内核栈 (16 KB)             |                |  独立内核栈 (16 KB)             |
     |  独立寄存器上下文 & 信号掩码      |                |  独立寄存器上下文 & 信号掩码      |
     +--------------------------------+                +--------------------------------+
                     │                                                  │
                     ▼                                                  ▼
               [ CPU Core 0 ]                                     [ CPU Core 1 ]
```

### 1.1 `clone()` 系统调用标志位深度拆解

使用 `strace -f -e clone,clone3` 追踪 `pthread_create()` 时，可以看到 glibc 向内核传递了一组精确的资源共享标志位：

```text
clone(
    CLONE_VM      |  /* 共享同一份虚拟地址空间 (mm_struct) 与页表 */
    CLONE_FS      |  /* 共享文件系统信息：当前工作目录 cwd、根目录、umask */
    CLONE_FILES   |  /* 共享打开文件描述符表 (files_struct)：fd 在线程间互通 */
    CLONE_SIGHAND |  /* 共享信号处理函数表 (sighand_struct) */
    CLONE_THREAD  |  /* 归入同一个线程组：共享 TGID，向进程发信号可路由到组内线程 */
    CLONE_SETTLS  |  /* 为新线程写入独立的 TLS 基址寄存器 (x86-64 %fs) */
    CLONE_PARENT_SETTID | CLONE_CHILD_CLEARTID | CLONE_SYSVSEM
)
```

> **提示**：早期资料常见 `CLONE_DETACHED` 标志，但自 Linux 2.6 起该标志已成为空操作（no-op），现代 glibc（如 Ubuntu 24.04 的
> glibc 2.39）已不再依赖它。

> **关键细节 `CLONE_CHILD_CLEARTID`**：内核会在线程退出时自动将用户态指定的地址清零，并对其执行一次 `futex(FUTEX_WAKE)`
> ——这正是 `pthread_join()` 无需忙等就能在线程退出瞬间被精准唤醒的内核机制！

### 1.2 TGID vs TID：`getpid()`、`gettid()` 与 `pthread_self()`

Linux 中有三个极易混淆的线程标识符，必须精准区分：

| 标识符                | 获取 API         | 内核对应字段              | 作用域与特征                                                                            |
|:----------------------|:-----------------|:--------------------------|:----------------------------------------------------------------------------------------|
| **TGID (用户态 PID)** | `getpid()`       | `current->tgid`           | 同进程内所有线程返回**相同值**（等于主线程的内核 TID）                                  |
| **TID (内核 LWP)**    | `gettid()`       | `current->pid`            | 全局唯一的内核调度实体 ID，与 `/proc/<PID>/task/<TID>/`、GDB `LWP`、`top -H` 一一对应   |
| **POSIX Thread ID**   | `pthread_self()` | 用户态 `struct pthread *` | glibc 用户态线程控制块（TCB）地址，仅在当前进程内有效，比较时必须使用 `pthread_equal()` |

观测运行中进程的全部线程及其内核状态：

```bash
ls -la /proc/<PID>/task/
ps -L -o pid,lwp,psr,stat,comm -p <PID>
```

---

## 2. 线程栈、Guard Page 与资源边界

每个线程拥有彼此独立的调用栈（Stack），默认通过 `mmap(MAP_PRIVATE | MAP_ANONYMOUS | MAP_STACK)` 在进程虚拟地址空间的内存映射区动态分配。

```
高地址 ──────────────────────────────────────────
       │  struct pthread (glibc TCB 控制块)       │
       │  TLS 静态区 (.tdata / .tbss)             │  <── %fs:0 指向此处
       ├──────────────────────────────────────────┤
       │                                          │
       │         线程调用栈 (默认 8 MiB)           │  向低地址增长 (rsp 递减)
       │         [Stack Frame N]                  │
       │               ↓                          │
       ├──────────────────────────────────────────┤
       │  Guard Page (默认 4 KiB, PROT_NONE)      │  <── 触碰即触发 SIGSEGV
低地址 ──────────────────────────────────────────
```

### 2.1 Guard Page 的防御价值

- 栈底部紧邻一块权限为 `PROT_NONE`（不可读、不可写、不可执行）的物理零开销保护页（Guard Page）。
- 当无限递归或过大的栈上数组导致栈溢出触碰到 Guard Page 时，MMU 立即产生缺页异常，内核向进程投递 `SIGSEGV`，
  阻止栈溢出悄无声息地踩踏相邻线程的栈内存！
- **隐蔽陷阱**：如果在栈上一次性声明超大局部数组（例如 `char buf[2 * 1024 * 1024];`），编译器可能直接把 `%rsp` 向下跳过 4
  KiB 的 Guard Page，落入相邻线程栈内造成跨线程内存破坏！因此大对象必须使用堆分配，或开启 `-fstack-clash-protection`。

### 2.2 定制线程栈大小与保护页（Modern C23）

```c
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include <pthread.h>
#include <stddef.h>
#include <stdio.h>

constexpr size_t CUSTOM_STACK_SIZE = 2'097'152; /* 2 MiB */
constexpr size_t CUSTOM_GUARD_SIZE = 65'536;    /* 64 KiB */

static void *worker_entry(void *) {
    printf("Worker running on custom 2 MiB stack with 64 KiB guard page.\n");
    return nullptr;
}

int main() {
    pthread_attr_t attr = {};
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, CUSTOM_STACK_SIZE);
    pthread_attr_setguardsize(&attr, CUSTOM_GUARD_SIZE);

    pthread_t tid = {};
    if (pthread_create(&tid, &attr, worker_entry, nullptr) == 0) {
        pthread_join(tid, nullptr);
    }

    pthread_attr_destroy(&attr);
    return 0;
}
```

---

## 3. C23 `thread_local` 与硬件级 TLS 寻址机制

在多线程程序中，许多热点状态需要**每个线程独享一份实例**——例如 `errno`、内存分配器的每线程缓存（tcache），以及我们在
`lab05_threadpool` 中用于标识当前工作线程编号的 `tls_worker_id`。

C23 直接提供原生关键字 `thread_local`（无需包含任何额外头文件）：

```c
static thread_local int64_t tls_worker_id = -1;
```

### 3.1 x86-64 `%fs` 段寄存器实现零开销访问

为什么读取 `thread_local` 变量几乎和读取普通局部变量一样快，而不需要加锁查哈希表？

1. 编译器将所有 `thread_local` 变量放入 ELF 文件的 `.tdata`（已初始化）与 `.tbss`（零初始化）段中，并计算出每个变量相对于线程控制块（TCB）的
   **固定编译期负偏移量**（例如 `-0x8`）。
2. 当 `pthread_create()` 创建新线程时，内核通过 `arch_prctl(ARCH_SET_FS, tcb_addr)`（或 `clone` 的 `CLONE_SETTLS`）将该线程专属的
   TCB 基址写入 CPU 的 `MSR_FS_BASE` 模型特定寄存器。
3. 线程上下文切换时，Linux 内核在 `__switch_to()` 中自动保存和恢复 `FSBASE`。
4. 于是用户态读取 `tls_worker_id` 在 x86-64 汇编中仅需**一条基于 `%fs` 段前缀的访存指令（L1d 命中延迟约 4–5 周期）**：

```asm
mov rax, QWORD PTR fs:[-8]   ; 直接基于当前核心 %fs 基址寻址，零锁、零函数调用、零哈希查找
```

在 `lab05_threadpool` 中，正是利用了 `static thread_local int64_t tls_worker_id = -1;` 与
`static thread_local craft_threadpool_t *tls_worker_pool = nullptr;`，让运行中的工作线程在递归提交子任务时，
能在 **O(1) 单条访存指令**内识别自身身份，直接绕过全局锁推送至本线程的 Chase-Lev 双端队列！

---

## 4. CPU 亲和性（CPU Affinity）与缓存局部性

Linux 调度器默认允许线程在任意 CPU 核心间迁移以实现负载均衡。但在高频低延迟场景（如网络收包线程、撮合引擎或绑定特定 NUMA
节点的工作线程池），跨核迁移会导致：

- 线程原本在 Core A 的 L1/L2 私有缓存完全失效（Cold Cache）。
- 若跨 NUMA 节点迁移，后续对本地内存的访问变为跨互联总线（UPI/Infinity Fabric）的远端访问，延迟上升 30%~80%。

### 4.1 使用 `pthread_setaffinity_np()` 绑定核心（Modern C23）

```c
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include <pthread.h>
#include <sched.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <unistd.h>

[[nodiscard]] static bool pin_thread_to_cpu(pthread_t thread, size_t cpu_id) {
    cpu_set_t cpuset = {};
    CPU_ZERO(&cpuset);
    CPU_SET(cpu_id, &cpuset);
    return pthread_setaffinity_np(thread, sizeof(cpuset), &cpuset) == 0;
}

static void *pinned_worker(void *arg) {
    auto target_cpu = (size_t)(uintptr_t)arg;
    if (pin_thread_to_cpu(pthread_self(), target_cpu)) {
        printf("TID=%d pinned to CPU %d\n", gettid(), sched_getcpu());
    }
    return nullptr;
}
```

> **工程建议**：仅在明确隔离了 CPU 集合（如配合 `isolcpus` / `cpuset` cgroup）或针对 NUMA
> 节点绑定一组核心时使用亲和性。在通用多租户服务器上盲目将所有线程硬绑到固定核心，反而容易因为外部进程抢占同一核引发长尾抖动。

---

## 5. Java / Go 开发者心智转换对照：线程模型与调度

| 概念             | Java (JVM) 视角                                                                            | Go (GMP 运行时) 视角                                             | Linux Native C23 底层视角                                                     |
|:-----------------|:-------------------------------------------------------------------------------------------|:-----------------------------------------------------------------|:------------------------------------------------------------------------------|
| **并发执行单元** | 平台线程 `Thread`（1:1 映射 OS 线程）；虚拟线程 `VirtualThread`（M:N 挂载于 ForkJoinPool） | Goroutine（M:N 协程，由用户态调度器复用到 OS 线程 M 上）         | `pthread_t` 严格 1:1 映射内核 `task_struct`，由内核调度器直接抢占调度         |
| **栈内存模型**   | 默认固定 ~1 MiB 线程栈，溢出抛出 `StackOverflowError`                                      | 初始仅 2 KiB 动态连续栈，按需扩容搬移                            | 默认 8 MiB 虚拟地址空间（按需缺页分配物理页）+ 4 KiB `PROT_NONE` Guard Page   |
| **线程局部存储** | `ThreadLocal<T>` 底层为挂在 `Thread` 对象上的开放寻址 `ThreadLocalMap` 哈希表              | 语言刻意不提供 Goroutine Local Storage（避免协程迁移与隐式状态） | C23 原生 `thread_local`，编译期定偏移，x86-64 通过 `%fs` 段寄存器单条指令直读 |
| **线程标识**     | `Thread.currentThread().threadId()`（JVM 内部递增编号）                                    | 无官方暴露的 Goroutine ID                                        | `gettid()` 返回全局唯一内核 LWP；`pthread_self()` 返回用户态 TCB 指针         |
| **核绑定能力**   | 标准 JDK 无原生 CPU 亲和性 API（需 JNI/FFM）                                               | `runtime.LockOSThread()` 仅绑定 G 到 M，不直接绑定物理 CPU       | 原生 `sched_setaffinity()` / `pthread_setaffinity_np()` 精确控制硬件核心掩码  |

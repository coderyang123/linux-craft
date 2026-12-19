# 阶段六（第 21 周）：Linux IPC 全景图谱、Unix 域套接字与 `eventfd` 深度剖析

> **模块目标**：建立完整的 Linux 进程间通信（IPC）内核视角与性能选型矩阵，彻底掌握 Unix Domain Socket（含抽象命名空间与
> `SCM_RIGHTS` 跨进程文件描述符传递）及 `eventfd` 轻量级内核事件通知机制。

---

## 1. 为什么需要 IPC？进程虚拟地址空间的硬隔离

在 Linux 中，每个进程都拥有独立的页表目录（`mm_struct -> pgd`），其虚拟地址空间彼此彻底隔离。进程 A 的虚拟地址
`0x7fff12340000` 与进程 B 的同一地址指向完全不同的物理页帧。

因此，两个进程要交换数据或同步状态，只有两条底层路径：

1. **经由内核中转拷贝**：数据从进程 A 用户空间 -> 陷入内核拷贝到内核缓冲区（`pipe_buffer` / `sk_buff` / `mqueue`）-> 进程 B
   陷入内核从内核缓冲区拷贝到用户空间。
2. **共享同一组物理内存页**：内核将同一组物理页帧同时映射进进程 A 与进程 B 的页表（`MAP_SHARED`），之后读写完全在用户态通过
   CPU 访存指令直接完成，无需再次陷入内核。

```
路径 A：内核中转拷贝 (Pipe / FIFO / UDS / POSIX MQ)
+------------+   write/send    +-------------------+   read/recv    +------------+
| 进程 A     | --------------> | 内核缓冲区         | -------------> | 进程 B     |
| 用户态内存  |  (第 1 次拷贝)   | (Ring 0 内核空间)  |  (第 2 次拷贝)  | 用户态内存  |
+------------+                 +-------------------+                +------------+

路径 B：零拷贝物理页共享 (POSIX SHM / memfd_create + mmap)
+------------+                                                      +------------+
| 进程 A     | --- 虚拟页映射 ---+                  +--- 虚拟页映射 --- | 进程 B     |
| (VA_A)     |                  |                  |                | (VA_B)     |
+------------+                  ▼                  ▼                +------------+
                       +------------------------------------+
                       |      同一组物理 RAM 页帧 (tmpfs)    |
                       |      CPU Cache 缓存一致性协议同步    |
                       +------------------------------------+
```

---

## 2. Linux IPC 全景对比矩阵

现代 Linux 原生开发中，应当全面掌握以下 7 种核心 IPC 原语，并依据延迟、吞吐、消息边界与亲缘关系精准选型：

| IPC 机制                        | 通信方向与边界                         |      内核数据拷贝次数      | 典型单向延迟 (同核/跨核) |         吞吐上限          |          亲缘要求          | 典型工业级场景                                                  |
|:--------------------------------|:---------------------------------------|:--------------------------:|:------------------------:|:-------------------------:|:--------------------------:|:----------------------------------------------------------------|
| **匿名管道 (`pipe`)**           | 单向字节流（无边界）                   |            2 次            |       ~1.5 - 3 us        |        ~2 - 4 GB/s        |      需父子/同宗进程       | Shell 流水线、父子进程 stderr/stdout 重定向                     |
| **命名管道 (`mkfifo`)**         | 单向字节流（挂载于文件系统路径）       |            2 次            |       ~1.5 - 3 us        |        ~2 - 4 GB/s        |       无（任意进程）       | 简单脚本/本地工具间单向流式传输                                 |
| **POSIX 消息队列 (`mq_open`)**  | 带优先级离散消息（保留边界）           |            2 次            |       ~1 - 2.5 us        |  中（受 `msg_max` 限制）  |    无（`/dev/mqueue`）     | 实时任务派发、需按优先级出队的控制指令                          |
| **Unix 域套接字 (`AF_UNIX`)**   | 全双工；流式/数据包/顺序包（可选边界） | 2 次（不走 TCP/IP 协议栈） |        ~2 - 5 us         |        ~3 - 6 GB/s        |     无（路径或抽象名）     | Docker/Nginx/PostgreSQL 本地控制面、传递 FD                     |
| **POSIX 共享内存 (`shm_open`)** | 任意结构（无内建同步）                 | **0 次**（映射后直接访存） |     **~20 - 80 ns**      | **内存带宽级 (20+ GB/s)** |      无（`/dev/shm`）      | 高频交易行情、零拷贝日志系统、多媒体帧共享                      |
| **`eventfd`**                   | 64 位无符号整数计数器                  |   极小（8 字节内核计数）   |      ~0.5 - 1.5 us       |       N/A（仅通知）       |    父子继承或 UDS 传递     | 跨进程/跨线程 `epoll` 唤醒、配合 SHM 做门铃                     |
| **`memfd_create`**              | 匿名内存文件（无文件系统路径）         | **0 次**（映射后直接访存） |     **~20 - 80 ns**      | **内存带宽级 (20+ GB/s)** | 通过 UDS `SCM_RIGHTS` 传递 | Wayland 帧缓冲、Chrome 沙箱安全共享内存（支持 `F_SEAL_*` 封锁） |

### 关键选型黄金法则

- **只传控制命令或复杂双向 RPC** -> 优先 `AF_UNIX`（需要消息边界选 `SOCK_SEQPACKET`，字节流选 `SOCK_STREAM`）。
- **超高吞吐、微秒/纳秒级低延迟数据面** -> **POSIX 共享内存（或 `memfd_create`）+ 无锁环形队列**，需要阻塞唤醒时再搭配
  **`eventfd` + `epoll`** 充当“门铃”（Doorbell）。
- **需要在无亲缘进程间共享已打开的内核对象（Socket、memfd、epoll fd、文件）** -> 唯一正道是 `AF_UNIX` 辅助消息
  **`SCM_RIGHTS`**。

---

## 3. Unix Domain Socket（`AF_UNIX`）深潜

### 3.1 为什么 `AF_UNIX` 远快于回环 `127.0.0.1` TCP？

哪怕连接的是本地回环 `127.0.0.1`，TCP Socket 依然必须走完完整的 TCP/IP 协议栈：三次握手、滑动窗口、拥塞控制、分段/重组、校验和计算、IP
路由查找与 `lo` 软中断调度。

而 `AF_UNIX` 在内核中由 `net/unix/af_unix.c` 直接处理：发送方的 `sk_buff` 直接挂入对端 Socket 的接收队列
`sk_receive_queue`， **完全跳过 TCP、IP、校验和与网络层**。

### 3.2 三种套接字类型对比

- **`SOCK_STREAM`**：可靠、有序的字节流（无消息边界，需应用层自行设计长度前缀或分隔符，语义类似本地 TCP）。
- **`SOCK_DGRAM`**：保留消息边界的数据报。注意：与 UDP 不同，Linux 本地 `AF_UNIX` + `SOCK_DGRAM` 写入内核队列本身
  **是可靠且有序的**，但队列满时会阻塞或返回 `EAGAIN`。
- **`SOCK_SEQPACKET`**：**本地 RPC 神器！** 既有 `listen`/`accept` 的面向连接语义，又自动**保留每条消息的严格边界与顺序**，
  彻底免除应用层拆包/粘包解析逻辑。

### 3.3 文件系统路径 vs 抽象命名空间（Abstract Namespace）

`struct sockaddr_un` 定义如下：

```c
struct sockaddr_un {
    sa_family_t sun_family; // AF_UNIX
    char sun_path[108];     // 路径名或抽象名
};
```

1. **文件系统路径模式**（如 `/run/craft_logger.sock`）：
    - 在文件系统生成类型为 `s`（socket）的 inode，可利用 Linux 文件权限位（`chmod`/`chown`）做精细访问控制。
    - 痛点：进程异常崩溃（`SIGKILL`）时，磁盘上会残留 `.sock` 文件，重启 `bind()` 会报 `EADDRINUSE`，启动前通常需检测并清理残留文件。
2. **Linux 专属抽象命名空间（Abstract Namespace）**：
    - 将 `sun_path[0]` 设为 `'\0'`，从 `sun_path[1]` 开始存放自定义名称（例如 `"\0craft_ctrl_bus"`），传给 `bind`/`connect`
      的 `addrlen` 必须精确为 `offsetof(struct sockaddr_un, sun_path) + 1 + name_len`（不要包含末尾多余的 `\0` 填充字节）。
    - **核心优势**：完全存活于内核内存哈希表中，**不触碰文件系统**，**进程退出或被 `SIGKILL` 杀掉后由内核自动秒级回收**，
      永无残留 `.sock` 文件问题！

```c
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>

[[nodiscard]] static socklen_t build_abstract_addr(
    struct sockaddr_un *addr,
    const char *name) {
    *addr = (struct sockaddr_un){};
    addr->sun_family = AF_UNIX;

    auto name_len = strlen(name);
    constexpr size_t max_name_len = sizeof(addr->sun_path) - 1U;
    if (name_len > max_name_len) {
        name_len = max_name_len;
    }

    // sun_path[0] == '\0' 触发 Linux 抽象命名空间
    addr->sun_path[0] = '\0';
    memcpy(addr->sun_path + 1, name, name_len);

    return (socklen_t)(offsetof(struct sockaddr_un, sun_path) + 1U + name_len);
}
```

---

## 4. 硬核绝技：通过 `SCM_RIGHTS` 跨进程传递文件描述符

### 4.1 传递 FD 并不是传递一个整数！

初学者常误以为“把 `int fd = 5` 通过管道发给进程 B，进程 B 直接读 `fd = 5` 就行了”。这是彻底错误的——文件描述符只是
**每个进程私有的局部数组下标**（`files_struct -> fdt -> fd[i]`）。

通过 `AF_UNIX` 的 `sendmsg()` / `recvmsg()` 携带类型为 `SCM_RIGHTS` 的辅助控制消息（Ancillary Data）时，Linux 内核会执行如下“魔法”：

```
进程 A (发送方)                       Linux 内核                       进程 B (接收方)
+--------------------+          +---------------------+          +--------------------+
| fdtable:           |          |                     |          | fdtable:           |
|  [0] stdin         |          |                     |          |  [0] stdin         |
|  [3] uds_sock      |          |                     |          |  [4] uds_sock      |
|  [7] target_fd ----+--------> |  struct file        | <--------+---- [9] recv_fd    |
+--------------------+          |  (refcount: 1 -> 2) |          +--------------------+
                                |  f_inode / f_pos    |
                                +---------------------+
   sendmsg(SCM_RIGHTS, fd=7)  =====> 内核在进程 B 分配空闲槽位 9 =====> recvmsg() 拿到 fd=9
                                     并令其指向同一个 struct file！
```

**工程威力**：

- Nginx / Envoy 无缝热升级：旧 Master 将已绑定 80/443 端口的监听 Socket FD 直接交给新 Master，零断连切换。
- Chrome / Wayland 沙箱架构：高权限 Broker 打开文件或创建 `memfd_create` 共享内存并封锁权限，再将 FD 递给无权访问文件系统的沙箱子进程。
- **动态传递共享内存**：无需暴露 `/dev/shm` 全局名称，直接把 `memfd_create()` 的 FD 发给目标进程 `mmap()`。

### 4.2 Pure Modern C23 完整实现：`send_fd` 与 `recv_fd`

注意以下两个极易踩坑的系统编程细节：

1. **必须至少发送 1 字节普通载荷（`iovec`）**：在 Linux 上仅发送控制消息而 `iov_len == 0` 在 `SOCK_STREAM` 上可能被内核忽略或与
   EOF 混淆，因此固定附带 1 字节同步标签。
2. **严格对齐与反严格别名违例**：使用 `alignas(struct cmsghdr)` 声明控制消息缓冲区，并通过 `memcpy` 读写
   `CMSG_DATA(cmsg)`，
   避免未对齐解引用导致未定义行为。

```c
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include <errno.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

[[nodiscard]] bool uds_send_fd(int uds_sock, int fd_to_send) {
    uint8_t tag = 0xA5U;
    struct iovec iov = {
        .iov_base = &tag,
        .iov_len = sizeof(tag),
    };

    alignas(struct cmsghdr) uint8_t ctrl_buf[CMSG_SPACE(sizeof(int))] = {};

    struct msghdr msg = {};
    msg.msg_iov = &iov;
    msg.msg_iovlen = 1U;
    msg.msg_control = ctrl_buf;
    msg.msg_controllen = sizeof(ctrl_buf);

    auto cmsg = CMSG_FIRSTHDR(&msg);
    if (cmsg == nullptr) {
        errno = EINVAL;
        return false;
    }

    cmsg->cmsg_level = SOL_SOCKET;
    cmsg->cmsg_type = SCM_RIGHTS;
    cmsg->cmsg_len = CMSG_LEN(sizeof(int));
    memcpy(CMSG_DATA(cmsg), &fd_to_send, sizeof(int));

    for (;;) {
        auto sent = sendmsg(uds_sock, &msg, MSG_NOSIGNAL);
        if (sent > 0) {
            return true;
        }
        if (sent < 0 && errno == EINTR) {
            continue;
        }
        return false;
    }
}

[[nodiscard]] int uds_recv_fd(int uds_sock) {
    uint8_t tag = 0U;
    struct iovec iov = {
        .iov_base = &tag,
        .iov_len = sizeof(tag),
    };

    alignas(struct cmsghdr) uint8_t ctrl_buf[CMSG_SPACE(sizeof(int))] = {};

    struct msghdr msg = {};
    msg.msg_iov = &iov;
    msg.msg_iovlen = 1U;
    msg.msg_control = ctrl_buf;
    msg.msg_controllen = sizeof(ctrl_buf);

    ssize_t recvd = 0;
    for (;;) {
        // MSG_CMSG_CLOEXEC 确保接收到的新 FD 自动带上 FD_CLOEXEC，防止泄露给后续 exec 子进程
        recvd = recvmsg(uds_sock, &msg, MSG_CMSG_CLOEXEC);
        if (recvd < 0 && errno == EINTR) {
            continue;
        }
        break;
    }

    if (recvd <= 0) {
        return -1;
    }

    for (auto cmsg = CMSG_FIRSTHDR(&msg);
         cmsg != nullptr;
         cmsg = CMSG_NXTHDR(&msg, cmsg)) {
        if (cmsg->cmsg_level == SOL_SOCKET &&
            cmsg->cmsg_type == SCM_RIGHTS &&
            cmsg->cmsg_len >= CMSG_LEN(sizeof(int))) {
            int received_fd = -1;
            memcpy(&received_fd, CMSG_DATA(cmsg), sizeof(int));
            return received_fd;
        }
    }

    errno = EPROTO;
    return -1;
}
```

> **边界安全提示（`MSG_CTRUNC` 与多余 `SCM_RIGHTS` FD 泄漏）**：上述最小示例假设对端每次仅发送 1 个 FD。在不可信或复杂生产协议中，必须检查
> `msg.msg_flags & MSG_CTRUNC`（发生截断说明部分控制消息或 FD 已被内核丢弃/未完整收下），并遍历每个 `SCM_RIGHTS` 控制消息中的
> **全部** `int` 数组项——除保留所需 FD 外，必须立即 `close()` 所有多余接收到的 FD（内核已经把它们安装进本进程 `fdtable`
> ！），否则会造成难以察觉的文件描述符泄漏。

---

## 5. 轻量级内核事件通知：`eventfd()`

当我们需要在多进程/多线程之间仅传递“**有新数据到达，请醒来**”的信号时，使用 Pipe 会占用两个 FD，且其默认 64 KiB 内核环形缓冲（16
页，**在首次写入时按需惰性分配**）对纯通知场景过于笨重。Linux 专为此设计了 `eventfd`。

### 5.1 内核实现本质

`eventfd(unsigned int initval, int flags)` 仅创建一个文件描述符，内核中只维护一个 **64 位无符号整数计数器（
`uint64_t count`）** 和一个等待队列：

- **`write(efd, &inc, sizeof(uint64_t))`**：将 `inc` 累加到内核计数器。如果新值大于 0，立即唤醒阻塞在 `read`/`poll`/
  `epoll_wait` 上的等待者。
- **`read(efd, &val, sizeof(uint64_t))`**：
    - 默认模式：一次性读出当前累计总数 `val`，并将内核计数器清零（**自动事件合并**！生产者连续触发 1'000 次通知，消费者只需
      1 次 `read()` 醒来批量处理）。
    - 信号量模式（`EFD_SEMAPHORE`）：每次 `read()` 返回 `1`，内核计数器减 `1`。
- **关键标志位**：生产环境一律指定 `EFD_NONBLOCK | EFD_CLOEXEC`，完美接入 `epoll` 事件循环。

### 5.2 C23 实战示例：`eventfd` 跨进程唤醒门铃

```c
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <sys/eventfd.h>
#include <sys/wait.h>
#include <unistd.h>

[[nodiscard]] static bool eventfd_notify(int efd, uint64_t delta) {
    auto n = write(efd, &delta, sizeof(delta));
    return n == (ssize_t)sizeof(delta);
}

[[nodiscard]] static bool eventfd_drain(int efd, uint64_t *out_count) {
    uint64_t value = 0U;
    auto n = read(efd, &value, sizeof(value));
    if (n == (ssize_t)sizeof(value)) {
        *out_count = value;
        return true;
    }
    return false;
}

int main() {
    auto efd = eventfd(0U, EFD_CLOEXEC);
    if (efd < 0) {
        perror("eventfd");
        return 1;
    }

    auto pid = fork();
    if (pid == 0) {
        // 子进程：连续发出 3 次唤醒信号，内核自动合并计数为 3
        constexpr uint64_t one = 1U;
        (void)eventfd_notify(efd, one);
        (void)eventfd_notify(efd, one);
        (void)eventfd_notify(efd, one);
        close(efd);
        _exit(0);
    }

    // 父进程：阻塞等待至少一次事件到达，一次读取全部合并计数
    uint64_t events = 0U;
    if (eventfd_drain(efd, &events)) {
        printf("Parent woke up with merged event count: %llu\n",
               (unsigned long long)events);
    }

    int status = 0;
    waitpid(pid, &status, 0);
    close(efd);
    return 0;
}
```

### 5.3 生产级组合拳：共享内存 + `eventfd`（数据面与控制面分离）

在高并发低延迟系统中（如 QEMU/KVM `vhost-user`、SPDK、高频日志收集）：

- **数据面（热路径）**：生产者直接无锁写入共享内存环形缓冲区（0 系统调用、0 内核拷贝）。
- **控制面（冷路径）**：仅当队列从“空”变为“非空”且消费者处于休眠态时，生产者才调用一次 `write(efd, &one, 8)` 敲响门铃；消费者被
  `epoll_wait` 唤醒后一口气排空整个环形队列！

---

## 6. Java/Web 开发者心智转换对照：IPC 与本地通信

| 概念                 | Java / Web 微服务视角                                                               | Linux Native 底层视角                                                                                              |
|:---------------------|:------------------------------------------------------------------------------------|:-------------------------------------------------------------------------------------------------------------------|
| **本地进程通信**     | 启动两个 Spring Boot 进程，通过 `http://localhost:8080` 走 TCP + HTTP + JSON 序列化 | 使用 `AF_UNIX`（跳过 TCP/IP 协议栈）或直接 `shm_open` + `mmap` 共享物理页（零拷贝、纳秒级）                        |
| **跨服务共享句柄**   | 无法传递已打开的 Socket 或 File 对象，只能传递文件路径字符串让对方重新打开          | 通过 `AF_UNIX` + `SCM_RIGHTS` 直接让内核把 `struct file` 安装进目标进程的 `fdtable`                                |
| **事件通知唤醒**     | `BlockingQueue.put()` / `Object.notify()`（仅限同一 JVM 进程内线程间）              | `eventfd()` + `epoll_wait()`（跨进程通用，且自动与网络 Socket 统一纳入同一个 `epoll` 循环）                        |
| **进程崩溃资源清理** | 依赖外部注册中心（Nacos/Consul）心跳超时摘除实例                                    | 抽象命名空间 UDS 由内核在进程退出时秒级自动回收；`/dev/shm` 与路径型 UDS 需显式关注 `shm_unlink`/`unlink` 生命周期 |

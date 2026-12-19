# 阶段七（第二十六周）：Linux I/O 多路复用、`epoll` 内核机制与统一事件源

> **模块目标**：系统掌握 Linux 五大 I/O 模型，深入内核 `fs/eventpoll.c` 剖解 `epoll` 为何能轻松支撑 C10K/C1M 并发（红黑树 +
> 网卡中断回调 + 就绪链表），吃透 `EPOLLET`（边缘触发）与 `LT`（水平触发）的本质差异及非阻塞排空铁律，并学会使用 `timerfd` /
> `eventfd` 打造统一事件循环。

---

## 1. Linux 五大网络 I/O 模型全景对比

一次网络读操作在内核中本质上分为 **两个阶段**：

- **阶段 1（Wait for Data）**：等待网络分组抵达网卡、经协议栈组装写入套接字 `sk_receive_queue`。
- **阶段 2（Copy Data）**：把数据从内核 `sk_buff` 拷贝到用户空间缓冲区。

```text
1. 阻塞 I/O (Blocking I/O):
   用户线程 ──recv()──▶ [ 阶段1: 挂起休眠等数据 ] ──▶ [ 阶段2: 拷贝到用户态 ] ──▶ 返回

2. 非阻塞轮询 I/O (Non-blocking I/O):
   用户线程 ──recv()──▶ EAGAIN (忙轮询浪费 CPU!)
           ──recv()──▶ EAGAIN
           ──recv()──▶ [ 阶段2: 拷贝到用户态 ] ──▶ 返回

3. I/O 多路复用 (I/O Multiplexing: select / poll / epoll):  ◀── 现代高并发网络基石
   用户线程 ──epoll_wait()──▶ [ 单线程同时等待 100,000 个 fd 任一就绪 ]
                              ──▶ 返回就绪 fd 列表 ──▶ 非阻塞 recv() [ 阶段2: 拷贝 ]

4. 信号驱动 I/O (SIGIO):
   注册 SIGIO 回调 ──▶ 数据就绪发信号 ──▶ 异步信号安全限制极大，高并发极少使用

5. 真异步 I/O (io_uring):
   用户态与内核共享 Submission/Completion Ring ──▶ 阶段1与阶段2全由内核异步完成
```

---

## 2. 为什么 `select` / `poll` 在 C10K 下必然崩塌，而 `epoll` 稳如磐石？

| 对比维度               | `select`                                    | `poll`                               | `epoll`                                                                           |
|:-----------------------|:--------------------------------------------|:-------------------------------------|:----------------------------------------------------------------------------------|
| **单实例监听 fd 上限** | 硬编码 `FD_SETSIZE = 1024`（位图）          | 无固定上限（链表/动态数组）          | 仅受系统内存、`ulimit -n` 与 `/proc/sys/fs/epoll/max_user_watches` 限制（百万级） |
| **用户态↔内核态拷贝**  | **每次调用**全量拷贝 `fd_set` 位图          | **每次调用**全量拷贝 `pollfd[]` 数组 | **`epoll_ctl` 注册一次即常驻内核**，`epoll_wait` 只返回活跃事件                   |
| **内核就绪检测复杂度** | $O(N)$ 全表轮询所有监听 fd                  | $O(N)$ 全表轮询所有监听 fd           | **$O(1)$ 回调驱动**，仅由硬件/协议栈中断主动投递活跃 fd                           |
| **`wait` 返回复杂度**  | $O(N)$ 用户态也必须遍历找置位 fd            | $O(N)$ 用户态必须遍历全部数组        | **$O(K)$（$K$ 为活跃 fd 数量，与总连接数 $N$ 无关！）**                           |
| **海量空闲长连接场景** | 10 万连接里仅 10 个活跃 -> 每次白扫 10 万次 | 同左，CPU 瞬间飙满                   | 每次只处理那 10 个活跃连接，**吞吐几乎不随 $N$ 衰减**                             |

---

## 3. 深入 Linux 内核：`struct eventpoll` 红黑树与就绪链表机制

调用 `epoll_create1(EPOLL_CLOEXEC)` 时，内核在匿名 inode（`anon_inode_getfd`）上创建一个 `struct eventpoll` 对象。它的高扩展性完全源于内部
**两大核心数据结构**与 **事件回调机制**：

```text
                         +---------------------------------------------------+
                         |           Linux 内核: struct eventpoll             |
                         |                                                   |
  epoll_ctl(ADD/MOD/DEL) |   [1] 红黑树 (rbr: rb_root_cached)  O(log N)       |
  ───────────────────────┼──▶              [epitem: fd=12]                   |
                         |                 /             \                   |
                         |       [epitem: fd=5]       [epitem: fd=88]        |
                         |                                    │              |
                         |   每个 epitem 注册回调到目标        │              |
                         |   socket 的等待队列:               ▼              |
                         |   sk_wq ──▶ ep_poll_callback()                    |
                         |                     │                             |
                         |  (网卡收包中断 -> 软中断 -> TCP 协议栈 -> 触发回调)  |
                         |                     ▼                             |
                         |   [2] 双向就绪链表 (rdllist: list_head)    O(1)    |
                         |       HEAD ⇄ [epitem: fd=88] ⇄ [epitem: fd=5]     |
                         |                     │                             |
                         |                     ▼                             |
                         |   [3] 等待队列 (wq) 唤醒沉睡在 epoll_wait 的线程    |
                         +---------------------│-----------------------------+
                                               │ 仅拷贝活跃的 K 个 epoll_event
                                               ▼
                         用户空间: struct epoll_event events[1'024];  ──▶ O(K) 派发
```

### 全流程微秒级拆解：

1. **注册阶段（`epoll_ctl(epfd, EPOLL_CTL_ADD, cfd, &ev)`）**：
    - 在内核分配一个 `struct epitem`，以 `(file指针, fd)` 为键插入 `eventpoll->rbr` **红黑树**
      （查找、插入、去重、删除均为 $O(\log N)$）。
    - 同时调用目标套接字的 `vfs_poll` 注册钩子函数 **`ep_poll_callback`** 到该 Socket 的内核等待队列 `sk->sk_wq` 上。
2. **数据到达阶段（完全异步、零轮询）**：
    - 网卡收到 TCP 报文 -> DMA 写入内存 -> 触发硬中断 -> `NET_RX_SOFTIRQ` 软中断驱动 TCP 协议栈把 `sk_buff` 挂入
      `sk_receive_queue`。
    - 协议栈调用 `sk->sk_data_ready()` -> 自动触发 **`ep_poll_callback()`**。
    - `ep_poll_callback()` 以 **$O(1)$ 时间复杂度**将对应的 `epitem` 尾插进 `eventpoll->rdllist`（双向就绪链表），并唤醒阻塞在
      `eventpoll->wq` 上的 `epoll_wait` 线程！
3. **收获事件阶段（`epoll_wait(epfd, events, maxevents, timeout)`）**：
    - 只需检查 `rdllist` 是否为空：非空时把就绪节点批量转成 `struct epoll_event` 拷贝给用户态数组，直接返回活跃数量
      `nfds`。
      即使同时挂着 100 万条空闲长连接，`epoll_wait` 也只消耗 $O(K)$ CPU 周期！

---

## 4. 水平触发（LT）vs 边缘触发（ET）与非阻塞排空铁律

### 4.1 触发机制核心差异

| 特性                    | 水平触发（Level-Triggered，默认）                                            | 边缘触发（Edge-Triggered，`EPOLLET`）                                                                                 |
|:------------------------|:-----------------------------------------------------------------------------|:----------------------------------------------------------------------------------------------------------------------|
| **通知时机**            | 只要内核读缓冲区非空（或写缓冲区有空闲），**每次 `epoll_wait` 都会反复通知** | **仅在状态发生跃迁时通知一次**（读缓冲由空变非空、或新报文抵达；写缓冲由满变有空位）                                  |
| **内核 `rdllist` 行为** | `epoll_wait` 拷贝事件后，若 fd 仍就绪会将其**重新塞回 `rdllist`**            | `epoll_wait` 拷贝事件后**直接从 `rdllist` 移除**，不再重复投递                                                        |
| **性能优势**            | 编程简单，但未处理的 `EPOLLOUT` 或残留读数据会导致频繁无意义唤醒             | 显著减少 `epoll_wait` 返回次数与无效系统调用，是 Nginx、Netty Native Epoll 的首选模式                                 |
| **编程铁律**            | 允许只读部分数据（下次还会触发）                                             | **必须配合 `SOCK_NONBLOCK`，且每次触发必须循环调用 `accept4` / `recv` / `send` 直至返回 `EAGAIN` 或 `EWOULDBLOCK`！** |

### 4.2 `EPOLLET` 下的 3 条铁血编码准则（Modern C23 示例）

#### 准则 1：`accept4()` 必须循环抽干全连接队列

同一时刻可能有多个客户端完成三次握手，而 `EPOLLET` 可能只通知一次 `EPOLLIN`。如果只 `accept4()` 一次，其余连接会被饿死在
Accept Queue 中！

```c
for (;;) {
    struct sockaddr_in peer = {};
    socklen_t peer_len = sizeof(peer);
    auto cfd = accept4(listen_fd, (struct sockaddr *)&peer, &peer_len,
                       SOCK_NONBLOCK | SOCK_CLOEXEC);
    if (cfd < 0) {
        if (errno == EINTR) {
            continue;
        }
        if (errno == EAGAIN || errno == EWOULDBLOCK) {
            break; // 全连接队列已彻底抽干
        }
        if (errno == ECONNABORTED || errno == EPROTO) {
            continue; // 客户在握手后立刻断连，继续接收下一个
        }
        break; // 如 EMFILE 等资源耗尽，避免死循环
    }
    // 将 cfd 注册到 epoll (EPOLLIN | EPOLLET | EPOLLRDHUP)
}
```

#### 准则 2：`recv()` 必须循环读至 `EAGAIN`，并区分 `0`（对端关闭）与错误

```c
uint8_t chunk[4'096];
for (;;) {
    auto n = recv(cfd, chunk, sizeof(chunk), 0);
    if (n > 0) {
        // 追加至该连接私有的用户态 read_buf
    } else if (n == 0) {
        // 对端已发送 FIN（有序关闭写端）
        peer_eof = true;
        break;
    } else {
        if (errno == EINTR) {
            continue;
        }
        if (errno == EAGAIN || errno == EWOULDBLOCK) {
            break; // 内核接收缓冲已彻底读空
        }
        // 真实连接错误 (如 ECONNRESET)：关闭并清理连接
        close_conn(conn);
        return;
    }
}
```

#### 准则 3：`send()` / `sendfile()` 写至 `EAGAIN` 时才注册 `EPOLLOUT`

在非阻塞套接字上写数据，应 **直接先尝试写入**；只有遇到 `EAGAIN`（内核发送缓冲已满）时，才挂载 `EPOLLOUT` 等待下次可写边沿，写空后立刻摘除
`EPOLLOUT`！

---

## 5. 统一事件源：用 `timerfd` 与 `eventfd` 掌控一切

在纯 `epoll` 架构里，如何优雅地处理 **连接空闲超时检测**和 **跨线程任务唤醒**，而无需引入复杂的信号中断或脆弱的
`epoll_wait` 超时拼凑？
Linux 提供了两大“一切皆文件”神器，直接把定时器和线程通知变成普通 `fd` 纳入同一个 `epoll_wait` 循环：

### 5.1 `timerfd_create`：高精度内核定时器

```c
#include <stdint.h>
#include <sys/epoll.h>
#include <sys/timerfd.h>
#include <time.h>
#include <unistd.h>

static constexpr time_t TICK_SEC = 1;

auto tfd = timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK | TFD_CLOEXEC);
struct itimerspec its = {};
its.it_interval.tv_sec = TICK_SEC; // 每 1 秒周期触发
its.it_value.tv_sec = TICK_SEC;
timerfd_settime(tfd, 0, &its, nullptr);

// 注册进 epoll (EPOLLIN | EPOLLET)
// 触发回调时必须 read() 走 8 字节 uint64_t 过期次数直至 EAGAIN！
uint64_t expirations = 0;
while (read(tfd, &expirations, sizeof(expirations)) == (ssize_t)sizeof(expirations)) {
    // 驱动 LRU 空闲连接超时清理
}
```

> **关键陷阱**：如果忘了 `read(tfd, &expirations, 8)`，`timerfd` 内部计数不会清零——在 LT 模式下会造成 100% CPU 死循环唤醒，在
> ET 模式下则会导致后续定时事件不再产生边沿而彻底失效！

### 5.2 `eventfd`：极致轻量的跨线程事件循环唤醒

在 Multi-Reactor（多事件循环线程）或线程池向 I/O 线程回传结果时，如果 I/O 线程正阻塞在 `epoll_wait` 中，工作线程只需对 I/O
线程持有的 `eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC)` 写入一个 `uint64_t val = 1;`（8 字节，零管道路由开销），即可微秒级唤醒目标
`epoll_wait`（Netty `EpollEventLoop.wakeup()` 与 Redis/Envoy 底层均使用 `eventfd`）。

---

## 6. Java NIO / Netty / Go 开发者心智转换对照

| 概念               | Java NIO / Netty / Go 视角                                                                                               | Linux Native C23 底层视角                                                       |
|:-------------------|:-------------------------------------------------------------------------------------------------------------------------|:--------------------------------------------------------------------------------|
| **事件多路复用器** | Java `Selector.open()`；Netty `EpollEventLoopGroup`；Go `runtime.netpoll`                                                | 直接操作 `epoll_create1(EPOLL_CLOEXEC)` + `epoll_ctl` + `epoll_wait`            |
| **触发模式**       | JDK 原生 NIO 仅支持 LT；Netty `netty-transport-native-epoll` 默认启用 **ET (`EPOLLET`)**；Go `netpoller` 底层也是 **ET** | 直接指定 `EPOLLIN \| EPOLLET \| EPOLLRDHUP`，精确控制每次系统调用与缓冲排空     |
| **定时任务调度**   | Netty `HashedWheelTimer` / `EventLoop.scheduleAtFixedRate()`                                                             | `timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK \| TFD_CLOEXEC)` 统一接入 `epoll` |
| **跨线程唤醒**     | `Selector.wakeup()`（JDK 底层用 pipe，Netty Epoll 底层用 `eventfd`）                                                     | 直接创建 `eventfd(0, EFD_NONBLOCK \| EFD_CLOEXEC)` 写入 `uint64_t(1)` 唤醒      |

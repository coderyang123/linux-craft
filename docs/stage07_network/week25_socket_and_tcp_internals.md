# 阶段七（第二十五周）：Linux Socket API、TCP 状态机与内核网络协议栈剖析

> **模块目标**：从 Linux 内核视角透彻理解 Socket 抽象、TCP 三次握手/四次挥手完整状态机、半连接（SYN）与全连接（Accept）双队列机制，掌握
> `TIME_WAIT`/`CLOSE_WAIT` 根因排查、`SO_REUSEPORT`/`TCP_NODELAY` 等核心套接字选项，以及 TCP 字节流无边界本质与分帧协议设计。

---

## 1. Socket 抽象与 Linux 内核网络数据路径

在 Linux “一切皆文件” 的设计哲学下，一个网络套接字（Socket）在进程的文件描述符表（`files_struct`）中表现为一个普通整数 `fd`，
但其底层通过 VFS `sockfs` 桥接到内核网络子系统的 `struct socket` 与传输层控制块 `struct sock`（TCP 对应
`struct tcp_sock`）：

```text
用户空间 (Ring 3)
  int fd = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
       │
       ▼  syscall: sys_socket / sys_send / sys_recv
───────────────────────────────────────────────────────────────────────────────
内核空间 (Ring 0)
  进程 fd_array[fd] ──▶ struct file (f_op = socket_file_ops)
                             │
                             ▼
                       struct socket (通用套接字层)
                             │
                             ▼
                       struct tcp_sock (继承自 inet_sock / sock)
                        ├── sk_receive_queue : [ sk_buff ] ⇄ [ sk_buff ]  (接收缓冲队列)
                        ├── sk_write_queue   : [ sk_buff ] ⇄ [ sk_buff ]  (发送缓冲队列)
                        ├── icsk_accept_queue: SYN 半连接队列 + Accept 全连接队列
                        └── sk_data_ready()  : 唤醒阻塞线程或触发 epoll 回调
                             │
                             ▼
                       IP 层路由 ──▶ qdisc 排队规则 ──▶ 网卡驱动 (Ring Buffer + DMA)
```

> **核心数据结构 `struct sk_buff`（Socket Buffer）**：内核中每一份网络数据包都由 `sk_buff` 描述。协议栈各层（以太网帧头、IP
> 头、TCP 头、应用载荷）通过移动 `sk_buff` 内部的 `head`/`data`/`tail`/`end` 指针完成封装与解封装，极大减少内核态数据拷贝。

---

## 2. TCP 状态机：三次握手、四次挥手与双队列内核机制

### 2.1 完整 TCP 状态迁移图（Client vs Server）

```text
                 客户端 (Active Open/Close)                 服务端 (Passive Open/Close)
                 ==========================                 ===========================
                         [ CLOSED ]                                  [ CLOSED ]
                             │                                           │ socket() + bind()
                             │ connect()                                 │ + listen()
                             │ ── SYN (seq=x) ─────────────────────────▶ ▼
                        [ SYN_SENT ]                                [ LISTEN ]
                             │                                           │ (写入 SYN 半连接队列)
                             │ ◀── SYN+ACK (seq=y, ack=x+1) ──────────── ▼
                             │                                      [ SYN_RCVD ]
                             │ ── ACK (ack=y+1) ───────────────────────▶ │ (移入 Accept 全连接队列)
                             ▼                                           ▼
                       [ ESTABLISHED ]                             [ ESTABLISHED ]
                             │                                           │ accept4() 取出新 fd
                             │ ◀══════════════ 全双工字节流通信 ════════════▶ │
                             │                                           │
                             │ close() / shutdown(SHUT_WR)               │
                             │ ── FIN (seq=u) ─────────────────────────▶ ▼
                       [ FIN_WAIT_1 ]                              [ CLOSE_WAIT ]
                             │ ◀── ACK (ack=u+1) ─────────────────────── │ (recv() 返回 0!)
                             ▼                                           │ (等待业务调用 close())
                       [ FIN_WAIT_2 ]                                    │
                             │ ◀── FIN (seq=v) ───────────────────────── ▼
                             │                                      [ LAST_ACK ]
                             │ ── ACK (ack=v+1) ───────────────────────▶ │
                             ▼                                           ▼
                       [ TIME_WAIT ] (持续 2MSL = 60s)               [ CLOSED ]
                             │ 超时释放 4 元组
                             ▼
                         [ CLOSED ]
```

### 2.2 内核双队列深度剖析：SYN Backlog vs Accept Queue

当服务端执行 `listen(lfd, backlog)` 后，内核为该监听套接字维护 **两条截然不同的队列**：

```text
  客户端发来 SYN               收到客户端第 3 次 ACK            服务端调用 accept4()
        │                              │                               │
        ▼                              ▼                               ▼
+------------------------+     +-------------------------+     +---------------+
|  SYN Queue (半连接队列)  | ──▶ | Accept Queue (全连接队列) | ──▶ | 返回已连接 cfd  |
|   状态: SYN_RCVD        |     |   状态: ESTABLISHED      |     | 交由 epoll 管理|
+------------------------+     +-------------------------+     +---------------+
  上限受控于 (Linux 4.4+):        上限受控于:
  sk_max_ack_backlog =           min(listen() 的 backlog 参数,
    min(backlog, somaxconn)          /proc/sys/net/core/somaxconn)
  (tcp_max_syn_backlog 协同
   syncookie 触发阈值)
```

1. **半连接队列（SYN Queue）**：
    - 存放已收到 `SYN` 并回复 `SYN+ACK`、正在等待对端第三次 `ACK` 的连接（`SYN_RCVD`）。
    - **Linux 4.4+ 真实上限语义**：内核将半连接队列与全连接队列统一受控于 `sk_max_ack_backlog = min(backlog, somaxconn)`
      ；而 `/proc/sys/net/ipv4/tcp_max_syn_backlog` 主要用于与 `tcp_syncookies` 回退机制交互（在队列接近上限或启用
      `syncookies=1` 时决定何时无状态签发 SYN cookie，不再是简单的三者取 `min`）。
    - **SYN Flood 防护**：Linux 默认启用 `/proc/sys/net/ipv4/tcp_syncookies = 1`。当半连接队列打满时，内核不再分配
      `request_sock` 内存，而是把连接摘要编码进 `SYN+ACK` 的初始序列号（ISN）中无状态校验。
2. **全连接队列（Accept Queue）**：
    - 存放已完成三次握手（`ESTABLISHED`）、等待用户态 `accept4()` 取走的连接。
    - **真实容量公式**：`Actual_Accept_Queue_Max = min(backlog, net.core.somaxconn)`。在 Ubuntu 24.04（现代 5.4+ / 6.x 内核）中
      `somaxconn` 默认为 `4096`。
    - **全连接队列溢出后果**：
        - 当 `net.ipv4.tcp_abort_on_overflow = 0`（默认）：内核直接丢弃客户端的第三次 `ACK`，随后按退避周期重传 `SYN+ACK`，
          导致客户端建连延迟飙升至 `1s / 3s / 7s`！
        - 当 `net.ipv4.tcp_abort_on_overflow = 1`：内核直接回发 `RST`，客户端立刻收到
          `ECONNRESET (Connection reset by peer)`。
    - **线上排障命令**：
      ```bash
      # 查看监听队列当前积压 (Recv-Q) 与上限 (Send-Q)
      ss -lnt '( sport = :8080 )'
      # 查看自开机以来全连接队列溢出与半连接丢包累计计数
      nstat -az TcpExtListenOverflows TcpExtListenDrops
      ```

---

## 3. `TIME_WAIT` 与 `CLOSE_WAIT` 根因与诊断

### 3.1 `TIME_WAIT`（主动关闭方的 2MSL 守护态）

**只有主动先调用 `close()` 发送第一个 `FIN` 的一方**才会进入 `TIME_WAIT`，在 Linux 内核中硬编码持续 `60 秒`
（`TCP_TIMEWAIT_LEN = 60 * HZ`，即 `2MSL`）。

- **为什么不能取消 `TIME_WAIT`？**
    1. **可靠终止四次挥手**：如果最后一个 `ACK` 在网络中丢失，被动方会重传 `FIN`；主动方停留在 `TIME_WAIT` 才能补发 `ACK`，
       否则被动方收到 `RST` 报错。
    2. **防止迷途旧报文污染新连接**：保证本次四元组 `(src_ip, src_port, dst_ip, dst_port)`
       上仍在路由网络中延迟游荡的旧分组自然消亡，不会被随后复用的同四元组新连接误收。
- **高并发短连接下的危害与解法**：
    - 若客户端/反向代理（如 Nginx 上游代理）频繁主动断连，会导致本地临时端口区间（`net.ipv4.ip_local_port_range`）耗尽，新
      `connect()` 返回 `EADDRNOTAVAIL`。
    - **正确治理顺序**：
        1. **首选 HTTP/1.1 Keep-Alive 长连接复用**（彻底消除高频建连/断连）。
        2. 扩大临时端口范围：`net.ipv4.ip_local_port_range = 10240 65535`。
        3. 客户端侧可开启 `net.ipv4.tcp_tw_reuse = 1`（依赖 TCP 时间戳选项 `tcp_timestamps = 1`，允许新出站连接安全复用超过
           1 秒的 `TIME_WAIT` 端口）。

### 3.2 `CLOSE_WAIT`（被动关闭方的致命代码 Bug）

当对端主动关闭连接发来 `FIN` 后，本端内核自动回复 `ACK` 并把套接字置为 `CLOSE_WAIT`，随后通知应用层 `recv()` 返回 `0`。

- **正常生命周期**：极短（微秒级），应用层读到 `0` 后迅速清理资源并调用 `close(fd)`，连接立刻转为 `LAST_ACK` -> `CLOSED`。
- **线上出现大量 `CLOSE_WAIT` 的唯一本质**：**本端代码 Bug**——忘记在 `recv() == 0` 或异常分支调用 `close(fd)`，
  或者工作线程发生死锁/阻塞，迟迟没机会执行 `close(fd)`。这会持续泄漏文件描述符直至耗尽 `RLIMIT_NOFILE`（`EMFILE`）
  导致整个服务瘫痪！

---

## 4. 关键 Socket 选项深度解析（Modern C23 实战）

```c
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include <arpa/inet.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <stdint.h>
#include <sys/socket.h>
#include <unistd.h>

static constexpr int LISTEN_BACKLOG = 4'096;

[[nodiscard]] int create_optimized_listener(uint16_t port) {
    // 原子化设置非阻塞与 CLOEXEC，避免额外 fcntl 系统调用及 fork 泄漏 fd
    auto lfd = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (lfd < 0) {
        return -1;
    }

    int enable = 1;
    // 1. 允许绑定处于 TIME_WAIT 状态的端口，服务端秒级重启必备
    if (setsockopt(lfd, SOL_SOCKET, SO_REUSEADDR, &enable, sizeof(enable)) < 0) {
        close(lfd);
        return -1;
    }
    // 2. 允许多个进程/线程各自绑定同一 IP:Port，内核按四元组哈希无锁分发新连接
    if (setsockopt(lfd, SOL_SOCKET, SO_REUSEPORT, &enable, sizeof(enable)) < 0) {
        close(lfd);
        return -1;
    }
    // 3. 禁用 Nagle 算法，消除小包请求与 Delayed ACK 叠加引起的 40ms 延迟毛刺
    if (setsockopt(lfd, IPPROTO_TCP, TCP_NODELAY, &enable, sizeof(enable)) < 0) {
        close(lfd);
        return -1;
    }

    struct sockaddr_in addr = {};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    addr.sin_port = htons(port);

    if (bind(lfd, (struct sockaddr *)&addr, sizeof(addr)) < 0 ||
        listen(lfd, LISTEN_BACKLOG) < 0) {
        close(lfd);
        return -1;
    }
    return lfd;
}
```

### 4.1 三大核心选项的内核原理

| 选项               | 所在层级      | 内核行为与工程意义                                                                                                                                                                                                                                                                                                                                                                  |
|:-------------------|:--------------|:------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------|
| **`SO_REUSEADDR`** | `SOL_SOCKET`  | 允许 `bind()` 立即复用处于 `TIME_WAIT` 的本地地址端口。没有它，服务器崩溃或重启时会在 60 秒内反复遭遇 `EADDRINUSE` 无法拉起。                                                                                                                                                                                                                                                       |
| **`SO_REUSEPORT`** | `SOL_SOCKET`  | 允许同一主机上多个相同 UID 的 Worker 进程/线程各自独立 `socket() + bind() + listen()` 同一端口。内核在收到 `SYN` 时，根据客户端四元组哈希直接路由至其中一个监听套接字的独立 Accept Queue，**从内核层彻底根除多核 Accept 惊群与锁竞争**（Nginx `reuseport` 指令核心原理）。                                                                                                          |
| **`TCP_NODELAY`**  | `IPPROTO_TCP` | 关闭 **Nagle 算法**。Nagle 算法规定：若已有未确认（in-flight）数据且当前待发数据小于 MSS，则攒包等待 ACK。当发送端开启 Nagle（连续两次小 `write`，如先写 HTTP Header 再写小 Body）而接收端开启 **TCP Delayed ACK（默认延迟 40ms）** 时，双方互相干等，直接制造出极其隐蔽的 **40ms P99 延迟灾难**！现代 RPC/HTTP 服务器标配开启 `TCP_NODELAY`（并配合应用层聚合写缓冲或 `writev`）。 |

---

## 5. TCP 字节流本质（破解“粘包/拆包”迷思）与网络字节序

### 5.1 为什么 TCP 根本没有“消息边界”？

初学者常说“TCP 粘包”，但从 TCP 协议设计来看，**TCP 是纯粹的无边界字节流（Byte Stream）协议**，底层根本不存在应用层的“包”概念！

```text
应用层两次 send():     [ HTTP Req #1 (60B) ]   [ HTTP Req #2 (60B) ]
                             │                        │
                             ▼                        ▼
发送端内核写缓冲:   ┌──────────────────────────────────────────────────┐
(sk_write_queue)   │ H T T P  R e q  # 1 ... H T T P  R e q  # 2 ... │
                   └──────────────────────────────────────────────────┘
                             │ 内核根据 MSS (通常 1460B)、拥塞窗口 (cwnd)、
                             │ 对端接收窗口 (rwnd) 任意切分或合并为 TCP 段！
                             ▼
传输中的 TCP 段:    [ Segment A: Req#1 全部 + Req#2 前 20 字节 ]  [ Segment B: Req#2 剩余 40 字节 ]
                             │
                             ▼
接收端内核读缓冲:   ┌──────────────────────────────────────────────────┐
(sk_receive_queue) │ 连续字节流：一次 recv() 可能只读到 1 字节，也可能读到 2.5 个请求 │
                   └──────────────────────────────────────────────────┘
```

因此，**任何基于 TCP 的应用层协议都必须自行定义分帧（Framing）边界**：

1. **定界符分帧**：如 HTTP 头部以 `\r\n\r\n` 结束，Redis RESP / 阶段九 `craft-kv`（RESP2 + Inline 文本协议）行以 `\r\n` 结束。
2. **显式长度声明**：如 HTTP/1.1 的 `Content-Length: N` 指定 Body 精确字节数，或 RESP2 的 `$len\r\n<bytes>\r\n` 块字符串长度前缀。
3. **二进制定长帧头**：如 `[4B Total Length][Payload]`（广泛用于 gRPC、Kafka、MySQL 等二进制网络协议；阶段九 `craft-kv` 的磁盘
   WAL 日志也采用了定长 21 字节二进制帧头）。

### 5.2 网络字节序（Big-Endian）与地址转换

x86-64 / ARM64 主机 CPU 通常采用**小端序（Little-Endian，低位字节在低地址）**，而 TCP/IP 协议栈规定网络传输统一采用
**大端序（Big-Endian / Network Byte Order）**。

```c
#include <arpa/inet.h>
#include <netinet/in.h>
#include <stdint.h>

// 端口与整数转换（主机序 <-> 网络序）
uint16_t net_port = htons(8'080);   // 0x1F90 -> 网络字节流 [0x1F, 0x90]
uint16_t host_port = ntohs(net_port);

// IPv4 / IPv6 文本 <-> 二进制安全转换（可重入、线程安全）
struct in_addr ipv4 = {};
int ok = inet_pton(AF_INET, "127.0.0.1", &ipv4);   // ok == 1 表示合法

char ip_text[INET_ADDRSTRLEN] = {};
const char *res = inet_ntop(AF_INET, &ipv4, ip_text, sizeof(ip_text));
```

---

## 6. Java / Netty / Nginx 开发者心智转换对照

| 概念              | Java / Netty / Nginx 视角                                                                  | Linux Native C23 底层视角                                                                                 |
|:------------------|:-------------------------------------------------------------------------------------------|:----------------------------------------------------------------------------------------------------------|
| **监听配置**      | Netty `.option(ChannelOption.SO_BACKLOG, 4096)`；Nginx `listen 80 reuseport backlog=4096;` | `setsockopt(SO_REUSEADDR / SO_REUSEPORT)` + `listen(fd, 4'096)`，真实队列深度取 `min(backlog, somaxconn)` |
| **禁用 Nagle**    | Netty `.childOption(ChannelOption.TCP_NODELAY, true)`；Nginx `tcp_nodelay on;`             | `setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one))` 规避与 Delayed ACK 的 40ms 死锁             |
| **粘包/拆包解码** | Netty `ByteToMessageDecoder` / `HttpRequestDecoder` + `ByteBuf`                            | 每个连接维护独立 `craft_buf_t read_buf` + 增量有限状态机 `http_parse_request()`                           |
| **连接泄漏排查**  | 监控 Tomcat/Netty 活跃连接池、GC 与 `jstack`                                               | 直接执行 `ss -tanp state close-wait` 与 `ls /proc/<pid>/fd \| wc -l` 秒级定位内核态套接字泄漏             |

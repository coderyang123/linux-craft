# 阶段七（第二十七周）：Reactor 高并发模式、零拷贝 `sendfile` 与 HTTP/1.1 状态机

> **模块目标**：深入掌握 Reactor 设计模式及其在 Nginx、Netty、Redis 中的工业级演进，攻克非阻塞连接读写缓冲与动态 `EPOLLOUT`
> 背压控制、内核零拷贝 `sendfile()` 数据路径、以及可抗任意 TCP 拆包与流水线的增量式 HTTP/1.1 有限状态机解析器。

---

## 1. Reactor 模式与工业级网络架构全景

Reactor（反应器）模式的核心思想是 **“事件驱动 + 分发器解耦（Don't call us, we'll call you）”**：由统一的事件循环（
`event_loop_t`）监听所有 I/O 描述符与定时器，事件就绪时自动回调对应句柄处理器（`Acceptor` / `Connection Handler` /
`Timer Sweeper`）。

### 1.1 单 Reactor 单线程 vs Multi-Reactor（One-Loop-Per-Thread）

```text
【模型 A：单 Reactor 单线程（lab07_reactor_http / Redis 主逻辑）】
                     ┌──────────────────────────────────────┐
   Client ──SYN──▶   │          Single Event Loop           │
   Client ──HTTP──▶  │   epoll_wait() ──▶ on_listen_event() │
   timerfd ──tick──▶ │                ──▶ on_conn_event()   │ ──▶ 零锁竞争、极高 L1 Cache 命中率
                     │                ──▶ on_idle_timer()   │
                     └──────────────────────────────────────┘

【模型 B：多 Reactor / One-Loop-Per-Thread（Nginx / Netty / Envoy 生产扩展）】
   方式 1 (Nginx SO_REUSEPORT): 多个独立进程/线程各自绑定同一端口 + 独立 epoll Loop，内核哈希无锁分流！
   方式 2 (Netty Boss+Worker):  Boss Loop 仅负责 accept4()，Round-Robin 派发 cfd 给 N 个 Worker Loop。
```

### 1.2 三大传奇系统网络模型横向对照

| 维度             | **Redis (6.x/7.x)**                         | **Nginx**                                             | **Netty (Native Epoll)**                                        | **`lab07_reactor_http`**                                                                                                           |
|:-----------------|:--------------------------------------------|:------------------------------------------------------|:----------------------------------------------------------------|:-----------------------------------------------------------------------------------------------------------------------------------|
| **核心模型**     | 单 Reactor 命令执行 + 可选多线程 I/O 编解码 | Multi-Process + 每进程单线程 `epoll` + `SO_REUSEPORT` | 主从 Multi-Reactor（Boss + Worker 线程池，One-Loop-Per-Thread） | 单进程单线程 `epoll` ET Reactor（已开启 `SO_REUSEPORT` 支持多进程分流；完整的 Nginx 式生产架构还需 master 监管、热重启与共享配置） |
| **触发模式**     | `epoll` LT（简洁稳定）                      | `epoll` **ET**                                        | `epoll` **ET**                                                  | `epoll` **ET** (`EPOLLET`)                                                                                                         |
| **定时机制**     | `aeTimeEvent` + `epoll_wait` 超时           | 红黑树定时器 + `epoll_wait` 超时                      | `PriorityQueue` / 时间轮                                        | 内核 **`timerfd`** 统一接入 `epoll` + O(1) 移尾 LRU 链表                                                                           |
| **静态文件传输** | N/A（内存 KV）                              | **`sendfile()`** 零拷贝                               | `FileRegion` -> **`sendfile()`**                                | **`sendfile()`** 零拷贝分块传输                                                                                                    |

---

## 2. 非阻塞连接缓冲与动态 `EPOLLOUT` 背压控制

在非阻塞 I/O 世界中，每个已建立的 TCP 连接（`http_conn_t`）必须拥有独立的用户态 **读缓冲区（`read_buf`）** 与 **写缓冲区（
`write_buf`）**：

### 2.1 自动紧缩动态缓冲区（`craft_buf_t`）

```text
  data (堆内存块, capacity 字节)
 ┌────────────────┬────────────────────────────┬─────────────────────┐
 │ 已消费废弃区    │       当前可读数据区         │     剩余可写空间     │
 │ [0, read_pos)  │   [read_pos, write_pos)    │ [write_pos, cap)    │
 └────────────────┴────────────────────────────┴─────────────────────┘
  ▲                ▲                            ▲                     ▲
  0             read_pos                    write_pos             capacity
```

- **O(1) 归零**：当 `buf_consume()` 将数据全部读完时，立即重置 `read_pos = write_pos = 0`，零内存拷贝！
- **原地自动紧缩（Compaction）**：`buf_ensure_writable()` 在尾部可写空间不足且 `read_pos > 0` 时（以及 `buf_consume()` 在
  `read_pos >= capacity / 2` 时）执行一次 `memmove` 将未读数据前移归零，避免频繁 `realloc` 导致内存碎片和暴涨。
- **容量硬上限（`CRAFT_BUF_MAX_CAP = 16 MiB`）**：防止恶意慢速客户端（Slowloris）或失控响应队列撑爆进程内存。

### 2.2 动态开关 `EPOLLOUT`：拒绝 100% CPU 空转，实现精准背压

**致命误区**：绝对不要在新建连接时就给 fd 常驻注册 `EPOLLIN | EPOLLOUT`！因为只要内核 TCP 发送缓冲区哪怕有 1
字节空闲（绝大多数时间都是空的），套接字就处于“可写”态，会导致无休止的唤醒风暴。

**工业级标准协议（动态按需开关）**：

1. **默认态**：连接创建时只注册 `EPOLLIN | EPOLLET | EPOLLRDHUP`（`conn->want_write = false`）。
2. **快速发送路径（Fast Path）**：构造完 HTTP 响应写入 `write_buf` 后， **立即在当前回调内直接调用非阻塞 `send()` /
   `sendfile()`**。对于中小响应，内核发送缓冲直接一次性吞下全部字节，连一次 `epoll_ctl(EPOLL_CTL_MOD)` 系统调用都省了！
3. **背压慢速路径（Backpressure Path）**：当响应巨大或客户端接收慢导致内核发送缓冲写满时，`send()` / `sendfile()` 返回 `-1`
   且 `errno == EAGAIN`。此时检查 `!conn->want_write`，通过 `el_mod_fd()` 临时开启 `EPOLLOUT` 并置 `want_write = true`。
4. **排空摘除**：一旦网络发包腾出发送窗口，`epoll_wait` 通知 `EPOLLOUT`，回调续传剩余字节；当 `write_buf` 与 `file_fd`
   全部清空后，立刻调用 `el_mod_fd()` 摘除 `EPOLLOUT`（`want_write = false`）！

---

## 3. 零拷贝静态文件服务：`sendfile()` 内核数据路径对比

### 3.1 传统 `read()` + `write()` 的 4 次模式切换 + 4 次数据拷贝

```text
磁盘 ──(1. DMA 拷贝)──▶ 内核 Page Cache ──(2. CPU 拷贝)──▶ 用户态 buf[]
                                                                │
NIC ◀──(4. DMA 拷贝)──  内核 Socket Buffer ◀──(3. CPU 拷贝)──────┘
  ★ 代价：4 次 Ring3↔Ring0 模式切换 (mode switch) + 2 次昂贵的 CPU 内存拷贝 + 污染 CPU Cache！
```

### 3.2 Linux `sendfile()` + 网卡 Scatter-Gather DMA 零拷贝

```text
磁盘 ──(1. DMA 拷贝)──▶ 内核 Page Cache
                             │ (仅向 Socket Buffer 追加 Page 描述符指针与长度，0 字节 CPU 拷贝！)
                             ▼
NIC ◀──(2. SG-DMA 直接从 Page Cache 抓取载荷)── 内核 Socket Buffer (仅含协议头 + 描述符)
  ★ 代价：仅 2 次模式切换 (mode switch，1 次 sendfile 系统调用) + 0 次 CPU 拷贝 + 数据全程不进用户态！
```

### 3.3 非阻塞 Reactor 中的 `sendfile()` 分块续传要点

1. **严格保序**：必须先将 `write_buf` 中的 HTTP 响应头（`HTTP/1.1 200 OK ... Content-Length: N\r\n\r\n`）全部 `send()`
   完毕后，才能开始调用 `sendfile(conn->fd, conn->file_fd, &conn->file_offset, chunk)` 发送文件体。
2. **分块调用（单次 256 KiB 上限）、`EAGAIN` 续传与截断关闭**：`sendfile()` 自动推进 `&conn->file_offset` 并返回实际写入套接字的字节数。
   `flush_write()` 在写循环中每次系统调用限定发送 `min(file_remaining, 262'144)` 直至发完或遇到 `EAGAIN`（遇 `EAGAIN` 时通过
   `EPOLLOUT` 断点续传）；若发送中途静态文件被外部截断导致 `sendfile() == 0`，服务端**立即关闭连接**以避免响应卡死或错帧。
3. **由调用方忽略 `SIGPIPE`**：`sendfile()` 没有 `MSG_NOSIGNAL` 参数，本库将信号策略交给宿主进程——`main.c` 在启动时通过
   `sigaction(SIGPIPE, SIG_IGN)` 全局屏蔽，防止客户端中途断开击毙服务器。

---

## 4. 增量式 HTTP/1.1 有限状态机（FSM）解析器

由于 TCP 字节流可能把一个 100 字节的 HTTP 请求拆成 100 次 1 字节的 `recv()`，也可能把 3 个 Keep-Alive 流水线请求合在 1 次
`recv()` 里送达， **绝不能假设一次 `recv()` 就是完整请求**！

### 4.1 解析器状态转移图

```text
                    找到首行 "\r\n" 且格式/路径合法
  ┌───────────────────┐ ──────────────────────────▶ ┌───────────────────┐
  │ HTTP_STATE_       │                             │ HTTP_STATE_       │◀──┐ 解析一条 Header
  │ REQUEST_LINE      │ ── 语法/方法/版本/路径非法 ──┐ │ HEADERS           │───┘ (非空行循环)
  └───────────────────┘                           │ └───────────────────┘
                                                  │    │       │       │
                           头部超限/格式非法/Body   │    │       │       │ 遇空行 "\r\n"
                           超限或 malloc 失败      │    │       │       │ Content-Length > 0
                                                  │    │       │       ▼
                                                  │    │  遇空行 "\r\n" ┌───────────────────┐
                                                  │    │ Content-Length │ HTTP_STATE_BODY   │
                                                  │    │     == 0       │ (按精确长度累积)   │
                                                  │    │       │        └─────────┬─────────┘
                                                  │    │       ▼                  │ 累积完成
                                                  │    │ ┌───────────────┐        │
                                                  │    │ │HTTP_STATE_DONE│◀───────┘
                                                  │    │ │   (返回 OK)    │
                                                  │    │ └───────────────┘
                                                  ▼    ▼
                         ┌──────────────────────────────────────────────────┐
                         │ HTTP_STATE_ERROR (回 400 Bad Request 并关闭连接)  │
                         └──────────────────────────────────────────────────┘
```

### 4.2 协议健壮性（RFC 9112）与安全防线设计

1. **HTTP/1.1 Keep-Alive、版本回显与流水线（Pipelining）**：
    - `HTTP/1.1` 默认 `keep_alive = true`，`HTTP/1.0` 默认 `keep_alive = false` 并按请求版本**回显 `HTTP/1.0` 状态行**
      ；解析多条 `Connection` 头部时 **`Connection: close` 具有粘性（sticky）**，不会被后续 `keep-alive` 覆盖。
    - 解析器通过出参 `*consumed` 精确告知已消费字节数，**绝不吞噬紧随其后的下一条流水线请求的字节**！外层
      `process_requests()` 在 `conn->file_fd < 0` 前提下循环消费 `read_buf` 中所有完整请求，且 `peer_eof` 状态会在
      `sendfile` 进行中保留已缓冲的流水线请求（仅当 `file_fd < 0` 且无更多可解析请求时才关闭）。
2. **RFC 9112 合规校验与防请求走私（HTTP Request Smuggling）**：
    - **强制 `Host` 头部**：HTTP/1.1 请求必须包含且仅包含 **1 个 `Host` 头部**，缺失或重复直接返回 `400 Bad Request`。
    - **方法状态码语义**：不支持的已识别方法返回 `405 Method Not Allowed`（附带 `Allow: GET, HEAD, POST`）；未知方法返回
      `501 Not Implemented`。
    - **请求目标与请求体限制**：按 RFC 9112 §3.2 拒绝含 `#fragment` 的请求目标；拒绝 `GET`/`HEAD` 携带请求体；严格校验
      `Content-Length` 为无符号纯十进制且不超过 `HTTP_MAX_BODY_BYTES (4 MiB)`；遇到冲突的重复 `Content-Length` 或
      **刻意拒绝不支持的 `Transfer-Encoding`** 一律返回 `400 Bad Request`。
    - 严禁请求行与 Header 中出现裸 `\r`、`\n`、控制字节或 `\0` 注入字符。
3. **单次 `%20` 百分号解码与双层路径穿越防御（Path Traversal Defense-in-Depth）**：
    - **第一层（解析层 + 静态路径 `percent_decode_once`）**：执行**单遍**百分号解码（例如正确支持 `%20`
      空格文件名，但坚决避免双重解码），严格拦截 `%2f`（`/`）、`%5c`（`\`）、`%00`（NUL）、控制字符与任意 `..` 段。
    - **第二层（文件系统层 `realpath` 校验）**：对拼接后的磁盘路径调用 `realpath()` 解析全部符号链接，强制验证规范化绝对路径必须以
      `doc_root` 为前缀，彻底封死软链接逃逸！
4. **事件循环抗饥饿与 FD 耗尽恢复**：
    - 单连接单轮读预算上限 `CONN_READ_BUDGET_PER_TICK = 256 KiB`（避免单条高速连接饿死其余连接）；
    - 在 `EPOLLET` 下若 `accept4()` 遭遇 `EMFILE`/`ENFILE`，设置 `accept_paused = true`，待任意连接关闭腾出 FD 后自动恢复接收。

---

## 5. 防御性工程细节：世代号防 ABA 与 O(1) LRU 超时清理

### 5.1 为什么不在 `epoll_event.data.ptr` 直接存连接指针？

假设单次 `epoll_wait` 同时返回 2 个事件：`events[0]` 是 `timerfd`（判定连接 `fd=8` 空闲超时并执行 `close(8)` +
`free(conn8)`），而 `events[1]` 恰好就是刚被释放的 `fd=8` 的迟到 `EPOLLIN` 事件！如果直接把 `conn8` 存进 `data.ptr`，派发
`events[1]` 时就会立即触发 **Use-After-Free 段错误**！

`lab07_reactor_http` 的 `event_loop.c` 采用 **槽位表 + 32 位世代号（Generation）** 完美根治：

```c
// 高 32 位存世代号 gen，低 32 位存 fd
ev.data.u64 = ((uint64_t)gen << 32) | (uint64_t)(uint32_t)fd;
```

每次 `el_del_fd()` 都将 `slots[fd].active = false` 并递增 `slots[fd].gen++`。即使在同一次事件循环中关闭了 `fd=8`
甚至立刻被新连接复用了 `fd=8`，旧事件里携带的旧 `gen` 必然不匹配，派发器安全跳过，彻底杜绝悬挂指针与 ABA 串话。

### 5.2 O(1) LRU 链表实现秒级空闲连接回收

每次连接读写活跃时调用 `conn_touch(conn)` 更新 `CLOCK_MONOTONIC` 纳秒时间戳，并以 $O(1)$ 指针操作将该连接移至双向链表尾部
`conn_tail`。当 1 秒一次的 `timerfd` 触发 `on_idle_timer()` 时，只需从最陈旧的 `conn_head` 向后遍历清理， **遇到第一个未超时连接即可立即
`break`**——即使在线 5 万条活跃连接，每次超时检查的均摊耗时也接近 $O(1)$！

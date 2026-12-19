# 阶段七实战排错演练：高并发网络编程 3 大经典生产事故复现与排查

> **实验目标**：亲手复现并诊断 Linux `epoll` 网络服务器中最致命的 3 类线上故障——**`SIGPIPE` 静默崩溃**、**`EPOLLET`
> 边缘触发饥饿（数据卡死）**、以及
> **`CLOSE_WAIT` 文件描述符泄漏与 `TIME_WAIT` 风暴**，熟练运用 `strace`、`ss` 与 `/proc/<pid>/fd` 定位内核级网络状态异常。

---

## 实验 1：半关闭 Socket 写入触发 `SIGPIPE` 导致服务端静默闪退

### 故障原理

在 TCP 协议中，当客户端强制断开或发送 `RST` 报文后，服务端若继续对该已关闭的 Socket 执行第二次 `write()` 或 `sendfile()`：

1. 内核不仅让系统调用返回 `-1` 并置 `errno = EPIPE`。
2. 内核还会立即向当前进程投递 **`SIGPIPE`（信号编号 13）**。
3. **`SIGPIPE` 的默认动作是直接终止进程（Terminate）**，进程退出码为 `128 + 13 = 141`，且 **不会产生 Core Dump、不会打印任何
   C 语言报错日志**！在公网高并发环境中，任何一个用户在下载静态文件途中直接关掉浏览器标签页，就会瞬间击毙整个服务器进程。

### 复现步骤

1. 在 `labs/lab07_reactor_http/src/main.c` 中，临时注释掉 `main()` 里忽略 `SIGPIPE` 的代码（本库把 `SIGPIPE`
   策略交由调用方进程控制），并在 `labs/lab07_reactor_http/src/http_server.c` 中将
   `flush_write()` 的 `MSG_NOSIGNAL` 暂时改为 `0`（仅作故障演练，演练后务必恢复！）。
2. 准备一个 10 MiB 测试文件并在仓库根目录重新编译启动服务：
   ```bash
   cmake -B build -G Ninja -DCMAKE_BUILD_TYPE=Debug
   cmake --build build --target reactor_http_server -j
   mkdir -p /tmp/craft_www
   dd if=/dev/zero of=/tmp/craft_www/big.bin bs=1M count=10
   ./build/bin/reactor_http_server --port 8080 --root /tmp/craft_www
   ```
3. 在另一个终端中，用 `strace` 挂载服务端进程（进程名 `reactor_http_server` 超过 Linux `/proc/<pid>/comm` 的 15 字节截断上限，因此
   `pgrep` 需加 `-n -f`），并用 Python 客户端发出请求后 **未读完响应便立即以 `SO_LINGER` 强行发 RST 断开**：
   ```bash
   # 终端 A：观测信号投递
   strace -p $(pgrep -n -f reactor_http_server) -e trace=sendfile,sendto,rt_sigaction

   # 终端 B：触发对端 RST
   python3 -c '
   import socket, struct
   s = socket.create_connection(("127.0.0.1", 8080))
   s.setsockopt(socket.SOL_SOCKET, socket.SO_LINGER, struct.pack("ii", 1, 0))
   s.sendall(b"GET /big.bin HTTP/1.1\r\nHost: localhost\r\n\r\n")
   s.recv(64)
   s.close()
   '
   ```
4. **观测现象**：
    - `strace` 中出现 `sendfile(...) = -1 EPIPE (Broken pipe)` 紧接着 `--- SIGPIPE {si_signo=SIGPIPE, ...} ---`，随后
      `+++ killed by SIGPIPE +++`！
    - 服务端终端的 `echo $?` 输出 **`141`**。

### 工程修复验证

恢复 `main.c` 中的防御代码（以及 `http_server.c` 中 `send` 的 `MSG_NOSIGNAL` 标志）：

```c
struct sigaction sa = {};
sa.sa_handler = SIG_IGN;
sigemptyset(&sa.sa_mask);
sigaction(SIGPIPE, &sa, nullptr);
```

> **关键点**：`send()` 虽可通过 `MSG_NOSIGNAL` 屏蔽单次调用的 `SIGPIPE`，但 **`sendfile()` 没有 `flags` 参数**
> ！因此必须在进程初始化阶段通过 `sigaction(SIGPIPE, SIG_IGN)` 全局忽略 `SIGPIPE`，随后在 `send()` / `sendfile()` 返回
> `-1`
> 且 `errno == EPIPE` 时优雅调用 `close_conn(conn)` 回收连接。

---

## 实验 2：`EPOLLET` 边缘触发未读空至 `EAGAIN` 导致的连接永久卡死

### 故障原理

在 `EPOLLET`（Edge-Triggered）模式下，内核 **仅在 Socket 接收缓冲区从无数据变为有数据（或有新报文到达导致状态跃迁）时**，将
`epitem` 插入 `eventpoll->rdllist` 通知一次 `epoll_wait`。
如果用户态一次只 `recv()` 了一小部分字节（未循环读到 `EAGAIN` / `EWOULDBLOCK`）就返回事件循环，那么 **残留在内核 `sk_buff`
接收队列里的字节将永远不会再次触发 `EPOLLIN`**——请求既不报错也不响应，直到超时被踢出！

### 复现步骤

1. 在 `src/http_server.c` 的 `on_conn_event()` 中，临时把 `for (;;)` 读循环破坏为仅读取一次小块（64 字节）：
   ```c
   // 故意制造的 BUG：ET 模式下未循环读空缓冲区
   uint8_t tmp[64];
   auto n = recv(conn->fd, tmp, sizeof(tmp), 0);
   if (n > 0) {
       (void)buf_append(&conn->read_buf, tmp, (size_t)n);
   }
   ```
2. 重新编译并启动服务器（建议设置 `--timeout 10` 方便观测）：
   ```bash
   ./build/bin/reactor_http_server --port 8080 --timeout 10
   ```
3. 发送一个头部超过 64 字节的普通 HTTP 请求：
   ```bash
   curl -v -H "X-Padding: aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa" \
        http://127.0.0.1:8080/health
   ```
4. **观测现象**：
    - 使用 `strace -p $(pgrep -n -f reactor_http_server) -e epoll_wait,recvfrom` 可以看到：`recvfrom` 只读了 `64` 字节后返回，
      `http_parse_request` 返回 `HTTP_PARSE_INCOMPLETE`；
    - 此后 `epoll_wait` **彻底陷入沉睡**，内核接收队列里明明还有剩余几十字节（可用
      `ss -nt '( dport = :8080 or sport = :8080 )'` 查看 `Recv-Q > 0`），但客户端一直卡死整整 10 秒直到 `timerfd` 超时关闭连接！
    - 同理，如果 `accept4()` 在 `EPOLLET` 模式下不循环抽干至 `EAGAIN`，当同一毫秒有 2 个客户端并发完成三次握手时，第 2
      个连接会永久积压在 Accept Queue 中无人问津。

### 生产级修复验证

恢复 `on_conn_event()` 和 `on_listen_event()` 中的 **`for (;;)` 循环直至 `errno == EAGAIN || errno == EWOULDBLOCK`**（并处理
`errno == EINTR`），再次执行上述 `curl` 命令，响应瞬间毫秒级返回，`Recv-Q` 立刻归零。

---

## 实验 3：使用 `ss` 观测 `CLOSE_WAIT` 连接泄漏与 `TIME_WAIT` 状态分布

### 场景 A：观测 `TIME_WAIT`（主动关闭方的正常保护态）

当服务器（或客户端）主动关闭大量短连接时，主动发出第一个 `FIN` 的一端会进入 `TIME_WAIT`（持续 `2MSL = 60s`）。

1. 启动正常的 `reactor_http_server`：
   ```bash
   ./build/bin/reactor_http_server --port 8080
   ```
2. 连续发起 200 次明确要求服务端关闭连接的 HTTP/1.1 短连接（`Connection: close`）：
   ```bash
   for i in $(seq 1 200); do
       curl -s -H "Connection: close" http://127.0.0.1:8080/health > /dev/null
   done
   ```
3. 立即在终端用 `ss` 观测内核 TCP 状态表：
   ```bash
   ss -tan state time-wait '( sport = :8080 or dport = :8080 )' | head -n 20
   # 加 -H 去掉表头，避免统计行数多出 1
   ss -Htan state time-wait '( sport = :8080 )' | wc -l
   ```
   **分析**：因为是服务端发送响应后根据 `Connection: close` 主动 `close(fd)` 发出 `FIN`，大量 `sport = :8080` 套接字处于
   `TIME_WAIT`。开启 HTTP Keep-Alive 复用长连接即可将 `TIME_WAIT` 数量降至接近 0！

### 场景 B：制造并定位 `CLOSE_WAIT` 泄漏（被动关闭方忘记 `close(fd)`）

当对端关闭连接发来 `FIN`（内核触发 `recv() == 0` 且回复 `ACK`）后，如果服务端代码 **漏掉了 `close(fd)`**，该连接就会永远停留在
`CLOSE_WAIT` 状态，持续占用文件描述符，最终触发 `EMFILE (Too many open files)` 导致服务彻底不可用！

1. 在 `on_conn_event()` 中临时注释掉 `peer_eof` 分支里的 `close_conn(conn);`（仅作演练，完毕后务必还原）。
2. 重新编译启动服务（提示：默认 `--timeout` 为 **30 秒**，请在第 3 步立刻观测，或显式传 `--timeout 120`
   延长观察窗口，避免空闲定时器提前回收连接！），客户端发完 50 次短连接后主动关闭：
   ```bash
   for i in $(seq 1 50); do
       python3 -c '
   import socket
   s = socket.create_connection(("127.0.0.1", 8080))
   s.sendall(b"GET /health HTTP/1.1\r\nHost: x\r\n\r\n")
   s.recv(256)
   s.close()
   '
   done
   ```
3. 执行线上标准排障三板斧：
   ```bash
   # 1) 统计处于 CLOSE_WAIT 状态的连接与归属进程
   ss -tanp state close-wait '( sport = :8080 )'

   # 2) 对比进程实际持有的 fd 数量增长
   PID=$(pgrep -n -f reactor_http_server)
   ls /proc/$PID/fd | wc -l

   # 3) 查看 /stats 接口中 active_connections 是否居高不下
   curl -s http://127.0.0.1:8080/stats
   ```
   **现象**：即使客户端全部退出，服务端仍残留 50 个 `CLOSE_WAIT` 连接，且 `/proc/$PID/fd` 数量暴涨 50 个（直到超时清理或永远泄漏）。
4. 恢复 `close_conn(conn)` 代码并重新验证，`CLOSE_WAIT` 数量归零，`/proc/$PID/fd` 稳定在常数（`stdin/stdout/stderr` +
   `epoll_fd` + `timer_fd` + `listen_fd` 共 6 个基础 fd）。

---

## 课后思考与自测

1. **半连接队列与全连接队列**：当服务端来不及调用 `accept4()` 导致全连接队列（Accept Queue）溢满时，Linux 内核（默认
   `tcp_abort_on_overflow = 0`）会对客户端第三次握手的 `ACK` 采取什么动作？如何在不抓包的情况下通过 `ss -lnt` 和
   `nstat -az TcpExtListenOverflows` 确认队列溢出？

   <details><summary>参考提示 / 答案</summary>

   内核会**直接丢弃客户端发来的第三次 `ACK`**，连接停留在半连接队列，随后服务端按指数退避重传 `SYN+ACK`（导致客户端建连延迟跳至
   1s/3s/7s）。通过 `ss -lnt '( sport = :8080 )'` 可对比 `Recv-Q`（当前全连接队列积压数）是否逼近或达到 `Send-Q`（
   `min(backlog, somaxconn)`）；通过 `nstat -az TcpExtListenOverflows` 若观测到计数持续增长，即可确定发生了全连接队列溢出。

   </details>

2. **边缘触发的本质**：为什么在 `EPOLLET` 模式下注册 `listen_fd` 和客户端连接 `conn->fd`（`cfd`）时，**必须**搭配
   `SOCK_NONBLOCK`？如果忘了设置非阻塞，在 `for (;;)` 循环调用 `recv()` 或 `accept4()` 会发生什么灾难性后果？

   <details><summary>参考提示 / 答案</summary>

   `EPOLLET` 要求每次就绪事件都必须循环读/接到内核缓冲区彻底排空（返回 `EAGAIN`/`EWOULDBLOCK`）为止。如果忘记设置
   `SOCK_NONBLOCK`，当最后一次循环正好把缓冲区读空后，**再下一次 `recv()` 或 `accept4()` 就会直接阻塞当前唯一的 Reactor
   事件循环线程**，导致整个服务器所有其他连接全部假死，直到那个恰巧沉默的客户端发来新字节或断开为止！

   </details>

3. **`EPOLLOUT` 动态开关**：为什么在 `http_server.c` 中新建连接时只监听 `EPOLLIN | EPOLLET | EPOLLRDHUP`，而只在 `send()`/
   `sendfile()` 触发 `EAGAIN` 时才通过 `el_mod_fd` 挂载 `EPOLLOUT`，写空后又立即摘除？

   <details><summary>参考提示 / 答案</summary>

   绝大多数时间内 TCP 内核发送缓冲区都是空闲可写的。若新建连接就挂载 `EPOLLOUT`（尤其在 LT
   或频繁状态变更下），会产生大量毫无意义的“可写就绪”唤醒；同时对于中小响应，先乐观直写 `send()` 一次即可发完，连一次
   `epoll_ctl(EPOLL_CTL_MOD)` 系统调用都能省掉。仅当遇到 `EAGAIN`（背压）时才临时注册 `EPOLLOUT`
   等待窗口腾出，写空后立刻摘除，既实现精准背压又避免额外系统调用与空转。

   </details>

4. **零拷贝与 HTTP 流水线（Pipelining）**：在 `process_requests()` 中，为什么循环条件特意加入了 `conn->file_fd < 0`？
   如果去掉该条件，当同一个 TCP 连接上连续发来两个请求（第一个请求大静态文件，第二个请求 `/health`）时，客户端收到的响应字节流会出现什么错乱？

   <details><summary>参考提示 / 答案</summary>

   大静态文件响应体还在通过 `sendfile()` 异步分块续传中（`conn->file_fd >= 0`）；若不等它发完就继续解析并调用
   `process_requests()` 处理第二个 `/health` 请求，就会把第二个请求的响应头/响应体提前追加进 `conn->write_buf`。由于
   `flush_write()` 必须先排空 `write_buf` 再调用 `sendfile()`，结果会把 `/health` 响应
   **硬生生插到第一个大文件的二进制字节流中间**，造成彻底的 HTTP 响应帧错乱与数据损坏！

   </details>

5. **世代号（Generation）防 ABA 复用**：在 `event_loop.c` 中，为什么我们在 `ev.data.u64` 中同时编码了 `fd` 和 `gen`
   （世代号），而不是直接把 `http_conn_t *` 指针放进 `ev.data.ptr`？设想同一批 `epoll_wait` 返回中 `events[0]` 是 `timerfd`
   （关闭了超时连接 `fd=8`），而 `events[1]` 正好是 `fd=8` 的事件，直接存指针会发生什么？

   <details><summary>参考提示 / 答案</summary>

   直接存 `ev.data.ptr` 时，`events[0]` 的 `timerfd` 回调会执行 `close(8)` 并 `free(conn8)`；紧接着同批派发 `events[1]`
   时，拿到的仍然是悬垂野指针 `conn8`，直接触发 **Use-After-Free 段错误或静默内存破坏**（甚至即使 `fd=8`
   立刻被新连接复用并重新分配了相同地址，旧事件也会串话到新连接上）。编码 `(gen << 32) | fd` 后，每次关闭 `el_del_fd()` 都递增
   `slots[fd].gen++`，派发 `events[1]` 时世代号失配即可安全跳过，彻底根除悬挂指针与 ABA 串话。

   </details>

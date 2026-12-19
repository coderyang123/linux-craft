# 阶段七（第二十八周）：`lab07_reactor_http` 架构演练、压力测试与内核调优实战

> **模块目标**：完整串联 `lab07_reactor_http` 各核心模块代码与运行时数据流，掌握从构建、单元测试/端到端测试、功能验证（`curl`
> ）、高并发基准压测（`wrk`），到使用 `ss` / `/proc` / `sysctl` 进行 Linux 网络调优的全流程工程实战。

---

## 1. `lab07_reactor_http` 架构与模块交互全景

```text
                             main.c (CLI + SIGINT/SIGTERM)
                                          │
                                          ▼
                            http_server.c (Reactor 调度核心)
                 ┌────────────────────────┼────────────────────────┐
                 │                        │                        │
                 ▼                        ▼                        ▼
          event_loop.c              http_parser.c              buffer.c
   ┌────────────────────────┐ ┌───────────────────────┐ ┌────────────────────┐
   │ epoll_create1 / wait   │ │ 增量状态机 FSM        │ │ craft_buf_t        │
   │ fd+gen 世代号防 UAF    │ │ 拆包 / 流水线 / POST  │ │ O(1) 重置 + 自动紧缩│
   │ timerfd 1s 周期驱动    │ │ %XX 解码防 .. 穿越    │ │ 16MiB 内存护栏     │
   └────────────────────────┘ └───────────────────────┘ └────────────────────┘
                 │                        │                        │
                 └────────────────────────┴────────────────────────┘
                                          │
                                          ▼
                ┌────────────────────────────────────────────────────┐
                │                 内置路由与静态文件引擎               │
                │  GET|HEAD /health    -> {"status":"ok"}            │
                │  GET|HEAD /stats     -> 实时连接/请求/字节/超时 JSON │
                │  GET|HEAD|POST /echo -> 回显 query 或请求体         │
                │  GET|HEAD /*         -> realpath 校验 + sendfile    │
                └────────────────────────────────────────────────────┘
```

### 核心数据流走查（以 `GET /index.html` 为例）

1. **建连**：`on_listen_event()` 在 `EPOLLET` 下循环 `accept4(..., SOCK_NONBLOCK | SOCK_CLOEXEC)` 直到 `EAGAIN`，设置
   `TCP_NODELAY`，分配 `http_conn_t` 并注册 `EPOLLIN | EPOLLET | EPOLLRDHUP`。
2. **收包**：`on_conn_event()` 循环 `recv()` 至 `EAGAIN`，把字节追加到 `conn->read_buf`，调用 `conn_touch()` 刷新 LRU 位置。
3. **解析与路由**：`process_requests()` 驱动 `http_parse_request()` 消耗完整请求。匹配静态文件后经 `http_path_is_safe()` 与
   `realpath()` 双重校验，打开只读 `file_fd`，把 HTTP 响应头写入 `conn->write_buf`，记录 `file_offset = 0` 与
   `file_remaining = st.st_size`。
4. **发送与背压**：`flush_write()` 先排空 `write_buf`（`send(..., MSG_NOSIGNAL)`），随后分块调用 `sendfile()` 零拷贝传输文件内容；若遇
   `EAGAIN` 则临时挂载 `EPOLLOUT`，待内核发送窗口腾空后无缝续传，发完立即关闭 `file_fd` 并摘除 `EPOLLOUT`。
5. **优雅回收**：长连接空闲超过 `--timeout` 秒后由 `timerfd` 驱动 `on_idle_timer()` 精准关闭；收到 `Ctrl+C` (`SIGINT`) 或
   `SIGTERM` 时，`epoll_wait` 立即被 `EINTR` 打断，主循环退出并释放全部连接与内存。

---

## 2. 编译、单元测试与运行指南

### 2.1 编译与运行 CTest 单元测试

顶层 `CMakeLists.txt` 已默认启用 `labs/lab07_reactor_http`（产物输出至 `build/bin/reactor_http_server`、
`build/bin/test_http_parser` 与 `build/bin/test_http_server`）：

```bash
# 仓库根目录统一构建（若单独构建也可使用 cmake -S labs/lab07_reactor_http -B build-lab07）
cmake -B build -G Ninja -DCMAKE_BUILD_TYPE=Debug
cmake --build build --target reactor_http_server test_http_parser test_http_server -j

# 执行全部解析器单元测试与服务端端到端测试
ctest --test-dir build -R "lab07_http_(parser|server)_test" --output-on-failure -V
```

`test_http_server`（`lab07_http_server_test`）新增覆盖了 6 组真实 TCP 端到端场景：`endpoints_health_stats_echo`、
`static_security_and_status_codes`（405/501/Host/`%20`）、`http10_version_and_keepalive`、`pipelined_sendfile_with_shut_wr`（
`SHUT_WR` 后保留流水线请求）、`mid_transfer_truncation_closes_conn`（`sendfile() == 0` 立即关闭连接）与
`idle_timeout_eviction`；事件循环内部采用 `_Atomic bool stop_requested` 标志协同停机，`main.c` 支持 `-b/--bind <ipv4>`
并由调用方忽略 `SIGPIPE`。

预期测试输出：

```text
[TEST] test_buf_growth_and_compaction
[TEST] test_parse_get_with_query_and_headers
[TEST] test_parse_byte_by_byte_fragmented
[TEST] test_parse_keepalive_pipelining
[TEST] test_parse_post_chunked_boundaries
[TEST] test_parse_malformed_requests
[TEST] test_path_traversal_rejection

ALL TESTS PASSED!
```

### 2.2 准备静态站点目录并启动服务器

```bash
mkdir -p /tmp/craft_www
cat <<'EOF' > /tmp/craft_www/index.html
<!doctype html>
<html><head><title>Craft Reactor</title></head>
<body><h1>Hello from Modern C23 epoll Reactor!</h1></body></html>
EOF

# 生成一个 4 MiB 二进制文件用于验证 sendfile 零拷贝与 EPOLLOUT 背压
dd if=/dev/urandom of=/tmp/craft_www/blob.bin bs=1M count=4 status=none

# 启动服务器（支持 -b/--bind <ipv4>，监听 127.0.0.1:8080，静态根 /tmp/craft_www，空闲超时 30 秒）
./build/bin/reactor_http_server --bind 127.0.0.1 --port 8080 --root /tmp/craft_www --timeout 30
```

---

## 3. 功能验证与 `curl` 实操清单

在另一个终端逐项验证协议合规性与安全性：

```bash
# 1. 健康检查 JSON
curl -i http://127.0.0.1:8080/health

# 2. GET query 回显 与 POST body 回显
curl -i "http://127.0.0.1:8080/echo?stage=07&std=c23"
curl -i -X POST -H "Content-Type: text/plain" --data "hello zero-copy reactor" \
     http://127.0.0.1:8080/echo

# 3. 同一 TCP 连接上连续 Keep-Alive 复用（-v 可观测 "Re-using existing connection"）
curl -v http://127.0.0.1:8080/health http://127.0.0.1:8080/stats

# 4. 静态文件零拷贝下载与 SHA256 完整性校验
curl -s http://127.0.0.1:8080/blob.bin | sha256sum
sha256sum /tmp/craft_www/blob.bin

# 5. HEAD 请求验证（只返 Content-Length，不传 Body）
curl -I http://127.0.0.1:8080/blob.bin

# 6. 路径穿越攻击拦截（--path-as-is 防止 curl 自行折叠 ..）
curl -i --path-as-is http://127.0.0.1:8080/../../etc/passwd
curl -i --path-as-is http://127.0.0.1:8080/%2e%2e/etc/passwd
# 预期返回: HTTP/1.1 400 Bad Request
```

---

## 4. 高并发基准压测（`wrk`）与实时内核观测（`ss`）

### 4.1 使用 `wrk` 进行并发压测

若尚未安装 `wrk`，可在 Ubuntu 24.04 下通过 `sudo apt install -y wrk` 安装：

```bash
# 场景 1：4 线程、200 并发长连接，持续 15 秒压测 /health
wrk -t4 -c200 -d15s --latency http://127.0.0.1:8080/health

# 场景 2：4 线程、500 并发长连接压测静态文件（触发 sendfile 零拷贝）
wrk -t4 -c500 -d15s --latency http://127.0.0.1:8080/index.html

# 场景 3：短连接风暴测试（关闭 Keep-Alive，压测 accept4 与 TCP 握手吞吐）
wrk -t4 -c100 -d10s -H "Connection: close" http://127.0.0.1:8080/health
```

**核心指标解读**：

- `Requests/sec`：单核单线程 Reactor 在本机回环下 `/health` 通常可达 **数万至十余万 RPS**。
- `Latency Distribution (50% / 90% / 99%)`：关注 P99 延迟是否平稳在毫秒级（无 40ms Nagle 毛刺）。
- `Socket errors (connect/read/write/timeout)`：健康压测应全部为 `0`；若出现 `connect` 错误或 `timeout`，立刻排查下方 `ss`
  队列与 `ulimit -n`！

### 4.2 压测期间实时内核观测命令集

```bash
# 1. 查看监听套接字的全连接队列积压 (Recv-Q) 与上限 (Send-Q)
ss -lnt '( sport = :8080 )'

# 2. 统计本机全部 TCP 状态分布（ESTABLISHED / TIME-WAIT / CLOSE-WAIT）
ss -s

# 3. 查看 8080 端口当前所有活跃连接及归属进程、收发队列字节数
ss -antp '( sport = :8080 )' | head -n 30

# 4. 实时查看服务内部指标与进程 fd 数量（注意进程名超过 15 字符，pgrep 需加 -f 匹配完整命令行）
curl -s http://127.0.0.1:8080/stats
ls /proc/$(pgrep -n -f reactor_http_server)/fd | wc -l

# 5. 统计系统调用分布（验证高吞吐下 epoll_ctl 与 epoll_wait 比例极低）
strace -c -p $(pgrep -n -f reactor_http_server)
```

---

## 5. 生产环境 Linux 内核与进程参数调优清单

当并发连接数冲击 **C10K ~ C100K** 时，默认桌面系统配置会成为第一道瓶颈。上线高并发网络服务前应检查并调优以下参数：

| 调优层级             | 参数 / 命令                                | 推荐基准值             | 解决的瓶颈问题                                                        |
|:---------------------|:-------------------------------------------|:-----------------------|:----------------------------------------------------------------------|
| **进程 fd 上限**     | `ulimit -n`（`/etc/security/limits.conf`） | `65535` ~ `1048576`    | 默认 `1024` 导致第 1020 个连接立即报错 `EMFILE (Too many open files)` |
| **全连接队列上限**   | `net.core.somaxconn`                       | `4096` ~ `65535`       | 突发建连高峰期防止 Accept Queue 溢出丢弃 ACK                          |
| **半连接队列上限**   | `net.ipv4.tcp_max_syn_backlog`             | `8192` ~ `65535`       | 容纳高并发握手请求与抵御轻量 SYN 突发                                 |
| **网卡软中断队列**   | `net.core.netdev_max_backlog`              | `16384`                | 网卡收包速率高于内核处理速率时防止 NIC 层直接丢帧                     |
| **临时端口区间**     | `net.ipv4.ip_local_port_range`             | `10240 65535`          | 压测机 / 反向代理客户端发海量连接时避免端口耗尽                       |
| **TIME_WAIT 复用**   | `net.ipv4.tcp_tw_reuse`                    | `1`（仅客户端/代理侧） | 在 `tcp_timestamps=1` 下安全复用超过 1 秒的 `TIME_WAIT` 出站端口      |
| **系统级总 fd 上限** | `fs.file-max`                              | `2097152`              | 避免整机全局文件表耗尽（`ENFILE`）                                    |

### 多核横向扩展小实验（`SO_REUSEPORT` 无锁多进程）

得益于 `http_server.c` 已默认开启 `SO_REUSEPORT`，你可以在 **不同终端同时启动 4 个监听同一 `8080` 端口的
`reactor_http_server` 进程**：

```bash
./build/bin/reactor_http_server --port 8080 --root /tmp/craft_www &
./build/bin/reactor_http_server --port 8080 --root /tmp/craft_www &
./build/bin/reactor_http_server --port 8080 --root /tmp/craft_www &
./build/bin/reactor_http_server --port 8080 --root /tmp/craft_www &
```

再用 `wrk -t8 -c1000 -d15s http://127.0.0.1:8080/health` 压测，并运行 `ss -lntp '( sport = :8080 )'`——你会直观看到 Linux
内核将 4 个独立进程挂载在同一个 `8080` 端口上，自动按四元组哈希将连接均匀分发至 4 个 CPU 核心，总吞吐近似线性扩展！

---

## 6. 下一步：故障排错实战

完成正常构建与压测后，请务必前往 [labs/lab07_reactor_http/debug_exercise.md](../../labs/lab07_reactor_http/debug_exercise.md)，
亲手复现并排障 `SIGPIPE` 闪退、`EPOLLET` 卡死与 `CLOSE_WAIT` 泄漏三大经典线上事故！

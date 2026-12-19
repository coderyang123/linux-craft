# 阶段七：高性能 Linux 网络编程、epoll 与 Reactor HTTP/1.1 服务器（第 25~28 周）

> **阶段目标**：彻底打通从网卡硬件中断、Linux 内核 TCP/IP 协议栈（`sk_buff`、半/全连接队列、状态机）、`epoll`
> 红黑树与就绪链表内核源码机制，到 **Edge-Triggered Reactor 模式**与**零拷贝 HTTP/1.1 服务器**
> 的全链路工程能力（注：本阶段实验为完整参考实现导读 + 故障演练 + 扩展挑战，并非空框架 TDD 起步工程）。

---

## 1. 学习路线与文档导航

|     周次     | 核心主题                                             | 理论深度文档                                                               | 核心能力产出                                                                                                        |
|:------------:|:-----------------------------------------------------|:---------------------------------------------------------------------------|:--------------------------------------------------------------------------------------------------------------------|
| **第 25 周** | Socket API、TCP 状态机与内核队列                     | [week25_socket_and_tcp_internals.md](week25_socket_and_tcp_internals.md)   | 掌握 SYN/Accept 双队列、`TIME_WAIT`/`CLOSE_WAIT` 诊断、`SO_REUSEPORT`/`TCP_NODELAY`、TCP 字节流拆包分帧与网络字节序 |
| **第 26 周** | I/O 多路复用、`epoll` 内核与统一事件源               | [week26_io_multiplexing_and_epoll.md](week26_io_multiplexing_and_epoll.md) | 透彻理解 `eventpoll` 红黑树 + 就绪链表、`EPOLLET` 强制非阻塞循环排空法则、`timerfd`/`eventfd` 统一事件循环          |
| **第 27 周** | Reactor 架构、动态 `EPOLLOUT`、零拷贝与 HTTP/1.1 FSM | [week27_reactor_and_http11.md](week27_reactor_and_http11.md)               | 对比 Nginx/Netty/Redis 线程模型，掌握自动紧缩缓冲、`EPOLLOUT` 背压切换、`sendfile()` 零拷贝与流式 HTTP/1.1 状态机   |
| **第 28 周** | `lab07_reactor_http` 工程实战、压测与内核调优        | [week28_lab07_reactor_http_guide.md](week28_lab07_reactor_http_guide.md)   | 完成高并发 Reactor HTTP/1.1 服务器构建、单元测试、`wrk`/`curl` 压测、`ss` 观测与 `somaxconn`/`ulimit` 生产调优      |

---

## 2. 阶段核心实验项目：[`labs/lab07_reactor_http`](../../labs/lab07_reactor_http/)

本阶段交付一座完全基于 **纯 Modern C (C23)** 编写的模块化 `epoll` ET Reactor HTTP/1.1 服务器（排错实战见 [
`debug_exercise.md`](../../labs/lab07_reactor_http/debug_exercise.md)）：

```text
labs/lab07_reactor_http/
├── CMakeLists.txt                # 静态库 craft_reactor_http + 服务端 + 单元测试/端到端测试
├── include/
│   ├── buffer.h                  # 自动紧缩动态字节缓冲区 (craft_buf_t)
│   ├── event_loop.h              # epoll + timerfd 统一事件循环 (含世代号防 ABA 与 _Atomic bool stop_requested)
│   ├── http_parser.h             # 流式增量 HTTP/1.1 有限状态机解析器（RFC 9112 Host/Connection/405/501 等）
│   └── http_server.h             # Reactor HTTP/1.1 服务器接口与统计快照
├── src/
│   ├── buffer.c                  # 零拷贝紧凑复用与指数扩容实现
│   ├── event_loop.c              # epoll_wait 事件派发与 timerfd 周期驱动
│   ├── http_parser.c             # 抗 TCP 拆包/流水线解析、Host/片段/GET体校验与路径穿越防御
│   ├── http_server.c             # SO_REUSEPORT + EPOLLET + accept_paused + 256KiB 读预算 + 动态 EPOLLOUT + sendfile
│   └── main.c                    # CLI 参数解析 (-b/--bind) 与 SIGINT/SIGTERM/SIGPIPE 处理（由调用方忽略 SIGPIPE）
├── tests/
│   ├── test_http_parser.c        # 逐字节拆包、Keep-Alive 流水线、畸形报文与路径穿越测试 (lab07_http_parser_test)
│   └── test_http_server.c        # 端到端 HTTP/1.0/1.1、sendfile+SHUT_WR、截断关闭与超时清理 (lab07_http_server_test)
└── debug_exercise.md             # SIGPIPE 闪退 / EPOLLET 卡死 / CLOSE_WAIT 泄漏排错实验
```

---

## 3. 快速构建与验证指南

顶层 `CMakeLists.txt` 已默认启用 `labs/lab07_reactor_http`（产物输出至 `build/bin/reactor_http_server` 与
`build/bin/test_http_parser`），推荐直接在仓库根目录统一构建：

```bash
# 1. 仓库根目录配置与编译（严格 ISO C23 + -Wall -Wextra -pedantic）
cmake -B build -G Ninja -DCMAKE_BUILD_TYPE=Debug
cmake --build build --target reactor_http_server test_http_parser -j

# 2. 运行 HTTP 解析器单元测试与服务端端到端集成测试
ctest --test-dir build -R "lab07_http_(parser|server)_test" --output-on-failure -V

# 3. 启动 Reactor HTTP/1.1 服务器（支持 -b/--bind <ipv4>，默认 0.0.0.0）
./build/bin/reactor_http_server --bind 127.0.0.1 --port 8080 --root ./docs/stage07_network --timeout 30

# 4. 接口冒烟测试
curl -i http://127.0.0.1:8080/health
curl -i "http://127.0.0.1:8080/echo?msg=hello_epoll"
curl -i -X POST -d "modern c23 reactor" http://127.0.0.1:8080/echo
curl -i http://127.0.0.1:8080/stats
```

> 若仅需独立构建 `lab07_reactor_http`，也可在仓库根目录执行
> `cmake -S labs/lab07_reactor_http -B build-lab07 && cmake --build build-lab07 -j`（此时可执行文件位于
> `./build-lab07/reactor_http_server`）。

---

## 4. 前置知识衔接与后续演进

- **承上（阶段三~六）**：综合运用文件描述符表、`O_NONBLOCK`/`SOCK_CLOEXEC`、信号安全处理（`sigaction`、由调用方忽略 `SIGPIPE`
  ）、单调时钟（`CLOCK_MONOTONIC`）与动态内存管理。
- **启下（阶段八~九）**：本阶段的单线程 `epoll` ET Reactor + `timerfd` + 动态缓冲区设计范式将直接延续到阶段九项目 **
  `craft-kv`（单节点单线程 RESP2 内存 KV 数据库，含 WAL 持久化与简化主从异步复制）**的网络通信层，将 HTTP/1.1 解析器替换为流式
  **RESP2** 协议解析器（`kv_resp.c`）即可承载高并发吞吐。

---

**上一阶段**：[阶段六：Linux 进程间通信（IPC）深度剖析与零拷贝共享内存实战](../stage06_ipc/README.md) ·
**下一阶段**：[阶段八：高级 Linux 调试、守护进程化与性能调优](../stage08_debug_perf/README.md)

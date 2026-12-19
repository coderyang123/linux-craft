# 阶段九（第 32 周）：RESP2 协议、主从异步复制、基准压测与生产清单

> **模块目标**：掌握 RESP2 子集流式协议解析与零拷贝切片处理技术，深入理解简化主从异步复制（全量快照同步 +
> 增量流传播 + 只读写保护）在单线程 `epoll` Reactor 内的状态机实现，并完成基于 `craft-kv-cli --bench` 与
> `perf` 火焰图的性能观测与工程检查清单。

---

## 1. RESP2 线协议（REdis Serialization Protocol v2）深度解析

`craft-kv` 实现 **RESP2 核心子集**并支持调试友好的 **Inline 文本命令**（可配合自带 `craft-kv-cli`，也可在已实现命令范围内配合
`redis-cli` / `redis-benchmark` 使用）。

> **兼容范围说明**：`craft-kv` **未实现** `COMMAND`、`CLIENT`、`HELLO`、`AUTH`、`SELECT`、`CONFIG` 等 Redis
> 生态管理命令（若客户端启动握手自动发送 `HELLO` 或 `COMMAND DOCS` 会收到错误响应），也不支持集群分片、Raft 共识或 `PSYNC`。

### 1.1 RESP2 五种核心帧类型

所有 RESP2 帧均以 1 字节类型前缀开头，以 `\r\n`（CRLF）作为行定界符：

| 首字节  | 类型名称                        | 线缆格式示例                                    | 典型语义                                            |
|:-------:|:--------------------------------|:------------------------------------------------|:----------------------------------------------------|
| **`+`** | Simple String（简单字符串）     | `+OK\r\n` / `+PONG\r\n`                         | 非二进制安全的状态响应                              |
| **`-`** | Error（错误响应）               | `-ERR syntax error\r\n`<br>`-READONLY ...\r\n`  | 服务端异常与权限拒绝                                |
| **`:`** | Integer（64 位有符号整数）      | `:42\r\n` / `:-2\r\n`                           | `DEL`、`EXISTS`、`TTL`、`DBSIZE` 返回值             |
| **`$`** | Bulk String（二进制安全字符串） | `$5\r\nhello\r\n`<br>`$-1\r\n`（Null Bulk）     | `GET` 返回值、命令参数载荷（可内嵌 `\0` 和 `\r\n`） |
| **`*`** | Array（数组 / 多块命令）        | `*3\r\n$3\r\nSET\r\n$3\r\nfoo\r\n$3\r\nbar\r\n` | 客户端发送的完整命令、`KEYS` 返回列表               |

### 1.2 TCP 粘包、半包与流式零拷贝解析

TCP 是面向字节流的传输协议（无消息边界）。一次 `read()` 系统调用可能只读到半条命令（**半包 / Partial Frame**），也可能一次读到连续
50 条流水线命令（**粘包 / Pipelining**）。

```
内核 TCP 接收缓冲区 -> conn->in_buf:
+-------------------------------------------------------------------+
| *3\r\n$3\r\nSET\r\n$1\r\na\r\n$1\r\n1\r\n*2\r\n$3\r\nGET\r\n$1\r\n |
+------------------------------------------+------------------------+
|<--------- 完整帧 #1 (立即执行) ---------->|<--- 半包 #2 (等待下次读) -->|
```

`craft-kv` 的 `kv_resp_parse_command()` 采用 **无副作用试探解析 + 零拷贝切片（`kv_slice_t`）** 设计：

1. **只读扫描，绝不中途破坏缓冲**：解析器仅推进局部偏移 `pos`；一旦发现剩余字节不足（找不到 `\r\n` 或
   `pos + blen + 2 > len`），
   立即返回 `KV_RESP_INCOMPLETE`，保留 `in_buf` 原样等待下次 `EPOLLIN` 事件补齐字节。
2. **零拷贝参数切片与 `O(N)` `read_pos` 读游标**：解析出的 `argv[i]` 直接以 `{ .data = data + pos, .len = blen }` 指向
   `in_buf` 当前读游标区间，**整条命令解析零 `malloc` 载荷拷贝**！`kv_buf_t` 维护独立 `read_pos` 游标，消费时仅推进游标，仅在超过阈值（
   `read_pos >= 4 KiB` 且 `>= cap / 2`）或尾部空间不足时一次性紧凑 `memmove`，实现流水线消费均摊 **$O(N)$**。
3. **Inline 兼容模式与转义校验**：若首字节不是 `*`，自动降级为行解析（如 `nc 127.0.0.1 6379` 输入 `PING\r\n` 或
   `SET k "hello world"\r\n`），同时兼容 `\r\n` 与裸 `\n`，并支持引号内转义序列及闭合引号后边界校验。
4. **防内存爆炸与 CRLF 注入防御**：限制单条命令最大参数个数 `KV_MAX_ARGS = 1'024`、单 Bulk 最大长度
   `KV_MAX_VAL_LEN = 16 MiB` 及单连接输入缓冲区上限 `32 MiB`（`KV_SRV_MAX_IN_BUF`）；`kv_resp_write_error()` 与未知命令错误回显均会清洗
   `\r`/`\n`/`\0` 替换为 `' '`，彻底阻断 RESP2 CRLF 帧注入；对端半关闭（`SHUT_WR` / `EPOLLHUP`）时先排空已缓冲的完整流水线命令再断开。

```c
// Modern C23 流式管道处理循环核心结构（kv_server.c）
while (kv_buf_len(&conn->in_buf) > 0U && !conn->closed && !conn->quit_after_flush) {
    auto status = kv_resp_parse_command(
        kv_buf_data(&conn->in_buf), kv_buf_len(&conn->in_buf), &cmd);
    if (status == KV_RESP_INCOMPLETE) {
        break; // 半包：保留缓冲，等待下次 EPOLLIN
    }
    if (status == KV_RESP_ERROR) {
        (void)kv_resp_write_error(&conn->out_buf, "ERR protocol error");
        conn->quit_after_flush = true;
        break;
    }
    if (cmd.argc > 0U) {
        handle_client_command(srv, conn, cmd.argv, cmd.argc);
    }
    kv_buf_consume(&conn->in_buf, cmd.consumed); // 基于 read_pos 的均摊 O(1) 消费
}
```

---

## 2. 主从异步复制（Master-Replica Replication）架构与状态机

为了突破单机读吞吐瓶颈并提供节点级高可用冗余，`craft-kv` 实现了经典的 **主从异步复制**
架构：主节点（Master）负责处理写请求并将状态异步同步至一个或多个从节点（Replica）；从节点开启只读写保护（`READONLY`），可分担大量
`GET` / `EXISTS` / `KEYS` 读流量。

### 2.1 复制交互全时序图

```
  Client                  Replica (Port 6380)                 Master (Port 6379)
    |                             |                                   |
    |-- REPLICAOF 127.0.0.1 6379->|                                   |
    |<----------- +OK ------------|                                   |
    |                             |-- 非阻塞 TCP connect() ---------->|
    |                             |   (纳入自身 epoll 事件循环)        |
    |                             |-- *1\r\n$4\r\nSYNC\r\n ---------->|
    |                             |                                   | 标记该连接 is_replica=true
    |                             |<---------- +FULLRESYNC\r\n -------|
    |                             |<-- [阶段 1: 全量快照流] -----------| 遍历 kv_dict 编码每个存活键:
    |                             |    *3\r\n$3\r\nSET\r\n$2\r\nk1... |   SET k v [PX rem_ms]
    |                             |    *5\r\n$3\r\nSET\r\n...PX...    |
    |                             | (静默应用至本地 dict + 本地 WAL)   |
    |                             |                                   |
    |-- SET user:1 alice -------->|                                   |
    |<-- -READONLY You can't... --| (客户端写被拒绝，防脑裂脏写)        |
    |                             |                                   |
    |-- SET user:1 alice -------------------------------------------->| 1. 追加 Master WAL (WAL-first)
    |<-------------------------------------------------------- +OK ---| 2. 写入 Master dict
    |                                                                 | 3. 广播全部 Replica
    |                             |<-- [阶段 2: 增量流持续传播] -------|
    |                             |    *3\r\n$3\r\nSET\r\n$6\r\nuser:1|
    |                             | (静默应用，不回发 +OK 给 Master)   |
    |-- GET user:1 -------------->|                                   |
    |<-- $5\r\nalice\r\n ---------| (最终一致性读取命中！)             |
```

### 2.2 关键工程实现细节

1. **同一 `epoll` 环路驱动双向角色**：
   从节点无需另开后台线程拉取主节点数据！`REPLICAOF` 建立的非阻塞上游连接（`KV_CONN_MASTER_UPSTREAM`）直接注册进从节点自己的
   `epoll_fd`：
    - 发起非阻塞 `connect()` 若返回 `EINPROGRESS`，监听 `EPOLLOUT`；待可写时通过
      `getsockopt(fd, SOL_SOCKET, SO_ERROR, ...)` 校验握手结果，成功后立即发送 `SYNC`。
    - 收到主节点推送流时（`handle_master_read()`），强制执行 **32 MiB 输入缓冲上限（`KV_SRV_MAX_IN_BUF`）**；遇到 `-ERR` 或任何非
      `+FULLRESYNC` 的非法握手响应会立即拒绝、关闭连接并触发重连退避；收到 `+FULLRESYNC` 时会**先重建清空从节点旧 `dict`
      并压缩 WAL**（防止主从差集残留下过期旧键！），随后将后续每条 RESP2 命令以 `from_master = true` 传入统一命令分发器执行。
2. **只读隔离、WAL-first 一致性与回环抑制**：
    - 客户端向从节点发送 `SET` / `DEL` / `EXPIRE` 时，检测到 `srv->role == KV_ROLE_REPLICA && !from_master`，立即返回
      `-READONLY You can't write against a read only replica.\r\n`。
    - 所有 `SET` / `DEL` / `EXPIRE` 均严格遵循 **WAL-first 一致性**：先持久化写入 WAL（失败则用 `pre_offset`
      回滚并返回错误），成功后才更新内存 `dict` 与广播副本；`from_master == true` 时**禁止向主节点回写 `+OK` 响应**。
3. **带 TTL 键与已过期键的精确复制**：
   `kv_server_encode_set_command()` 在编码全量快照或增量传播时，若键带有剩余过期时间 `rem_ms > 0`，编码为 5 参数
   `SET <key> <val> PX <rem_ms>`；若键**已经过期**（`expire_at_ms <= now`），则编码为 **`DEL <key>`**，绝不把它误编成永久 3
   参数 `SET`！
4. **慢从节点保护、指数退避重连与连接护栏**：
   主节点 `SYNC` 快照与增量广播均受 **64 MiB 输出缓冲硬上限（`KV_SRV_MAX_REPLICA_OUT_BUF`）**
   保护，慢从节点超出即主动断连防止拖垮主节点内存；从节点断线后通过非阻塞**指数退避重连**（`200 ms` 起步，上限 `5'000 ms`）；
   `EPOLLET` `accept4()` 遭遇 `EMFILE`/`ENFILE` 时暂停接连并自动恢复，同时限制最大客户端数 `KV_SRV_MAX_CLIENTS = 4'096`
   ；服务端与 CLI 均支持临时端口 `0` 与 IPv6 `[::1]:6379` 解析。
5. **动态晋升为主（Failover）**：
   当主节点故障时，运维只需对从节点执行 **`REPLICAOF NO ONE`**，从节点立即关闭上游连接、切换 `role = KV_ROLE_MASTER` 并解除
   `READONLY` 限制，毫秒级承接新写入！

### 2.3 复制架构对比：教学精简版 vs 工业级演进

| 特性           | `craft-kv` 当前实现              | Redis 生产级进阶演进                                                             |
|:---------------|:---------------------------------|:---------------------------------------------------------------------------------|
| **首次同步**   | 内存遍历流式编码 RESP2 全量发送  | `fork()` 后台生成紧凑二进制 RDB 文件发送（支持无盘复制 Diskless）                |
| **断线重连**   | 重新 `REPLICAOF` 触发全量重同步  | 环形复制积压缓冲区（Replication Backlog）+ `replid/offset` 实现 `PSYNC` 增量续传 |
| **故障转移**   | 人工/脚本执行 `REPLICAOF NO ONE` | Redis Sentinel 哨兵集群 Raft 选举自动主从切换                                    |
| **强一致选项** | 异步复制（优先低延迟）           | `WAIT <numreplicas> <timeout>` 半同步等待确认                                    |

---

## 3. 性能基准测试与 `perf` 火焰图调优实战

### 3.1 使用内置 `craft-kv-cli --bench` 压测

`craft-kv-cli` 内置轻量级压测模式（已修复参数校验 `parse_u64_positive`、缺失参数检查、$O(N)$ 增量响应扫描、`--bench` 错误计数跟踪与
`\xNN` 二进制转义输出），可直观对比 **单发 RTT 延迟受限模式（`--pipeline 1`）** 与 **流水线吞吐模式（`--pipeline 16`）**
的数量级差异：

```bash
# 1. 启动服务端（可先测试 --fsync everysec 与 --fsync no 的吞吐差）
./build/bin/craft-kv-server --port 6379 --wal /tmp/bench.wal --fsync everysec

# 2. 顺序单请求模式（主要测量 loopback RTT + syscall 延迟）
./build/bin/craft-kv-cli --port 6379 --bench 20000 --pipeline 1

# 3. 16 路 Pipeline 批量模式（大幅摊薄 read/write 系统调用与上下文切换）
./build/bin/craft-kv-cli --port 6379 --bench 100000 --pipeline 16
```

同样可以在已实现命令（`set`、`get`、`ping`）范围内使用 `redis-benchmark` 做基础对比压测：

```bash
redis-benchmark -h 127.0.0.1 -p 6379 -t set,get,ping -n 100000 -c 50 -P 16 -q
```

### 3.2 `perf` 热点定位与典型瓶颈剖析（衔接阶段八）

在服务端高负载压测期间采集 30 秒 CPU 调用栈采样（99 Hz）：

```bash
# 采集服务端进程调用栈（默认构建未开启 -fno-omit-frame-pointer 时，使用 --call-graph dwarf 还原完整栈；
# 若以 -DCMAKE_BUILD_TYPE=RelWithDebInfo -DCMAKE_C_FLAGS="-fno-omit-frame-pointer" 编译，亦可直接用 -g）
perf record -F 99 -g --call-graph dwarf -p $(pgrep -n craft-kv-server) -- sleep 30

# 生成文本热点报告或导入 FlameGraph 工具生成 SVG 火焰图
perf report --stdio --no-children
```

以下是 `craft-kv` 高并发场景下最典型的 5 类热点与对应调优手段：

| 常见火焰图热点                           | 根因剖析                                        | 工程优化方案                                                                                                     |
|:-----------------------------------------|:------------------------------------------------|:-----------------------------------------------------------------------------------------------------------------|
| **`tcp_write_xmit` / 小包延迟 40ms**     | Nagle 算法与 TCP Delayed ACK 交互死锁           | 已在 `accept4` 后立即设置 **`TCP_NODELAY = 1`** 彻底消除 40ms 延迟毛刺                                           |
| **`__GI___libc_malloc` / `free` 占比高** | 高频小 Key/Value 频繁触发堆分配器锁与碎片整理   | 接入阶段四 Slab 内存池或链接 `jemalloc` / `mimalloc`                                                             |
| **`kv_buf_consume` 内部 `memmove` 热点** | 旧版每执行一条命令就搬移整个剩余缓冲            | `craft-kv` 已改为维护独立 `read_pos` 读游标（超过 `4 KiB` 且 `>= cap / 2` 或尾部不足时才紧凑搬移）               |
| **`fdatasync` 阻塞主事件循环**           | `ALWAYS` 策略或大脏页在 `EVERYSEC` 下阻塞主线程 | 将 `fdatasync` 卸载至专用后台刷盘线程（条件变量唤醒），主线程保持零阻塞                                          |
| **`epoll_ctl` 调用频次过高**             | 每次发送都反复修改 `EPOLLOUT`                   | 写缓冲先**乐观直写 `write()`**，仅在内核发送缓冲满触发 `EAGAIN` 时才注册 `EPOLLOUT`（`craft-kv` 已内置该优化！） |

---

## 4. 生产上线与健壮性检查清单（Production Readiness Checklist）

将自研网络存储服务部署到真实 Linux 生产环境前，务必逐项核查以下系统级红线：

1. **信号安全与优雅停机（Graceful Shutdown）**：
    - 必须忽略 `SIGPIPE`（防止对已断开 Socket `write()` 导致服务端意外猝死）。
    - 捕获 `SIGINT` / `SIGTERM`，中断 `epoll_wait` 后执行 **`kv_wal_sync()`** 落盘最后一批脏数据，再有序关闭所有 FD
      与释放堆内存（Valgrind / ASan 零泄漏验证）。
2. **文件描述符与内核网络参数调优**：
    - 提升进程最大打开文件数：`ulimit -n 65535`（`systemd` 中配置 `LimitNOFILE=65535`）。
    - 增大全连接队列上限：`net.core.somaxconn = 4096` 与 `net.ipv4.tcp_max_syn_backlog = 4096`，避免高并发建连瞬间 SYN
      丢包（注意同步将 `projects/craft-kv/src/kv_server.c` 中的 `KV_SRV_BACKLOG` 由默认 `512` 调大至 `4096`，因为内核实际生效值为
      `min(backlog, somaxconn)`）。
    - 若未来启用 `fork()` 后台快照，建议设置 `vm.overcommit_memory = 1`，防止内核在可用内存充足时因保守估算拒绝 `fork()`。
3. **连接防护与资源边界**：
    - `epoll` 批处理中严禁边遍历事件数组边直接 `free(conn)`，必须采用 **延迟销毁（Deferred Free）** 规避批内悬垂指针 UAF。
    - 强制限制单个客户端输入缓冲区上限与最大参数数量，防止慢速大包耗尽物理内存触发 Linux OOM Killer。
4. **崩溃演练与数据一致性审计**：
    - 在压测写入过程中执行 `kill -9`，重启后核验 WAL 回放日志、CRC32 截断统计与 `DBSIZE` 一致性。
    - 定期执行 `BGREWRITE` 压缩 WAL 体积（注意当前版本为**同步原子压缩**，会短暂暂停事件循环，应避开延迟敏感高峰），监控
      `INFO` 输出的 `wal_bytes_written`、`connected_clients`、`expired_keys` 与 `rehashing` 状态。
5. **端到端集成测试门禁（`stage09_craft_kv_integration_test`）**：
    - 运行 `ctest --test-dir build -R stage09_craft_kv --output-on-failure -V`，覆盖半关闭流水线排空、CRLF 错误清洗、主从同步与
      TTL 传播、mock 主节点 `-ERR` 握手拒绝及 `craft-kv-cli` 端到端交互。

---

## 5. 全课程结语

恭喜你完成 `linux-craft` 全部九个阶段（32 周）的系统化工程进阶！从第一周初探 Ring 0 / Ring 3 边界与 `/proc` 伪文件系统，到今天亲手用纯
Modern C23 打造出一套集 **非阻塞 `epoll` ET Reactor、渐进式 Rehash 字典（SipHash-2-4）、双策略 TTL、CRC32 崩溃安全 WAL
与简化主从异步复制**
于一体的单节点内存数据库 `craft-kv`，你已经完整走通了 Linux 原生系统软件工程师的核心能力闭环。

继续深入的方向：

- 扩展 `kv_server.c` 支持多线程 I/O 解包（参考 Redis 6.0+ Threaded I/O）与 `io_uring` 异步落盘。
- 将同步 `BGREWRITE` 升级为 `fork()` COW + Rewrite Buffer 后台异步重写，并补充 `PSYNC` 增量续传。
- 引入 **Raft 共识算法** 或分片路由，向真正的分布式强一致存储集群演进。
- 前往完成 [projects/craft-kv/debug_exercise.md](../../projects/craft-kv/debug_exercise.md)
  动手排错实验，并参考 [projects/craft-kv/README.md](../../projects/craft-kv/README.md) 体验主从复制与压测！

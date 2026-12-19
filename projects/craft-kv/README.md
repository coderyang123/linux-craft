# `craft-kv` —— 纯 Modern C23 单节点 RESP2 内存 Key-Value 数据库引擎

> `linux-craft` 阶段九（第 31~32 周）综合实战项目。零第三方依赖，纯 ISO C23 (`-std=c23 -Wall -Wextra -pedantic`) + 原生
> Linux 系统调用实现。定位为**单节点、单线程 RESP2 内存 KV 存储引擎**，内置崩溃安全 WAL 与简化主从异步复制。
>
> **范围边界**：不包含分片集群（Sharding）、Raft 共识、自动故障转移或 `PSYNC` 增量续传；也**未实现** `COMMAND`、`CLIENT`、
> `HELLO`、`AUTH`、`SELECT`、`CONFIG` 等完整 Redis 生态命令。

---

## 1. 核心架构特性

- **网络引擎**：Linux `epoll` 边缘触发（`EPOLLET`）单线程非阻塞 Reactor、`TCP_NODELAY` 低延迟优化、`accept4` `EMFILE`/
  `ENFILE` 暂停与自动恢复、`KV_SRV_MAX_CLIENTS = 4'096`、临时端口 `0` 与 IPv6 `[::1]:6379` 地址解析、半关闭 / `EPOLLHUP`
  排空、批处理延迟销毁防 UAF、`timerfd` 100 ms 统一事件时钟。
- **存储引擎**：双表渐进式 Rehash 哈希表（`ht[0]` / `ht[1]` 分摊扩容）、**SipHash-2-4**（`getrandom()` 128 位随机密钥防
  HashDoS）、二进制安全键值对、惰性校验 + 周期随机采样双策略 TTL。
- **持久化引擎**：21 字节 Little-Endian 定长帧头 + `static constexpr` 256 项 IEEE 802.3 CRC32 查表校验 WAL、
  `flock(LOCK_EX | LOCK_NB)` 独占锁、`always` / `everysec` / `no` 三档刷盘策略（对应 `KV_FSYNC_*` 枚举）、**WAL-first
  一致性**（`SET`/`DEL`/`EXPIRE` 写入失败时按 `pre_offset` 回滚）、区分 EOF 尾部撕裂截断（`ftruncate`）与文件中间损坏（返回
  `KV_ERR_CORRUPT`，拒绝抹除后续有效记录）、`BGREWRITE` 使用 `mkostemp` `0600` 临时文件 + `fsync` + 原子 `rename`（若重开失败则置
  `wal->fd = -1`）。
- **协议与 CLI**：流式 RESP2 子集解析与编码（`kv_buf_t` `read_pos` 游标实现均摊 $O(N)$ 流水线消费、Inline 引号转义与闭合引号后校验、
  `kv_resp_write_error` 及未知命令 CRLF 清洗）；`craft-kv-cli` 支持严格 `parse_u64_positive`、缺失参数检查、$O(N)$ 增量响应扫描、
  `--bench` 错误跟踪与 `\xNN` 二进制转义（注：对 `redis-cli` / `redis-benchmark` 仅在下方已实现命令范围内可用）。
- **简化主从异步复制**：`SYNC` 全量快照流（64 MiB `KV_SRV_MAX_REPLICA_OUT_BUF` 慢从节点上限，已过期键编码为 `DEL`）+ 实时增量传播；
  `handle_master_read()` 强制 32 MiB 上限、拒绝 `-ERR` 握手回复、`+FULLRESYNC` 时重建清空从节点旧键并压缩 WAL、非阻塞指数退避重连（
  `200 ms` ~ `5'000 ms`）；`REPLICAOF <host> <port>` / `REPLICAOF NO ONE` 动态切换与从节点 `READONLY` 写保护。

---

## 2. 目录结构

```
projects/craft-kv/
├── CMakeLists.txt           # C23 静态库、服务端、客户端与 CTest 构建配置
├── README.md                # 本文件
├── include/
│   ├── kv_common.h          # 公共 constexpr 常量、强类型枚举、时钟与 CRC32 声明
│   ├── kv_dict.h            # 渐进式 Rehash 哈希表接口
│   ├── kv_wal.h             # 崩溃安全 WAL 持久化接口
│   ├── kv_resp.h            # 动态缓冲区与流式 RESP2 编解码接口
│   └── kv_server.h          # epoll ET Reactor 服务器与主从复制接口
├── src/
│   ├── kv_dict.c            # 哈希表、渐进式 Rehash 与双策略 TTL 实现
│   ├── kv_wal.c             # CRC32、WAL 追加、撕裂恢复与原子压缩实现
│   ├── kv_resp.c            # 零拷贝流式 RESP2 解析与响应格式化实现
│   ├── kv_server.c          # epoll ET 事件循环、命令分发与主从复制实现
│   ├── main.c               # craft-kv-server 入口与 CLI 参数解析
│   └── cli_main.c           # craft-kv-cli 交互客户端与内置压测模式
├── tests/
│   ├── test_craft_kv.c             # 单元测试套件 (stage09_craft_kv_test)
│   └── test_craft_kv_integration.c # 端到端集成测试 (stage09_craft_kv_integration_test)
└── debug_exercise.md               # 阶段九排错实验（WAL 损坏/CRLF 清洗/主从同步/BGREWRITE 延迟）
```

---

## 3. 快速构建与测试

### 顶层集成构建（推荐，与全仓库统一路径一致）

顶层 `CMakeLists.txt` 已默认启用 `add_subdirectory(projects/craft-kv)` 与 `enable_testing()`，直接在仓库根目录构建即可（产物输出至
`build/bin/` 与 `build/lib/`）：

```bash
cmake -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build --target craft-kv-server craft-kv-cli test_craft_kv test_craft_kv_integration -j
ctest --test-dir build -R stage09_craft_kv --output-on-failure -V
```

### 独立构建（可选）

```bash
cmake -S projects/craft-kv -B projects/craft-kv/build -DCMAKE_BUILD_TYPE=Release
cmake --build projects/craft-kv/build -j
ctest --test-dir projects/craft-kv/build --output-on-failure
```

> 若采用独立构建，下方演示与压测命令中的 `./build/bin/craft-kv-*` 替换为 `./projects/craft-kv/build/craft-kv-*` 即可。

---

## 4. 支持的命令列表

| 命令            | 语法                                            | 语义说明                                                                                                                         |
|:----------------|:------------------------------------------------|:---------------------------------------------------------------------------------------------------------------------------------|
| **`PING`**      | `PING [message]`                                | 连通性探测，默认返回 `+PONG`，带参数回显 Bulk String                                                                             |
| **`SET`**       | `SET key value [EX sec \| PX ms]`               | 写入二进制安全键值对，支持秒/毫秒级 TTL（从节点只读拒绝）                                                                        |
| **`GET`**       | `GET key`                                       | 读取键值（触发惰性过期检查），不存在返回 `(nil)`                                                                                 |
| **`DEL`**       | `DEL key [key ...]`                             | 删除一个或多个键，返回实际删除数量                                                                                               |
| **`EXISTS`**    | `EXISTS key [key ...]`                          | 判断键是否存在，返回存在的键数量                                                                                                 |
| **`EXPIRE`**    | `EXPIRE key seconds`                            | 为已存在键设置秒级过期时间（`<= 0` 立即删除）                                                                                    |
| **`TTL`**       | `TTL key`                                       | 返回剩余秒数；`-1` 表示永不过期，`-2` 表示不存在或已过期                                                                         |
| **`DBSIZE`**    | `DBSIZE`                                        | 返回当前哈希表键总数                                                                                                             |
| **`KEYS`**      | `KEYS [pattern]`                                | 返回匹配（默认全部）存活键数组，支持 `*` 与 `?` 通配符                                                                           |
| **`BGREWRITE`** | `BGREWRITE`                                     | **同步原子压缩（synchronous atomic compaction）** WAL 文件，消除冗余历史（执行期间会短暂暂停事件循环，并非 `fork()` 异步子进程） |
| **`INFO`**      | `INFO`                                          | 输出服务端运行指标（版本、运行时间、连接数、角色、副本数、键数、WAL 字节）                                                       |
| **`SYNC`**      | `SYNC`                                          | 内部复制协议：注册当前连接为副本，流式下发全量快照并订阅增量写入                                                                 |
| **`REPLICAOF`** | `REPLICAOF <host> <port>`<br>`REPLICAOF NO ONE` | 动态指定上游主节点进入只读副本模式，或晋升为主节点                                                                               |
| **`QUIT`**      | `QUIT`                                          | 刷新响应缓冲后优雅断开连接                                                                                                       |

---

## 5. 主从异步复制实战演示

开启三个终端体验完整的主从全量同步、增量传播、只读保护与故障晋升：

```bash
# 终端 1：启动 Master (Port 6379)
./build/bin/craft-kv-server --port 6379 --wal /tmp/master.wal --fsync everysec

# 终端 2：启动 Replica (Port 6380)，启动时直接挂载主节点
./build/bin/craft-kv-server --port 6380 --wal /tmp/replica.wal --replicaof 127.0.0.1:6379

# 终端 3：验证写入、自动同步与只读保护
./build/bin/craft-kv-cli --port 6379 SET course "linux-craft-c23" EX 300
./build/bin/craft-kv-cli --port 6380 GET course        # 输出: "linux-craft-c23"
./build/bin/craft-kv-cli --port 6380 TTL course        # 输出: (integer) ~300
./build/bin/craft-kv-cli --port 6380 SET forbidden 1   # 输出: (error) READONLY ...
./build/bin/craft-kv-cli --port 6379 INFO              # 查看 connected_replicas:1

# 模拟主节点故障后，将从节点动态晋升为主节点
./build/bin/craft-kv-cli --port 6380 REPLICAOF NO ONE
./build/bin/craft-kv-cli --port 6380 SET promoted ok   # 晋升成功，恢复写入！
```

---

## 6. 性能基准压测指南

```bash
# 1. 内置顺序压测（20,000 次 SET + 20,000 次 GET）
./build/bin/craft-kv-cli --port 6379 --bench 20000 --pipeline 1

# 2. 内置 16 路流水线压测（100,000 次 SET + 100,000 次 GET）
./build/bin/craft-kv-cli --port 6379 --bench 100000 --pipeline 16

# 3. 仅针对已实现子集 (set/get/ping) 的 redis-benchmark 对比压测
redis-benchmark -h 127.0.0.1 -p 6379 -t set,get,ping -n 100000 -c 50 -P 16 -q
```

**下一步实战排错**：完成运行与压测后，请前往 [debug_exercise.md](debug_exercise.md) 动手完成 WAL 损坏定位、RESP2 CRLF
注入防护验证、主从握手 `-ERR` 拒绝与同步 `BGREWRITE` 延迟观察实验。

深入理论架构与内核剖析请参阅：[Stage 9 架构与存储引擎](../../docs/stage09_craft_kv/week31_architecture_and_storage_engine.md)
与 [RESP2、复制与压测](../../docs/stage09_craft_kv/week32_replication_cluster_and_benchmark.md)。

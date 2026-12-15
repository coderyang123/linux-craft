# `craft-kv` —— 纯 Modern C23 分布式高性能内存 Key-Value 数据库引擎

> `linux-craft` 阶段九（第 31~32 周）终极实战项目。零第三方依赖，纯 ISO C23 (`-std=c23 -Wall -Wextra -pedantic`) + 原生
> Linux 系统调用实现。

---

## 1. 核心架构特性

- **网络引擎**：Linux `epoll` 边缘触发（`EPOLLET`）单线程非阻塞 Reactor、`TCP_NODELAY` 低延迟优化、批处理延迟销毁防 UAF、
  `timerfd` 100 ms 统一事件时钟。
- **存储引擎**：双表渐进式 Rehash 哈希表（`ht[0]` / `ht[1]` 分摊扩容）、加盐 FNV-1a 64
  位雪崩哈希、二进制安全键值对、惰性校验 + 周期随机采样双策略 TTL。
- **持久化引擎**：21 字节 Little-Endian 定长帧头 + IEEE 802.3 CRC32 校验 WAL、`always` / `everysec` / `no` 三档刷盘策略（对应
  `KV_FSYNC_*` 枚举）、宕机尾部撕裂（Torn Write）自动截断恢复、`BGREWRITE` 临时文件 + `fsync` + 原子 `rename` 压缩。
- **协议与生态**：完整流式 RESP2 协议解析与编码（支持 Pipelining 与 Inline 命令），100% 兼容 `craft-kv-cli` 与标准
  `redis-cli` / `redis-benchmark`。
- **分布式复制**：主从异步复制（`SYNC` 全量快照流 + 实时增量传播）、`REPLICAOF <host> <port>` / `REPLICAOF NO ONE`
  动态切换、从节点自动强制 `READONLY` 写保护。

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
└── tests/
    └── test_craft_kv.c      # 单元测试套件 (stage09_craft_kv_test)
```

---

## 3. 快速构建与测试

### 顶层集成构建（推荐，与全仓库统一路径一致）

顶层 `CMakeLists.txt` 已默认启用 `add_subdirectory(projects/craft-kv)` 与 `enable_testing()`，直接在仓库根目录构建即可（产物输出至
`build/bin/` 与 `build/lib/`）：

```bash
cmake -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build --target craft-kv-server craft-kv-cli test_craft_kv -j
ctest --test-dir build -R stage09_craft_kv_test --output-on-failure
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

| 命令            | 语法                                            | 语义说明                                                                   |
|:----------------|:------------------------------------------------|:---------------------------------------------------------------------------|
| **`PING`**      | `PING [message]`                                | 连通性探测，默认返回 `+PONG`，带参数回显 Bulk String                       |
| **`SET`**       | `SET key value [EX sec \| PX ms]`               | 写入二进制安全键值对，支持秒/毫秒级 TTL（从节点只读拒绝）                  |
| **`GET`**       | `GET key`                                       | 读取键值（触发惰性过期检查），不存在返回 `(nil)`                           |
| **`DEL`**       | `DEL key [key ...]`                             | 删除一个或多个键，返回实际删除数量                                         |
| **`EXISTS`**    | `EXISTS key [key ...]`                          | 判断键是否存在，返回存在的键数量                                           |
| **`EXPIRE`**    | `EXPIRE key seconds`                            | 为已存在键设置秒级过期时间（`<= 0` 立即删除）                              |
| **`TTL`**       | `TTL key`                                       | 返回剩余秒数；`-1` 表示永不过期，`-2` 表示不存在或已过期                   |
| **`DBSIZE`**    | `DBSIZE`                                        | 返回当前哈希表键总数                                                       |
| **`KEYS`**      | `KEYS [pattern]`                                | 返回匹配（默认全部）存活键数组，支持 `*` 与 `?` 通配符                     |
| **`BGREWRITE`** | `BGREWRITE`                                     | 原子压缩 WAL 文件，消除冗余覆盖与删除历史                                  |
| **`INFO`**      | `INFO`                                          | 输出服务端运行指标（版本、运行时间、连接数、角色、副本数、键数、WAL 字节） |
| **`SYNC`**      | `SYNC`                                          | 内部复制协议：注册当前连接为副本，流式下发全量快照并订阅增量写入           |
| **`REPLICAOF`** | `REPLICAOF <host> <port>`<br>`REPLICAOF NO ONE` | 动态指定上游主节点进入只读副本模式，或晋升为主节点                         |
| **`QUIT`**      | `QUIT`                                          | 刷新响应缓冲后优雅断开连接                                                 |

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

# 3. 兼容标准 redis-benchmark 压测
redis-benchmark -h 127.0.0.1 -p 6379 -t set,get,ping -n 100000 -c 50 -P 16 -q
```

深入理论架构与内核剖析请参阅：[Stage 9 架构与存储引擎](../../docs/stage09_craft_kv/week31_architecture_and_storage_engine.md)
与 [RESP2、复制与压测](../../docs/stage09_craft_kv/week32_replication_cluster_and_benchmark.md)。

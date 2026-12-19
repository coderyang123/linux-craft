# 阶段九（第 31~32 周）：综合实战 —— 单节点 RESP2 内存数据库引擎 `craft-kv`

> **阶段定位**：`linux-craft` 课程收官之作。综合运用阶段一至阶段八的核心技术栈（Linux 系统调用、ELF 与 CMake
> 工程化、进程与信号治理、内存布局与分配策略、高并发 `epoll` ET Reactor 网络框架、持久化 I/O 语义以及 `perf` 性能剖析），使用纯
> **Modern C23 (ISO/IEC 9899:2024)** 从零构建一个**单节点、单线程 RESP2 内存 Key-Value 存储引擎**（支持崩溃安全 WAL
> 持久化与简化主从异步复制）。
>
> **范围边界说明**：`craft-kv` 专注于系统工程核心链路，**不包含**分片集群（Sharding）、Raft 共识、自动故障转移或 `PSYNC`
> 增量续传；也**未实现** `COMMAND`、`CLIENT`、`HELLO`、`AUTH`、`SELECT`、`CONFIG` 等完整 Redis 生态命令。此外，`BGREWRITE`
> 在当前单线程架构下实现为**同步原子压缩（synchronous atomic compaction）**，执行期间会短暂暂停事件循环。

---

## 1. 阶段学习路线图

|     周次     | 核心主题                                                                               | 深入文档                                                                                   | 对应代码模块                                                                                                                                                                           |
|:------------:|:---------------------------------------------------------------------------------------|:-------------------------------------------------------------------------------------------|:---------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------|
| **第 31 周** | 系统全景架构、渐进式 Rehash 哈希表、双策略 TTL 淘汰与 CRC32 崩溃安全 WAL 持久化        | [week31_architecture_and_storage_engine.md](week31_architecture_and_storage_engine.md)     | `include/kv_common.h`<br>`include/kv_dict.h` / `src/kv_dict.c`<br>`include/kv_wal.h` / `src/kv_wal.c`                                                                                  |
| **第 32 周** | RESP2 流式协议解析器、主从异步复制（全量快照 + 增量流）、`craft-kv-cli` 压测与调优清单 | [week32_replication_cluster_and_benchmark.md](week32_replication_cluster_and_benchmark.md) | `include/kv_resp.h` / `src/kv_resp.c`<br>`include/kv_server.h` / `src/kv_server.c`<br>`src/main.c` / `src/cli_main.c`<br>`tests/test_craft_kv.c` / `tests/test_craft_kv_integration.c` |

---

## 2. 阶段一至阶段八知识图谱汇流

`craft-kv` 不是孤立的玩具 Demo，而是前八个阶段系统能力的集中工程落地：

```
+------------------------------------------------------------------------------+
|                      craft-kv 单节点 RESP2 内存数据库引擎                       |
+------------------------------------------------------------------------------+
|  Stage 1~2: Modern C23 + CMake 模块化静态库 (craft_kv_engine) + CTest 回归    |
|  Stage 3:   信号安全停机 (SIGINT/SIGTERM/SIGPIPE)、POSIX 文件原子 rename、fork() 原理 |
|  Stage 4:   二进制安全紧凑内存布局、渐进式 Rehash 双表扩容、COW 虚拟页机制与低碎片释放 |
|  Stage 5~6: 无锁并发设计思维、伪共享/内存序认知与跨进程共享/落盘架构经验        |
|  Stage 7:   epoll Edge-Triggered (ET) Reactor、非阻塞 TCP、timerfd 统一时钟  |
|  Stage 8:   perf 热点剖析、TCP_NODELAY 尾延迟优化、压测与生产上线检查清单    |
+------------------------------------------------------------------------------+
```

---

## 3. 工程产物总览

完整工程位于 [`projects/craft-kv/`](../../projects/craft-kv/README.md)（排错实战见 [
`debug_exercise.md`](../../projects/craft-kv/debug_exercise.md)），编译后产出四个可执行目标与一个核心引擎静态库：

1. **`libcraft_kv_engine.a`**：核心存储引擎库（字典引擎 SipHash-2-4 + WAL 持久化 + RESP2 编解码 + `epoll` ET Reactor 服务器）。
2. **`craft-kv-server`**：独立数据库服务端进程，支持端口监听（含临时端口 `0`）、IPv6 `[::1]:6379` 副本目标解析、WAL
   回放与同步原子压缩、主从角色动态切换。
3. **`craft-kv-cli`**：RESP2 交互式客户端与内置压测工具（`--bench` 含错误统计 / `--pipeline` / `\xNN` 二进制转义）。
4. **`test_craft_kv` & `test_craft_kv_integration`**：单元测试（`stage09_craft_kv_test`）与端到端集成测试（
   `stage09_craft_kv_integration_test`），覆盖 5'000 Key 渐进式 Rehash、双策略 TTL、WAL 尾部撕裂恢复 vs 中间损坏
   `KV_ERR_CORRUPT`、半关闭流水线排空、CRLF 错误清洗、主从同步与 TTL 转换、以及 mock 主节点 `-ERR` 握手拒绝。

---

## 4. 验收里程碑

完成本阶段后，你应能够独立完成以下验证闭环：

- 使用 `cmake` 在 `-std=c23 -Wall -Wextra -pedantic` 下零警告构建 `craft-kv` 并通过全部 `ctest` 回归测试。
- 使用 `craft-kv-cli`（或对上述已实现子集使用 `redis-cli -p 6379`，注意未实现 `COMMAND`/`HELLO`/`AUTH`/`SELECT`/`CONFIG`
  等命令）交互执行 `SET` / `GET` / `EXPIRE` / `TTL` / `DEL` / `KEYS` / `INFO` /
  `BGREWRITE`。
- 启动一主一从两个 `craft-kv-server` 实例，执行 `REPLICAOF 127.0.0.1 6379`，验证全量快照同步、增量命令实时传播以及从节点
  `READONLY` 写保护。
- 模拟 `kill -9` 强杀、磁盘尾部半写入（Torn Write -> `ftruncate` 恢复）与文件中间字节损坏（返回 `KV_ERR_CORRUPT`
  且不抹除后续有效记录）。
- 完成 [projects/craft-kv/debug_exercise.md](../../projects/craft-kv/debug_exercise.md) 中的 4 个排错实验与思考题。
- 使用 `craft-kv-cli --bench`（或仅测试 `set`/`get`/`ping` 的 `redis-benchmark`）与 `perf record -g` 定位热点函数并观察尾延迟。

---

**上一阶段**：[阶段八：高级 Linux 调试、守护进程化与性能调优](../stage08_debug_perf/README.md) ·
**返回总览**：[Linux-Craft 课程主页](../../README.md)

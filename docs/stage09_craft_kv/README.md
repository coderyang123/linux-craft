# 阶段九（第 31~32 周）：终极实战 —— 分布式内存数据库引擎 `craft-kv`

> **阶段定位**：`linux-craft` 课程收官之作。综合运用阶段一至阶段八的全部核心技术栈（Linux 系统调用、ELF 与 CMake
> 工程化、进程与信号治理、内存布局与分配策略、高并发 `epoll` ET Reactor 网络框架、持久化 I/O 语义以及 `perf` 性能剖析），使用纯
> **Modern C23 (ISO/IEC 9899:2024)** 从零构建一个可运行、可持久化、支持主从异步复制并兼容 `redis-cli` 的高性能分布式
> Key-Value 数据库引擎 `craft-kv`。

---

## 1. 阶段学习路线图

|     周次     | 核心主题                                                                               | 深入文档                                                                                   | 对应代码模块                                                                                                                                     |
|:------------:|:---------------------------------------------------------------------------------------|:-------------------------------------------------------------------------------------------|:-------------------------------------------------------------------------------------------------------------------------------------------------|
| **第 31 周** | 系统全景架构、渐进式 Rehash 哈希表、双策略 TTL 淘汰与 CRC32 崩溃安全 WAL 持久化        | [week31_architecture_and_storage_engine.md](week31_architecture_and_storage_engine.md)     | `include/kv_common.h`<br>`include/kv_dict.h` / `src/kv_dict.c`<br>`include/kv_wal.h` / `src/kv_wal.c`                                            |
| **第 32 周** | RESP2 流式协议解析器、主从异步复制（全量快照 + 增量流）、`craft-kv-cli` 压测与生产调优 | [week32_replication_cluster_and_benchmark.md](week32_replication_cluster_and_benchmark.md) | `include/kv_resp.h` / `src/kv_resp.c`<br>`include/kv_server.h` / `src/kv_server.c`<br>`src/main.c` / `src/cli_main.c`<br>`tests/test_craft_kv.c` |

---

## 2. 阶段一至阶段八知识图谱汇流

`craft-kv` 不是孤立的玩具 Demo，而是前八个阶段系统能力的集中工程落地：

```
+------------------------------------------------------------------------------+
|                      craft-kv 分布式内存数据库引擎                            |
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

完整工程位于 [`projects/craft-kv/`](../../projects/craft-kv/README.md)，编译后产出三个可执行目标与一个核心引擎静态库：

1. **`libcraft_kv_engine.a`**：核心存储引擎库（字典引擎 + WAL 持久化 + RESP2 编解码 + `epoll` ET Reactor 服务器）。
2. **`craft-kv-server`**：独立数据库服务端进程，支持端口监听、WAL 回放与压缩、主从角色动态切换。
3. **`craft-kv-cli`**：兼容 RESP2 的交互式客户端与内置高并发压测工具（`--bench` / `--pipeline`）。
4. **`test_craft_kv`**：自动化单元测试套件（已注册为 `stage09_craft_kv_test`），覆盖 5'000 Key 渐进式 Rehash、惰性/主动 TTL
   淘汰、WAL 尾部撕裂恢复与原子压缩、RESP2 逐字节流式解析及只读副本拦截。

---

## 4. 验收里程碑

完成本阶段后，你应能够独立完成以下验证闭环：

- 使用 `cmake` 在 `-std=c23 -Wall -Wextra -pedantic` 下零警告构建 `craft-kv` 并通过全部 `ctest` 回归测试。
- 使用 `craft-kv-cli` 或标准 `redis-cli -p 6379` 交互执行 `SET` / `GET` / `EXPIRE` / `TTL` / `DEL` / `KEYS` / `INFO` /
  `BGREWRITE`。
- 启动一主一从两个 `craft-kv-server` 实例，执行 `REPLICAOF 127.0.0.1 6379`，验证全量快照同步、增量命令实时传播以及从节点
  `READONLY` 写保护。
- 模拟 `kill -9` 强杀与磁盘尾部半写入（Torn Write），验证重启后 CRC32 校验精准截断受损尾部并 100% 恢复已落盘数据。
- 使用 `craft-kv-cli --bench` 或 `redis-benchmark` 与 `perf record -g` 定位热点函数并完成尾延迟调优。

---

**上一阶段**：[阶段八：高级 Linux 调试、守护进程化与性能调优](../stage08_debug_perf/README.md) ·
**返回总览**：[Linux-Craft 课程主页](../../README.md)

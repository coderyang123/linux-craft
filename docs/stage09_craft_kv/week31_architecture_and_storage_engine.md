# 阶段九（第 31 周）：`craft-kv` 系统全景架构与存储引擎深度剖析

> **模块目标**：打通前八个阶段的系统编程知识，从内核 I/O 事件多路复用、渐进式 Rehash 哈希表、双策略 TTL 过期淘汰，到基于
> CRC32 校验与原子 `rename` 的崩溃安全 Write-Ahead Log（WAL），透彻掌握工业级内存数据库引擎的核心设计原理与 Modern C23 落地实现。

---

## 1. `craft-kv` 系统全景架构图

`craft-kv` 采用经典的 **单线程非阻塞事件驱动（Single-Threaded epoll ET Reactor）** 模型。所有客户端连接、主从复制通道与周期性定时器统一收敛到一个内核
`epoll` 实例中，核心数据结构完全无需加锁，避免了多线程锁竞争与跨核 Cache Line 抖动（False Sharing）。

```
                              +----------------------------------------+
                              |   Clients (craft-kv-cli / redis-cli)   |
                              +-------------------+--------------------+
                                                  | TCP (RESP2 / Inline)
                                                  v
+---------------------------------------------------------------------------------------------------+
|                                   craft-kv-server (Ring 3)                                        |
|                                                                                                   |
|  +---------------------------------------------------------------------------------------------+  |
|  |                     epoll Edge-Triggered (EPOLLET) Event Loop (kv_server.c)                 |  |
|  |                                                                                             |  |
|  |   [listen_fd]               [client_fd_0..N]               [timer_fd (100ms)]               |  |
|  |   accept4(NONBLOCK)         non-blocking read/write        1) Active TTL Expire Cycle       |  |
|  |   TCP_NODELAY               deferred-free safe close       2) WAL EVERYSEC fdatasync()      |  |
|  +-----------------+---------------------+-------------------------------+---------------------+  |
|                    |                     |                               |                        |
|                    v                     v                               v                        |
|  +---------------------------------+   +-------------------------------------------------------+  |
|  | RESP2 Stream Parser & Encoder   |   |              Command Dispatcher                       |  |
|  | (kv_resp.c)                     |-->| PING / SET / GET / DEL / EXISTS / EXPIRE / TTL        |  |
|  |  - Zero-copy slice parsing      |   | DBSIZE / KEYS / BGREWRITE / INFO / SYNC / REPLICAOF / QUIT |  |
|  |  - Partial TCP frame buffering  |   +-----------+-----------------------+-------------------+  |
|  |  - Inline & Multibulk support   |               |                       |                      |
|  +---------------------------------+               v                       v                      |
|                                     +-------------------------+   +----------------------------+  |
|                                     |  Storage Engine         |   | Replication Subsystem      |  |
|                                     |  (kv_dict.c)            |   | (kv_server.c)              |  |
|                                     |  - Dual-table ht[0]/ht[1]   | - Master: SYNC snapshot +  |  |
|                                     |  - Progressive Rehash   |   |   incremental RESP stream  |  |
|                                     |  - Seeded FNV-1a 64-bit |   | - Replica: non-blocking    |  |
|                                     |  - Lazy + Active TTL    |   |   upstream + READONLY gate |  |
|                                     +------------+------------+   +----------------------------+  |
|                                                  |                                                |
|                                                  v                                                |
|                                     +-------------------------+                                   |
|                                     | Crash-Safe WAL Engine   |                                   |
|                                     | (kv_wal.c)              |                                   |
|                                     | - 21B LE Header + CRC32 |                                   |
|                                     | - Torn-tail truncation  |                                   |
|                                     | - Atomic compact rename |                                   |
|                                     +------------+------------+                                   |
+--------------------------------------------------|------------------------------------------------+
                                                   | write() / fdatasync() / rename()
                                                   v
+---------------------------------------------------------------------------------------------------+
|                           Linux Kernel VFS / Page Cache / Block Layer (Ring 0)                    |
|               [ epoll RB-Tree + Ready List ]   [ TCP Socket Buffers ]   [ NVMe / ext4 ]           |
+---------------------------------------------------------------------------------------------------+
```

### 1.1 为何选择单线程 Reactor 而非多线程锁表？

内存数据库的性能瓶颈通常不在单核 CPU 算力（单核现代 x86-64 每秒可执行超过 100 万次哈希表读写），而在 **系统调用频率、内存延迟（L1/L2/L3
Cache 命中率）与内核协议栈拷贝**。

| 架构维度           | Redis                                           | Memcached                           | `craft-kv`                                            |
|:-------------------|:------------------------------------------------|:------------------------------------|:------------------------------------------------------|
| **网络事件模型**   | 单线程主循环 (`epoll`/`kqueue`) + 可选 I/O 线程 | 多线程 Libevent + Worker 线程池     | 单线程 `epoll` ET (`EPOLLET`) Reactor + `timerfd`     |
| **核心索引结构**   | 渐进式 Rehash 链式哈希表 (`dict`)               | 分段锁哈希表 + 后台维护线程扩容     | 双表渐进式 Rehash 链式哈希表 (`kv_dict_t`)            |
| **内存与对象模型** | jemalloc + 多种底层编码 (SDS/Listpack/Skiplist) | Slab Allocator（固定 Chunk 尺寸类） | 紧凑二进制安全键值对（长度前缀 + 零拷贝切片视图）     |
| **持久化能力**     | RDB 快照 + AOF 追加日志（支持混合持久化）       | 纯内存缓存，无持久化                | 二进制 CRC32 校验 WAL + 原子压缩 (`BGREWRITE`)        |
| **过期淘汰策略**   | 惰性删除 + 周期随机采样（20 key/轮）            | 惰性删除 + LRU 维护线程             | 惰性校验 + `timerfd` 驱动周期随机采样（20 key/轮）    |
| **主从复制机制**   | 异步复制（`PSYNC` 部分重同步 + 复制积压缓冲区） | 原生无内置复制（依赖代理层）        | 异步复制（`SYNC` 全量流 + 实时命令传播 + `READONLY`） |

---

## 2. 核心存储引擎：渐进式 Rehash 哈希表深度剖析

### 2.1 为什么一次性 Rehash 是实时系统的“延迟杀手”？

假设哈希表当前存储了 `1'000'000` 个 Key。当装载因子达到阈值（$\alpha = \frac{N}{M} \ge 1.0$）时，如果采用一次性全量重哈希：

- 必须分配新桶数组 `2'000'000 * 8 = 16 MiB`。
- 在单次 `SET` 请求路径中遍历全部 100 万个节点并重新链接，耗时可达 **50~150 ms**。
- 在这 100 ms 内，单线程事件循环完全阻塞，所有在线请求的 **P99 / P999 尾延迟瞬间雪崩**。

### 2.2 双表结构 `ht[0]` / `ht[1]` 与分摊迁移机制

`craft-kv` 采用与 Redis 同源的 **双表渐进式 Rehash（Progressive Rehashing）**，将一次巨大的 $O (N)$
停顿打散为成千上万次微秒级的 $O (1)$ 迁移步长：

```
                 +-------------------------------------------+
                 |            kv_dict_t (rehash_idx = 2)     |
                 +-------------------------------------------+
                    |                                     |
        ht[0] (旧表, size=4)                   ht[1] (新表, size=8)
     +---+                                  +---+
 [0] | X |  (已迁移清空)                 [0] | * | --> [key_a]
     +---+                                  +---+
 [1] | X |  (已迁移清空)                 [1] |   |
     +---+                                  +---+
 [2] | * | --> [key_c] --> [key_d]      [2] |   |     <-- 下次操作仅迁移 ht[0][2]
     +---+        \                         +---+
 [3] | * | --> [key_e]                      ...
     +---+                                  +---+
                                        [6] | * | --> [key_b]
                                            +---+
```

#### 核心设计细节与不变量

1. **缓存 64 位哈希值（Cached Hash）**：
   每个 `kv_entry_t` 节点都保存创建时计算好的 `uint64_t hash`。在渐进式迁移节点时，只需一次位运算
   `entry->hash & ht[1].mask` 即可算出新桶下标， **无需重新扫描 Key 字节流计算哈希**。
2. **加盐 FNV-1a 64 位哈希（防 HashDoS）**：
   每个 `kv_dict_t` 实例初始化时混合时间戳与实例地址生成独立 `hash_seed`：
   ```c
   static constexpr uint64_t KV_DICT_FNV_OFFSET_BASIS = 14'695'981'039'346'656'037ULL;
   static constexpr uint64_t KV_DICT_FNV_PRIME = 1'099'511'628'211ULL;

   [[nodiscard]] static uint64_t dict_hash_bytes(const char *key, size_t len, uint64_t seed) {
       uint64_t h = KV_DICT_FNV_OFFSET_BASIS ^ seed;
       auto p = (const uint8_t *)key;
       for (size_t i = 0; i < len; ++i) {
           h ^= p[i];
           h *= KV_DICT_FNV_PRIME;
       }
       // Avalanche finalizer (SplitMix64 混淆步，改善低位掩码均匀性)
       h ^= h >> 30;
       h *= 0xBF58'476D'1CE4'E5B9ULL;
       h ^= h >> 27;
       h *= 0x94D0'49BB'1331'11EBULL;
       h ^= h >> 31;
       return h;
   }
   ```
   > **为什么加 SplitMix64 Avalanche 尾混？** FNV-1a 在短字符串（如 `"k1"`, `"k2"`, `"k3"`）的低比特位上离散度偏弱，而 2
   的幂次桶掩码 `hash & (size - 1)` 恰好只取低位。追加一轮 64 位雪崩混淆后，短 Key 冲突率骤降，且额外开销仅为 3 次位移 + 2
   次乘法（约 2 ns）。
3. **空桶步长上限保护**：
   若旧表高度稀疏（例如删空了 99% 的 Key），单次 `dict_rehash_step(dict, 1)` 最多跳过 `max_buckets * 10`
   个连续空桶后立即返回，严格约束最坏情况下的单次操作延迟上界。
4. **双表路由不变量（严防重复 Key）**：
    - **读 / 查 / 删**（`GET`, `EXISTS`, `TTL`, `DEL`, `EXPIRE`）：同时查找 `ht[0]` 与 `ht[1]`。
    - **写**（`SET`）：先在 `ht[0]` 和 `ht[1]` 查找是否已存在旧键；若命中则 **原地替换值与 TTL**；若为全新键，Rehash 期间
      **一律插入 `ht[1]`**，确保 `ht[0]` 节点数单调递减直至归零。
    - **收尾切换**：当 `ht[0].used == 0` 时，释放 `ht[0].buckets`，执行 `ht[0] = ht[1]; ht[1] = {}; rehash_idx = -1;`。
5. **二进制安全（Binary-Safe）**：
   Key 与 Value 均携带显式长度 `size_t len`，允许包含任意 `\0` 空字节与二进制协议载荷，比较严格使用
   `key_len == e->key_len && memcmp(key, e->key, key_len) == 0`。

### 2.3 内存池协同思路（衔接阶段四）

在高频小对象分配场景下（百万级短 Key/Value），直接调用 `malloc`/`free` 会触发 glibc ptmalloc 的堆元数据开销与碎片化。在
`craft-kv` 架构中，可以将 `kv_entry_t`（固定 56 字节）交由阶段四实现的 **定长 Slab / Segregated Memory Pool** 接管：

- 固定大小节点 `kv_entry_t` 从 64B Slab 空闲链表 $O (1)$ 弹出，且相邻节点物理连续，极大提升拉链遍历时的 CPU L1 Cache
  空间局部性。
- 可变长字符串按尺寸分级（32B / 64B / 128B / 256B / 大块直走堆分配），将单条 KV 记录的堆头开销压缩至极低。

---

## 3. 双策略 TTL 过期淘汰机制

为每个 Key 单独创建一个内核定时器是不现实的（100 万个 Key 会瞬间耗尽内核资源与 CPU）。工业级内存数据库统一采用
**“惰性过期 + 主动随机采样”** 的双保险架构。

### 3.1 时间基准选择：`CLOCK_REALTIME` vs `CLOCK_MONOTONIC`

| 时钟源                                      | 特性                                          | `craft-kv` 用途                                                                                                     |
|:--------------------------------------------|:----------------------------------------------|:--------------------------------------------------------------------------------------------------------------------|
| **`CLOCK_REALTIME`** (`kv_now_ms()`)        | Unix 纪元毫秒时间戳，跨进程重启有意义         | **Key 过期绝对时间戳 `expire_at_ms`**。写入 WAL 后，即使服务器宕机 10 分钟再重启，回放时仍能准确判定该 Key 已过期！ |
| **`CLOCK_MONOTONIC`** (`kv_monotonic_ms()`) | 单调递增时钟，不受 NTP 校时或系统改时回拨影响 | 服务器运行时间 `uptime`、`EVERYSEC` 刷盘间隔判定、压测延迟统计。                                                    |

### 3.2 惰性过期（Lazy Expiration）

当客户端执行 `GET`、`EXISTS`、`TTL` 或 `EXPIRE` 访问某个 Key 时：

1. 定位到节点 `entry`。
2. 若 `entry->expire_at_ms != KV_NO_EXPIRE && kv_now_ms() >= entry->expire_at_ms`：
    - 立即将其从所在桶链表中摘除并释放内存。
    - 累加统计指标 `dict->expired_keys++`。
    - 对调用方返回“键不存在”（`KV_ERR_NOT_FOUND` / `false` / `-2`）。

**优点**：零后台 CPU 消耗，读路径强一致（绝不会读到已过期脏数据）。  
**缺陷**：如果海量设置过期的 Key 再也不被访问，它们会永久滞留在内存中形成逻辑内存泄漏。

### 3.3 主动随机采样过期（Active Expiration via `timerfd`）

为彻底消灭“冷过期键”内存堆积，`craft-kv` 将 Linux **`timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK | TFD_CLOEXEC)`** 注册进
`epoll` 主事件循环，每 **100 ms** 触发一次 `kv_dict_active_expire_cycle(dict, 20)`：

```
  [ timerfd 100ms 触发 ]
            |
            v
  +----------------------------------------------------------+
  |  单轮随机采样 (xorshift64* PRNG 最多探测 80 桶、采样 20 键) |
  |   - 检查桶内节点 expire_at_ms <= now_ms                  |
  |   - 过期则原地摘链释放，记录本轮 expired_round            |
  +----------------------------+-----------------------------+
                             |
             本轮过期比例 > 25% 且轮次 < 16 ?
                   /                    \
                 YES                     NO
                 /                        \
        立即继续下一轮采样              本周期结束，让出 CPU
      (快速回收雪崩过期键)             (严格保障主循环低延迟)
```

> **为什么是 `timerfd` 而不是 `SIGALRM` 或手动计算 `epoll_wait` 超时？**  
> `timerfd` 完美遵循 Linux“一切皆文件”哲学：无异步信号安全（Async-Signal-Safe）陷阱，与 TCP Socket 同等纳入 `epoll`
> 事件统一调度，且内核自动处理周期漂移。

---

## 4. 崩溃安全 Write-Ahead Log（WAL）持久化引擎

内存数据断电即失。为了在宕机、掉电或进程被 `kill -9` 后仍能完整恢复状态，`craft-kv` 设计了自带 **CRC32 帧校验** 与
**原子压缩** 的二进制追加日志（WAL）。

### 4.1 二进制帧格式（Little-Endian, 21 字节定长头）

每一条写操作（`SET` / `DEL` / `EXPIRE`）都会编码为自描述的二进制帧追加到 WAL 文件尾部：

```
 Offset:   0        4      5          9          13              21               21+key_len
         +----------+------+----------+----------+---------------+----------------+----------------+
         |  crc32   |  op  | key_len  | val_len  | expire_at_ms  |   key bytes    |   val bytes    |
         | (uint32) | (u8) | (uint32) | (uint32) |   (int64)     | (key_len B)    |  (val_len B)   |
         +----------+------+----------+----------+---------------+----------------+----------------+
                    |<------------------ CRC32 (IEEE 802.3) 覆盖校验区间 -------------------------->|
```

- **`op`**：`enum KvWalOp : uint8_t` —— `KV_WAL_OP_SET = 1` 或 `KV_WAL_OP_DEL = 2`。
- **端序与对齐安全**：所有整数字段均按显式 Little-Endian 逐字节编码/解码，彻底消除不同架构端序差异、结构体填充空洞（Padding）及未对齐访问未定义行为。
- **TTL 持久化语义**：`EXPIRE key seconds` 转换为绝对过期时间戳后以 `KV_WAL_OP_SET` 记录当前值与新的 `expire_at_ms`
  。重放时若发现 `expire_at_ms > 0 && expire_at_ms <= now_ms`，则不仅跳过写入，还会清除日志中该键更早的历史版本，确保状态机完全幂等。

### 4.2 三档 `fsync` 刷盘策略权衡

调用 `write()` 仅仅是将字节从用户态拷贝至内核 **Page Cache**，并不保证已落盘。`craft-kv` 通过 `--fsync`
（区分大小写，传小写值）提供三种持久化强弱档位：

| `--fsync` 参数（对应枚举）                  | 内核系统调用行为                                                 |         吞吐量         |           断电最多丢数据量           | 适用场景                       |
|:--------------------------------------------|:-----------------------------------------------------------------|:----------------------:|:------------------------------------:|:-------------------------------|
| **`always`**（`KV_FSYNC_ALWAYS`）           | 每次写命令后立即 `fdatasync(fd)`                                 | 低（受磁盘 IOPS 制约） |          **0 条**（强一致）          | 金融账本、元数据注册中心       |
| **`everysec`**（`KV_FSYNC_EVERYSEC`，默认） | `write()` 写入 Page Cache，`timerfd` 每 1 秒执行 `fdatasync(fd)` |        **极高**        |              **≤ 1 秒**              | 绝大多数生产业务（Redis 默认） |
| **`no`**（`KV_FSYNC_NO`）                   | 仅调用 `write()`，完全由 Linux 内核 `pdflush` 后台回写           |          最高          | 取决于内核脏页回写周期（可达数十秒） | 可容忍丢失的准实时缓存         |

> **为什么优先使用 `fdatasync()` 而非 `fsync()`？**  
> `fsync()` 除了刷新文件数据块，还会强制刷新文件的全部 inode 元数据（如 `atime`/`mtime`），在 ext4/XFS 上常导致额外一次随机磁盘
> I/O；而 `fdatasync()` 仅在文件大小增长（追加写必要元数据）时才刷元数据，吞吐更高。

### 4.3 尾部撕裂（Torn Write）容错与自动截断恢复

如果在 `write()` 写入一条 4 KB 记录中途机器突然掉电，磁盘上可能只残留下 17 字节不完整头或半截 Payload。`kv_wal_replay()`
在启动恢复时执行严格状态机：

1. 记录上一条合法记录的结束偏移量 `last_good_offset = 0`。
2. 尝试读取 21 字节帧头：
    - 读到 `0` 字节：正常到达 EOF，回放完成。
    - 读到 `1..20` 字节：判定为 **头部撕裂**，跳出循环。
3. 校验 `op` 合法性及 `key_len <= KV_MAX_KEY_LEN`、`val_len <= KV_MAX_VAL_LEN`，防止恶意或损坏长度导致 OOM。
4. 读取 `key_len + val_len` 载荷，若提前遇到 EOF：判定为 **载荷撕裂**，跳出循环。
5. 重新计算 IEEE 802.3 CRC32 并与帧头 `crc32` 比对；若不匹配：判定为 **数据位翻转或半落盘损坏**，跳出循环。
6. 校验通过后回放至 `kv_dict_t`，推进 `last_good_offset`。
7. 若因撕裂提前中止，执行 **`ftruncate(wal->fd, last_good_offset)`** 将受损尾部精准裁切，再 `lseek` 至 `last_good_offset`
   ，确保后续追加写入无缝衔接、绝不污染日志流！

### 4.4 WAL 压缩重写（`BGREWRITE`）与 Linux COW 快照原理

随着对同一 Key 反复执行 `SET` 与 `DEL`，WAL 文件会无限膨胀，拖慢重启恢复速度。 **WAL 压缩（Compaction）**
仅需把当前内存中存活且未过期的最终状态导出为一份全新的最小化 WAL。

#### 崩溃安全原子替换四步曲（`kv_wal_compact`）

```
  1. open("craft-kv.wal.tmp.<pid>", O_CREAT|O_TRUNC)  -->  遍历 kv_dict 写出所有存活 Key
  2. fsync(tmp_fd) + close(tmp_fd)                     -->  确保临时文件数据 100% 落盘
  3. rename("craft-kv.wal.tmp.<pid>", "craft-kv.wal")  -->  POSIX 原子目录项替换（要么旧完整，要么新完整）
  4. fsync(parent_dir_fd)                              -->  确保目录项变更本身持久化，防止掉电回滚
```

#### 大数据量下的 `fork()` Copy-on-Write (COW) 后台重写演进

当数据集增长至数十 GB 时，主线程同步导出全量快照会阻塞事件循环。生产级演进方案是利用 Linux 内核虚拟内存的
**写时复制（Copy-on-Write）** 机制（衔接阶段三与阶段四）：

```
  Parent (服务在线请求)                      Child (fork() 出的快照子进程)
  +---------------------------+              +---------------------------+
  | 页表项 PTE (标记为只读)    |              | 页表项 PTE (共享同一物理页) |
  +-------------+-------------+              +-------------+-------------+
                |                                          |
                +-------------------+----------------------+
                                    v
                       [ 物理内存页 (kv_dict 数据) ]
```

1. 主进程调用 `fork()`：内核 **仅复制页表**（不拷贝实际物理内存），并将父子双方页表项标记为只读（Read-Only）。
2. 子进程安安静静地遍历 `kv_dict`，将时间点快照写入临时 WAL 并 `fsync()`，完全不干扰主进程响应网络请求。
3. 期间主进程若收到新写请求触发 **缺页异常（Page Fault）**，内核仅复制被修改的那单个 4 KB
   物理页（COW），同时主进程将新写命令额外缓存到一份增量重写缓冲（Rewrite Buffer）中。
4. 子进程退出（`SIGCHLD` / `waitpid(WNOHANG)`）后，主进程将增量重写缓冲追加至临时 WAL，再执行 `fsync()` + 原子 `rename()`
   完成无缝切换。

```c
// Modern C23 后台 COW 重写骨架示意
[[nodiscard]] enum KvStatus kv_wal_bgrewrite_cow_sketch(const kv_dict_t *dict, const char *tmp_path) {
    auto pid = fork();
    if (pid < 0) {
        return KV_ERR_IO;
    }
    if (pid == 0) {
        // 子进程：独立地址空间快照视图，写出临时 WAL 后直接 _exit(0)
        // 注意：子进程严禁刷写父进程 stdio 缓冲，务必使用 _exit() 退出！
        auto rc = write_snapshot_to_file(dict, tmp_path);
        _exit(rc == KV_OK ? 0 : 1);
    }
    // 父进程立即返回事件循环继续处理客户端请求，同时开启增量缓冲并异步回收 pid
    return KV_OK;
}
```

> **工程落地点拨**：在 `projects/craft-kv/` 的教学核心版中，`kv_wal_compact()` 直接实现了 **四步崩溃安全原子替换**
> （临时文件写出 + `fsync` + 原子 `rename` + 父目录 `fsync`），无并发竞态且单元测试可确定性验证；而在大数据量场景下，只需外挂上述
> `fork()` + Rewrite Buffer 状态机即可平滑升级为完全非阻塞的异步 `BGREWRITE`。

---

## 5. 小结与实践指引

阅读完本周文档后，建议立即对照阅读以下源码文件，逐行印证理论细节：

- 公共常量与状态码：[projects/craft-kv/include/kv_common.h](../../projects/craft-kv/include/kv_common.h)
- 渐进式 Rehash 与双策略
  TTL：[projects/craft-kv/include/kv_dict.h](../../projects/craft-kv/include/kv_dict.h)、[projects/craft-kv/src/kv_dict.c](../../projects/craft-kv/src/kv_dict.c)
- CRC32 校验 WAL
  与原子压缩：[projects/craft-kv/include/kv_wal.h](../../projects/craft-kv/include/kv_wal.h)、[projects/craft-kv/src/kv_wal.c](../../projects/craft-kv/src/kv_wal.c)

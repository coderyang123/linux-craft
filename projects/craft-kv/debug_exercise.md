# 阶段九实战排错演练：`craft-kv` WAL 损坏、协议安全、复制异常与压缩延迟

> **实验目标**：围绕 `projects/craft-kv` 单节点 RESP2 内存 KV 引擎，亲手完成 4 个核心故障诊断实验——（1）区分 **WAL 文件中间损坏（
> `KV_ERR_CORRUPT`）** 与 **EOF 尾部撕裂截断（torn tail）**，（2）观测 **RESP2 线协议与 CRLF 注入清洗**，（3）验证 **主从同步、过期键转
> `DEL` 与 `-ERR` 握手拒绝**，以及（4）诊断 **同步 `BGREWRITE` 引发的事件循环延迟尖峰**。

---

## 实验前置准备：构建与通过集成测试

在仓库根目录执行（默认启用 `stage09_craft_kv_test` 与 `stage09_craft_kv_integration_test`）：

```bash
cmake -B build -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo
cmake --build build --target craft-kv-server craft-kv-cli test_craft_kv test_craft_kv_integration -j
ctest --test-dir build -R stage09_craft_kv --output-on-failure -V
```

准备独立实验目录（避免污染工作区）：

```bash
mkdir -p /tmp/craft_kv_debug
```

---

## 实验 1：WAL 文件中间损坏（`KV_ERR_CORRUPT`）vs EOF 尾部撕裂截断

### 故障原理

`craft-kv` 的二进制 WAL 每条记录以 **21 字节 Little-Endian 帧头**（`crc32` 4B + `op` 1B + `key_len` 4B + `val_len` 4B +
`expire_at_ms` 8B）开头。重启回放 `kv_wal_replay()` 严格区分两类磁盘故障：

- **EOF 尾部撕裂（Torn Tail）**：仅文件**最末尾**一条记录被截短或校验失败（`record_end == file_size` 或读头/读载荷提前遇到
  EOF）——安全调用 `ftruncate(wal->fd, last_good_offset)` 裁掉残尾并继续运行。
- **文件中间损坏（Mid-file Corruption）**：损坏记录之后**仍有字节**（`record_end < file_size`），或帧头 `op`/长度字段本身非法——立刻返回
  **`KV_ERR_CORRUPT`** 并拒绝启动，**绝不静默截断抹除其后所有有效数据**！

### 演练步骤

1. 启动服务端写入 3 条数据后优雅停机，生成干净的 WAL：
   ```bash
   ./build/bin/craft-kv-server --port 16379 --wal /tmp/craft_kv_debug/t.wal --fsync always &
   SRV_PID=$!
   sleep 0.3
   ./build/bin/craft-kv-cli --port 16379 SET k1 val_one
   ./build/bin/craft-kv-cli --port 16379 SET k2 val_two
   ./build/bin/craft-kv-cli --port 16379 SET k3 val_three
   kill -TERM "$SRV_PID" && wait "$SRV_PID"
   cp /tmp/craft_kv_debug/t.wal /tmp/craft_kv_debug/tail.wal
   cp /tmp/craft_kv_debug/t.wal /tmp/craft_kv_debug/mid.wal
   ```

2. **场景 A：模拟 EOF 尾部撕裂（追加 5 字节垃圾头模拟半写入）**：
   ```bash
   printf '\xde\xad\xbe\xef\x01' >> /tmp/craft_kv_debug/tail.wal
   ./build/bin/craft-kv-server --port 16379 --wal /tmp/craft_kv_debug/tail.wal --fsync always &
   SRV_PID=$!
   sleep 0.3
   ./build/bin/craft-kv-cli --port 16379 DBSIZE   # 预期: (integer) 3（受损尾部已被自动截断）
   ./build/bin/craft-kv-cli --port 16379 GET k3   # 预期: "val_three"
   kill -TERM "$SRV_PID" && wait "$SRV_PID"
   ```

3. **场景 B：模拟文件中间损坏（翻转第 1 条记录载荷中的 1 个字节）**：
   ```bash
   python3 -c '
   p = "/tmp/craft_kv_debug/mid.wal"
   data = bytearray(open(p, "rb").read())
   # 第 1 条记录帧头长 21 字节，翻转第 22 字节（k1 的载荷）
   data[22] ^= 0xFF
   open(p, "wb").write(data)
   '
   ./build/bin/craft-kv-server --port 16379 --wal /tmp/craft_kv_debug/mid.wal --fsync always
   echo "exit_code=$?"
   ```
   **预期现象**：服务端拒绝启动（非零退出码），不会像旧式实现那样静默截断丢掉 `k2`、`k3`！对比
   `stat -c %s /tmp/craft_kv_debug/mid.wal` 与原 `t.wal`，文件字节数未被破坏性裁切。

---

## 实验 2：RESP2 线协议直连检视与 CRLF 注入清洗验证

### 场景模拟

RESP2 使用 `\r\n` 分隔协议帧。如果服务端把客户端输入的 `\r\n` 原样拼入 `-ERR ...` 错误响应，就会让响应提前闭合，把后续字符伪造成第二条
RESP2 帧（**CRLF 协议注入**）。`craft-kv` 在 `kv_resp_write_error()` 与未知命令错误拼接处将 `\r`/`\n`/`\0` 统一替换为空格
`' '`。

### 演练步骤

1. 启动空 WAL 服务端并直连发送含 `\r\n` 的未知命令、Inline 引号转义及二进制值：
   ```bash
   ./build/bin/craft-kv-server --port 16379 --wal /tmp/craft_kv_debug/proto.wal --fsync everysec &
   SRV_PID=$!
   sleep 0.3

   python3 -c '
   import socket
   s = socket.create_connection(("127.0.0.1", 16379))
   # 1. 发送命令名内嵌 CRLF 的 RESP2 数组（企图伪造 +OK 帧）
   bad = b"BAD\r\n+FAKEOK"
   pkt = b"*1\r\n$" + str(len(bad)).encode() + b"\r\n" + bad + b"\r\n"
   # 2. 发送正常 PING 作为哨兵帧，验证没有多出伪造帧
   pkt += b"*1\r\n$4\r\nPING\r\n"
   s.sendall(pkt)
   s.shutdown(socket.SHUT_WR)  # 顺便验证半关闭下仍排空所有流水线响应
   chunks = []
   while (b := s.recv(4096)):
       chunks.append(b)
   print(repr(b"".join(chunks)))
   s.close()
   '
   ```
   **预期输出**：只返回 **2 个**完整 RESP2 帧——第 1 帧为单行 `-ERR unknown command 'BAD  +FAKEOK'\r\n`（内嵌 `\r\n`
   已被清洗为空格！），第 2 帧为 `+PONG\r\n`，绝无伪造的 `+FAKEOK` 独立帧！

2. 观察 `craft-kv-cli` 对 Inline 引号与二进制字节 `\xNN` 的处理：
   ```bash
   python3 -c '
   import socket
   s = socket.create_connection(("127.0.0.1", 16379))
   s.sendall(b"*3\r\n$3\r\nSET\r\n$3\r\nbin\r\n$4\r\n\x00a\xff\n\r\n")
   print(s.recv(128))
   s.close()
   '
   ./build/bin/craft-kv-cli --port 16379 GET bin   # 预期输出包含 \x00a\xff\x0a 转义
   kill -TERM "$SRV_PID" && wait "$SRV_PID"
   ```

---

## 实验 3：主从同步、已过期键转 `DEL` 与 `-ERR` 握手拒绝

### 演练步骤

1. **验证 `+FULLRESYNC` 清空旧键与 `READONLY` 写保护**：
   ```bash
   ./build/bin/craft-kv-server --port 16379 --wal /tmp/craft_kv_debug/m.wal &
   MASTER_PID=$!
   ./build/bin/craft-kv-server --port 16380 --wal /tmp/craft_kv_debug/r.wal &
   REPLICA_PID=$!
   sleep 0.3

   # 先在未来从节点写入一个旧脏键
   ./build/bin/craft-kv-cli --port 16380 SET stale_only "must_be_cleared"
   # 再在主节点写入有效键和短 TTL 键
   ./build/bin/craft-kv-cli --port 16379 SET master_key "hello"
   ./build/bin/craft-kv-cli --port 16379 SET temp_key "ephemeral" PX 2000

   # 执行挂载同步（支持 IPv4 与 IPv6 [::1]:16379）
   ./build/bin/craft-kv-cli --port 16380 REPLICAOF 127.0.0.1 16379
   sleep 0.5
   ./build/bin/craft-kv-cli --port 16380 GET stale_only    # 预期: (nil)（+FULLRESYNC 已清空旧数据！）
   ./build/bin/craft-kv-cli --port 16380 GET master_key    # 预期: "hello"
   ./build/bin/craft-kv-cli --port 16380 SET blocked "1"   # 预期: (error) READONLY ...
   ```

2. **验证 mock 主节点返回 `-ERR` 时拒绝握手（运行集成测试查看源码用例）**：
   ```bash
   ctest --test-dir build -R stage09_craft_kv_integration_test --output-on-failure -V
   ```
   关注 `test_mock_master_err_rejects_handshake` 与 `test_replication_sync_and_ttl` 的通过记录，并在
   `projects/craft-kv/src/kv_server.c` 中查看：
    - `handle_master_read()` 强制 32 MiB 输入上限、拒收 `-ERR` 与非 `+FULLRESYNC` 行、失败后触发 `200 ms ~ 5'000 ms`
      指数退避重连；
    - `kv_server_encode_set_command()` 对已过期键（`expire_at_ms <= now`）编码为 `DEL` 而非永久 3 参数 `SET`。

3. 停掉本实验服务端：
   ```bash
   kill -TERM "$REPLICA_PID" "$MASTER_PID" && wait "$REPLICA_PID" "$MASTER_PID"
   ```

---

## 实验 4：诊断同步 `BGREWRITE` 引发的事件循环延迟尖峰

### 故障原理

`craft-kv` 当前版本的 `BGREWRITE` 是**同步原子压缩（synchronous atomic compaction）**：主线程在 `epoll` 事件循环内直接执行
`mkostemp` (`0600`) -> 写出全量存活键 -> `fsync(tmp_fd)` -> `rename()` -> `fsync(dir_fd)` -> 重开并重新 `flock()`
。在键数量较多时，这段 I/O 会直接暂停事件循环，造成可观测的请求尾延迟尖峰。

### 演练步骤

1. 启动新实例并灌入 `50'000` 个键（可用内置 `--bench` 写入）：
   ```bash
   ./build/bin/craft-kv-server --port 16379 --wal /tmp/craft_kv_debug/bg.wal --fsync everysec &
   SRV_PID=$!
   sleep 0.3
   ./build/bin/craft-kv-cli --port 16379 --bench 50000 --pipeline 32
   ls -lh /tmp/craft_kv_debug/bg.wal
   ```

2. 重复覆盖部分键使 WAL 膨胀，随后触发 `BGREWRITE` 并同时观测服务端 stderr 日志与单次命令墙钟耗时：
   ```bash
   python3 -c '
   import socket, time
   s = socket.create_connection(("127.0.0.1", 16379))
   t0 = time.perf_counter()
   s.sendall(b"*1\r\n$9\r\nBGREWRITE\r\n")
   resp = s.recv(128)
   dt_ms = (time.perf_counter() - t0) * 1000.0
   print(f"BGREWRITE reply={resp!r} elapsed={dt_ms:.2f} ms")
   s.close()
   '
   ls -lh /tmp/craft_kv_debug/bg.wal
   ```
   **观察要点**：
    - 服务端 stderr 打印：
      `[craft-kv] INFO: BGREWRITE running synchronous atomic WAL compaction (event loop paused briefly)`；
    - `elapsed` 直接反映了单线程事件循环被暂停的真实毫秒数（若此时有其他客户端并发发 `PING`，会被阻塞到压缩完成！）；
    - WAL 体积显著缩小，且未残留 `.tmp` 临时文件（若在 `rename()` 成功后重开 WAL 失败，`wal->fd` 会被置为 `-1`，阻止继续向已被替换的旧
      inode 写入）。

3. 优雅停止服务端：
   ```bash
   kill -TERM "$SRV_PID" && wait "$SRV_PID"
   ```

---

## 课后深度思考与自测

1. 为什么 `kv_wal_replay()` 遇到**文件中间** CRC32 校验失败时必须返回 `KV_ERR_CORRUPT`，而不能一律像末尾撕裂一样执行
   `ftruncate()`？

   <details><summary>参考提示 / 答案</summary>

   EOF 末尾单条记录不完整通常来自掉电时的半写入（Torn Write），其后没有任何已提交记录，裁掉残尾不会丢失任何先前完整提交的数据。但文件中间损坏意味着损坏点
   **之后仍存在可能完全合法的后续记录**；如果此时盲目 `ftruncate()`，就会把损坏点之后的全部历史数据静默抹除，造成灾难性的不可逆数据丢失。因此必须返回
   `KV_ERR_CORRUPT` 交由运维人工介入核查。

   </details>

2. `kv_server.c` 对 `SET`/`DEL`/`EXPIRE` 采用了 **WAL-first** 写入顺序。如果改成先更新 `dict`、再追加 WAL，当
   `kv_wal_append_*()` 因磁盘满（`ENOSPC`）失败时会产生什么一致性问题？

   <details><summary>参考提示 / 答案</summary>

   会出现严重的**内存与磁盘脑裂**：客户端虽然收到了磁盘写失败错误（或后续重启），但内存中 `dict`
   已经被修改、甚至已广播给从节点！主节点存活期间客户端能读到“幽灵写入”，一旦主节点重启回放 WAL，该键却神秘消失。采用
   WAL-first（并在部分写入失败时用 `pre_offset` `ftruncate` 回滚）能保证持久化失败时内存与副本均不被污染。

   </details>

3. 为什么 `kv_server_encode_set_command()` 在发现某个键已过期（`expire_at_ms <= now`）时，必须编码成 `DEL <key>`，而不是省略
   `PX` 参数？

   <details><summary>参考提示 / 答案</summary>

   若直接省略 `PX` 参数，该键就会被编码成普通的 3 参数 `SET <key> <val>`，在从节点上反而“复活”成为一个
   **永不过期（immortal）的键**，造成主从数据永久不一致！发送 `DEL <key>` 可确保从节点同步删除该键。

   </details>

4. 为什么 `kv_wal_compact()` 在 `rename()` 成功替换 `wal->path` 后，若紧接着重新 `open()` + `flock()` 新文件失败，必须关闭旧
   `wal->fd` 并将其置为 `-1`？

   <details><summary>参考提示 / 答案</summary>

   `rename()` 完成后，目录项 `wal->path` 已经指向**新 inode**，原来的 `wal->fd` 仍指向被替换掉的**无名旧 inode**。如果保留旧
   `wal->fd` 继续接受后续写命令，新数据会悄无声息地写进磁盘上一个不可见、重启时根本不会被读取的孤立文件里，导致后续所有写入全部丢失。置
   `wal->fd = -1` 强制后续 WAL 写入显式报错（fail-closed）。

   </details>

---

## 实验清理

所有演练完成后，清理临时文件与目录（并确认没有遗留的 `craft-kv-server` 进程）：

```bash
pgrep -a craft-kv-server || echo "No stray craft-kv-server processes."
rm -rf /tmp/craft_kv_debug
```

# 工业级 Linux 系统性能调优报告模板

> **适用场景**：用于阶段八 `perf_arena` 性能调优实验归档，及阶段九 `craft-kv` 压测与性能评审。  
> **填写原则**：所有结论必须以可复现的实测数据（墙钟时间、吞吐、PMU 硬件计数器、火焰图占比、`strace`/`bpftrace` 分布）为支撑，拒绝主观臆测。

---

## 1. 报告元信息与基准环境

| 项目                    | 填写内容                                                                            |
|:------------------------|:------------------------------------------------------------------------------------|
| **调优目标系统 / 模块** | 例：`lab08_daemon_perf` / `perf_arena`（或 `craft-kv` 存储引擎）                    |
| **负责人与日期**        | `<姓名>` / `YYYY-MM-DD`                                                             |
| **Git Commit Hash**     | `<git rev-parse --short HEAD>`                                                      |
| **CPU 型号与核心拓扑**  | `<lscpu: 型号 / 物理核 / 逻辑核 / L1d / L2 / L3 容量>`                              |
| **物理内存与操作系统**  | `<RAM 容量>` / `Ubuntu 24.04 LTS` / `<uname -r>`                                    |
| **编译器与构建参数**    | `<gcc-14 --version>` / `-std=c23 -O2 -g -fno-omit-frame-pointer` (`RelWithDebInfo`) |
| **复现命令**            | `./build/bin/perf_arena --mode=compare --bench=all`                                 |

---

## 2. 基线性能指标（USE + RED 视角）

### 2.1 业务侧指标（RED Method）

| 指标项                         |          基线值 (Naive)           |  目标 SLO  | 观测手段                       |
|:-------------------------------|:---------------------------------:|:----------:|:-------------------------------|
| **吞吐量 (Rate)**              | `<如 0.42 GiB/s 或 45.2 M ops/s>` | `<目标值>` | `perf_arena` / 压测工具        |
| **错误率 (Errors)**            |        `0%`（校验和一致）         |    `0%`    | Checksum / 日志                |
| **平均 / P99 耗时 (Duration)** |         `<如 485.30 ms>`          | `<目标值>` | `CLOCK_MONOTONIC` / `bpftrace` |

### 2.2 基础设施资源画像（USE Method）

| 资源维度           | Utilization（利用率）       | Saturation（饱和度） | Errors（错误） | 初步瓶颈判断                        |
|:-------------------|:----------------------------|:---------------------|:---------------|:------------------------------------|
| **CPU**            | `<如 400% (4 核跑满)>`      | `<vmstat r 列>`      | `0`            | `<Memory-Bound / Cache Contention>` |
| **Memory**         | `<RSS / MemAvailable>`      | `<Swap si/so = 0>`   | `0`            | `<带宽受限 / L1d 击穿>`             |
| **Disk / Syscall** | `<%util / %sys 内核态占比>` | `<I/O 队列>`         | `0`            | `<sys CPU 占比异常偏高>`            |

---

## 3. 硬件 PMU 计数器采集（`perf stat`）

> 采集命令参考（权限受限时建议 `sudo sysctl -w kernel.perf_event_paranoid=1`，仅需内核符号时临时设为 `-1` 并在采集后恢复）：
>
> `perf stat -e cycles,instructions,cache-references,cache-misses,L1-dcache-loads,L1-dcache-load-misses,branch-misses,context-switches -- ./build/bin/perf_arena --mode=<naive|optimized> --bench=<target>`

| PMU 硬件事件                   | Naive 基线值 | Optimized 优化值 |   变化幅度   | 底层微架构归因                            |
|:-------------------------------|:------------:|:----------------:|:------------:|:------------------------------------------|
| **Cycles（时钟周期）**         |   `<填入>`   |     `<填入>`     | `<如 -88%>`  | 流水线停顿显著消除                        |
| **Instructions（退役指令）**   |   `<填入>`   |     `<填入>`     |   `<填入>`   | 指令数相近但执行效率倍增                  |
| **IPC (`insn per cycle`)**     | `<如 0.41>`  |   `<如 2.85>`    | `<如 +595%>` | 由 Memory-Bound 转为 Compute/Stream-Bound |
| **L1-dcache-load-misses (%)**  | `<如 42.3%>` |   `<如 1.2%>`    |   `<填入>`   | 行优先分块命中硬件空间预取器              |
| **LLC / cache-misses (%)**     | `<如 68.5%>` |   `<如 3.4%>`    |   `<填入>`   | 消除跨核 MESI RFO 缓存行失效风暴          |
| **branch-misses (%)**          |   `<填入>`   |     `<填入>`     |   `<填入>`   | —                                         |
| **context-switches**           |   `<填入>`   |     `<填入>`     |   `<填入>`   | —                                         |
| **Syscall 次数 (`strace -c`)** |  `262,144`   |       `4`        |  `-99.998%`  | 64 KiB 用户态缓冲消除 99.998% 内核陷入    |

---

## 4. 火焰图与热点路径定位

### 4.1 CPU 火焰图关键发现（`perf record` + `FlameGraph`）

- **采样参数**：`perf record -F 99 -g --call-graph fp`（`perf_arena` 已启用 `-fno-omit-frame-pointer`；无法重编的第三方库可改用
  `--call-graph dwarf`）
- **火焰图归档路径**：`<如 labs/lab08_daemon_perf/perf_artifacts_.../perf_naive_cache_flamegraph.svg>`
- **Top 3 宽平顶（Plateau）热点函数**：
    1. `<函数名 1>` — 占总采样 `<XX.X%>`：根因 `<如列优先步长 16 KiB 触发 L1d & TLB 抖动>`
    2. `<函数名 2>` — 占总采样 `<XX.X%>`：根因 `<如 4 线程写入同一 64B 缓存行引发伪共享>`
    3. `<函数名 3>` — 占总采样 `<XX.X%>`：根因 `<如 1 字节 write 陷入内核 VFS 路径>`

### 4.2 延迟直方图 / `strace` 证据摘录

```text
<在此粘贴 perf stat / strace -c / bpftrace hist() 关键原始输出片段>
```

---

## 5. 优化方案与核心代码 Diff

### 5.1 优化项 A：缓存局部性重构（列优先 -> 行优先 64x64 分块）

- **根因**：2048x2048 `uint64_t` 矩阵每行 16 KiB，列优先访问每次跳跃 256 个缓存行。
- **改动**：按 `MATRIX_TILE = 64` 分块并在块内行优先顺序遍历，完全释放 CPU 空间预取器。

### 5.2 优化项 B：消除多核缓存行伪共享（C23 `alignas(64)` 独占对齐）

```diff
 typedef struct {
-    _Atomic uint64_t count;
-} naive_counter_t;
+    alignas(64) _Atomic uint64_t count;
+} padded_counter_t;
+static_assert(alignof(padded_counter_t) == 64);
+static_assert(sizeof(padded_counter_t) == 64);
```

### 5.3 优化项 C：系统调用批量缓冲合并（1 B -> 64 KiB）

- **改动**：使用 64 KiB 用户态缓冲区批量调用 `write()`，将 262,144 次内核上下文切换压缩为 4 次。

---

## 6. 优化前后量化对比与回归验证

| 基准测试项                         | Naive 耗时 (ms) | Optimized 耗时 (ms) | 吞吐提升 | 加速比 (Speedup) | 校验和一致性 (Checksum) |
|:-----------------------------------|:---------------:|:-------------------:|:--------:|:----------------:|:-----------------------:|
| **1. Cache Locality (32 MiB x 4)** |    `<填入>`     |      `<填入>`       | `<填入>` | **`<如 15.4x>`** |          `OK`           |
| **2. False Sharing (4T x 80M)**    |    `<填入>`     |      `<填入>`       | `<填入>` | **`<如 12.8x>`** |          `OK`           |
| **3. Syscall Overhead (256 KiB)**  |    `<填入>`     |      `<填入>`       | `<填入>` | **`<如 8500x>`** |          `OK`           |

- **正确性验证**：
    - [ ] 所有单测通过（`ctest --test-dir build -R lab08_daemon_test --output-on-failure`）
    - [ ] ASan + UBSan 零报错（顶层配置 `-DCRAFT_ENABLE_ASAN=ON`，即 `-fsanitize=address,undefined`）
    - [ ] TSan 多线程零 Data Race（顶层配置 `-DCRAFT_ENABLE_TSAN=ON`，即 `-fsanitize=thread`）

---

## 7. 权衡、风险与上线结论

- **空间换时间权衡**：`alignas(64)` 将每个线程计数器从 8 B 增至 64 B（4 线程仅额外消耗 224 字节），换取 >5x~20x
  并发吞吐，性价比极高；64 KiB I/O 缓冲区对内存占用微乎其微。
- **可移植性核查**：x86-64 与多数 ARM64 服务器缓存行均为 64 字节（Apple Silicon / 部分高阶服务器可达 128 字节，生产框架可通过
  `sysconf(_SC_LEVEL1_DCACHE_LINESIZE)` 做运行时核验）。
- **上线结论**：`[通过 / 有条件通过 / 回滚]` — 建议合入主干并固化为 CI 性能回归基线。

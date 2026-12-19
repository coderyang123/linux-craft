# 阶段五（第二十周）：`lab05_threadpool` 源码精讲、TSan 验证与性能调优指南

> **模块目标**：贯通阶段五全部理论知识，逐模块导读纯 Modern C23 工作窃取线程池 `labs/lab05_threadpool` 的完整实现，掌握
> ThreadSanitizer (`-fsanitize=thread`)、AddressSanitizer + UBSan 联合验证流水线，以及基于 `perf` 的多核并发性能诊断与调优方法论。

---

## 1. 工程结构与模块职责总览

```
labs/lab05_threadpool/
├── CMakeLists.txt           # 静态库 craft_threadpool (链接 Threads::Threads) + test_threadpool
├── include/
│   ├── deque.h              # Chase-Lev 无锁工作窃取双端队列类型定义与静态断言
│   └── threadpool.h         # 对外不透明句柄 (craft_threadpool_t / craft_future_t) 与 API
├── src/
│   ├── deque.c              # push_bottom / pop_bottom / steal_top 内存序核心实现
│   └── threadpool.c         # 调度循环、全局队列回退、Dekker 休眠唤醒、Future 引用计数与停机
├── tests/
│   └── test_threadpool.c    # 11 组覆盖正确性、堆载荷可见性、并发窃取、TLS 隔离与停机竞态的自动化测试
└── debug_exercise.md        # 3 项动手排错与压测实验（TSan / GDB 死锁 / 伪共享）
```

---

## 2. 核心代码链路走读

### 2.1 `include/deque.h` & `src/deque.c`：无锁双端队列基石

1. **编译期布局自检**：使用六条单参数 `static_assert`（两条容量约束 + 四条结构体布局断言）强制验证容量为 2 的幂次且 `>= 2`、
   整体 64 字节对齐，以及 `top`、`bottom`、`buffer` 三者严格处于不同缓存行，从根源杜绝因结构体调整悄然引入伪共享。
2. **空队列零栅栏快路径**：`ws_deque_pop_bottom()` 在修改 `bottom` 之前先做一次 `relaxed` 检查
   `if (b <= t_hint) return false;`，避免工作线程在轮询空队列时白白触发昂贵的 `seq_cst` 全内存栅栏，并确保 `bottom` 永不为负。
3. **严格三态窃取返回值**：`enum ws_steal_status : uint8_t` 明确区分 `WS_STEAL_EMPTY`（队列真为空，立刻切下一个受害者）与
   `WS_STEAL_ABORT`（CAS 竞争失败，说明目标队列有活可偷，允许再次尝试），显著提升高并发窃取成功率。

### 2.2 `include/threadpool.h` & `src/threadpool.c`：调度与生命周期引擎

1. **不透明封装（Opaque Pointer）**：头文件中仅前向声明 `craft_threadpool_t` 与 `craft_future_t`，将 `pthread_mutex_t`、
   `ws_deque_t` 等内部细节彻底隐藏在 `.c` 文件中，实现零 ABI 泄露且保持公开头文件 100% 纯 ISO C23。
2. **双字段 TLS 防多池串扰**：不仅记录 `tls_worker_id`，还记录 `tls_worker_pool`。当进程内同时存在多个线程池实例时，只有
   `tls_worker_pool == tp && tls_worker_id >= 0` 的线程才会直接推入目标池对应 Worker 的 Chase-Lev 队列，彻底守住“单生产者”不变量！
3. **四级任务获取策略（`acquire_next_task`）**：
    - 第 0 级：每执行 `GLOBAL_POLL_INTERVAL = 61` 次任务，先检查一次全局队列，防止某个 Worker 无限提交子任务导致外部任务饿死。
    - 第 1 级：本地 Chase-Lev 队列 LIFO `ws_deque_pop_bottom()`（零锁、最佳缓存局部性）。
    - 第 2 级：全局 MPMC 回退队列 FIFO `global_queue_pop()`（消化外部请求与本地溢出任务）。
    - 第 3 级：基于每线程独立 `xorshift64` 随机起点的跨核窃取 `try_steal_from_peers()`。
4. **嵌套锁零存在**：全库三类互斥锁（`global_mutex`、`park_mutex`、`future->mutex`）在任意代码路径上**绝不嵌套持有**，且所有任务回调
   `task->fn(task->arg)` 均在**无锁状态**下执行，从结构上根除死锁。
5. **溢出安全与停机门控**：使用 C23 `<stdckdint.h>` 的 `ckd_mul` 防护 Worker 数组分配乘法溢出；提供独立的
   `craft_tp_shutdown()` 并通过
   `active_submitters` Dekker `seq_cst` 门控协调并发 `submit*()` 与停机（调用方仍须保证不在 `craft_tp_destroy()` 释放
   `tp` 后继续提交）；
   `queued_tasks` 在推入任务**前**递增，杜绝并发窃取引发瞬时负计数。

### 2.3 `tests/test_threadpool.c`：11 项全维度验证用例

| 测试用例                                  | 验证目标                                                          | 覆盖关键机制                                         |
|:------------------------------------------|:------------------------------------------------------------------|:-----------------------------------------------------|
| `test_deque_single_thread`                | 边界容量、LIFO 弹出与 FIFO 窃取顺序（使用带魔数与校验和的堆载荷） | `WS_DEQUE_CAPACITY` 满队列拒绝与顺序语义             |
| `test_deque_multi_thief_stress`           | 1 拥有者 + 4 窃取者并发处理堆载荷 `deque_payload_t`               | 验证每个元素**恰好被消费 1 次**且载荷字节完整无竞争  |
| `test_threadpool_parallel_sum`            | 并发提交 `10'000` 个累加任务并校验精确总和                        | 全局队列注入、并发唤醒与 `craft_tp_wait_idle()`      |
| `test_threadpool_futures`                 | `256` 个异步返回值校验 + `64` 个提前销毁 Future 压测              | `craft_future_get()` 同步与引用计数防 UAF/泄漏       |
| `test_threadpool_nested_stealing`         | 父任务在 Worker 内提交 `256` 个子任务，断言被其他线程窃取         | `tls_worker_id` 本地直推 + 跨 Worker 无锁窃取        |
| `test_threadpool_graceful_shutdown`       | 提交 `2'000` 任务后不调 `wait_idle` 直接 `craft_tp_destroy`       | 停机排空全部已受理任务且安全回收所有线程             |
| `test_threadpool_deque_overflow_fallback` | 在 Worker 内提交超过 `1'024` 容量的子任务                         | 验证 Chase-Lev 满队列自动溢出回退到全局 FIFO 队列    |
| `test_threadpool_worker_counts`           | 覆盖多种 Worker 数量边界配置                                      | 线程池初始化、窃取环形索引与销毁回收                 |
| `test_threadpool_tls_isolation`           | 同时创建双线程池实例交叉提交任务                                  | 验证 `tls_worker_pool` + `tls_worker_id` 双字段隔离  |
| `test_threadpool_submit_shutdown_race`    | 多线程并发 `submit*()` 竞态 `craft_tp_shutdown()`                 | 验证 `active_submitters` Dekker `seq_cst` 门控无丢失 |
| `test_future_concurrent_waiters`          | 多线程同时调用同一 `craft_future_get()`                           | 验证 `cond_broadcast` 与原子引用计数协同唤醒无竞态   |

---

## 3. 构建与多维度 Sanitizer 验收流程

### 3.1 标准构建与 CTest 运行

顶层 `CMakeLists.txt` 已默认启用 `labs/lab05_threadpool` 与 `enable_testing()`（产物位于 `build/bin/test_threadpool` 与
`build/lib/libcraft_threadpool.a`），推荐直接在仓库根目录构建：

```bash
# 方式 A：仓库根目录统一构建与测试
cmake -B build -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo
cmake --build build --target test_threadpool -j
ctest --test-dir build -R lab05_threadpool_test --output-on-failure -V

# 方式 B：独立配置并运行 lab05_threadpool
cmake -S labs/lab05_threadpool -B build-lab05 -DCMAKE_BUILD_TYPE=RelWithDebInfo
cmake --build build-lab05 -j
ctest --test-dir build-lab05 --output-on-failure -V
```

### 3.2 ThreadSanitizer (`-fsanitize=thread`) 并发洁净验证（必做！）

TSan 会在每条内存读写与同步原语处插桩维护向量时钟（Vector Clock），能够捕获最隐蔽的数据竞争、锁序违规与悬垂线程访问。顶层
`CMakeLists.txt` 已内置 `-DCRAFT_ENABLE_TSAN=ON` 开关：

```bash
# 使用 GCC 14+ 或 Clang 19+ 构建 TSan 版本（Ubuntu 24.04 默认 gcc 13.3 缺少 <stdckdint.h>；Linux 6.6+/WSL2 建议配合 setarch x86_64 -R 兼容 ASLR）
cmake -B build-tsan -G Ninja -DCMAKE_BUILD_TYPE=Debug -DCRAFT_ENABLE_TSAN=ON
cmake --build build-tsan --target test_threadpool -j
setarch x86_64 -R ctest --test-dir build-tsan -R lab05_threadpool_test --output-on-failure -V
```

> 若采用单实验独立构建，请同时传递编译与链接标志：
>
> `cmake -S labs/lab05_threadpool -B build-lab05-tsan -DCMAKE_C_FLAGS="-fsanitize=thread -O1 -g -fno-omit-frame-pointer" -DCMAKE_EXE_LINKER_FLAGS="-fsanitize=thread"`

**合格标准**：连续循环运行 20 次均输出 `ALL TESTS PASSED` 且 TSan **0 WARNING / 0 ERROR**：

```bash
for i in $(seq 1 20); do
    setarch x86_64 -R ./build-tsan/bin/test_threadpool || exit 1
done
```

### 3.3 AddressSanitizer + UBSan (`-fsanitize=address,undefined`) 内存与对齐验收

注意：TSan 与 ASan 不能同时启用，必须分开构建验证。ASan+UBSan 会严格检验 `aligned_alloc(64, ...)` 的指针 64
字节对齐、堆越界、Use-After-Free 及 LeakSanitizer 零内存泄漏：

```bash
cmake -B build-asan -G Ninja -DCMAKE_BUILD_TYPE=Debug -DCRAFT_ENABLE_ASAN=ON
cmake --build build-asan --target test_threadpool -j
ctest --test-dir build-asan -R lab05_threadpool_test --output-on-failure -V
```

---

## 4. 工程性能观测与调优指南

### 4.1 常见性能陷阱与避坑法则

1. **禁止在 Worker 回调中阻塞等待同池子任务的 Future（Thread-Pool Starvation）**：
    - 若线程池共有 4 个 Worker，4 个父任务同时提交子任务并调用 `craft_future_get()` 死等，全部 4 个 Worker
      都被阻塞在条件变量上，没有任何空余 Worker 执行子任务 -> **线程池饥饿死锁**！
    - **正确解法**：在外部线程聚合 `craft_future_get()`，或采用纯异步回调/扇出后由 `craft_tp_wait_idle()` 汇合；如需支持
      Worker 内嵌 `join`，需在 `craft_future_get` 内引入“协助执行本地/窃取任务”的 Help-Stealing 循环。
2. **任务粒度匹配（Task Granularity）**：
    - 单次 `malloc(sizeof(craft_task_t))` + 调度开销约数百纳秒。若单个任务本身仅做一次整数加法（1 ns），调度开销将完全淹没有效计算。
    - **黄金法则**：将细碎计算按块批处理（例如每 `1'024` 个数组元素打包为 1 个任务，单任务耗时保持在 `10 us ~ 1 ms`
      区间），可使多核加速比逼近物理核心数。
3. **高吞吐内存分配优化方向（衔接阶段四 Slab 内存池）**：
    - 当前实现为清晰演示，每次提交通过 `malloc`/`free` 分配 `craft_task_t`。生产环境中可无缝替换为阶段四打造的
      **Per-Thread Slab / Free-List 对象池**，将任务节点分配延迟降至 ~5 ns 且完全避免 glibc `malloc` 全局 arena 争抢。

### 4.2 使用 `perf` 量化验证缓存命中率与上下文切换

```bash
# 观测缓存未命中率、指令周期比 (IPC) 与上下文切换次数
perf stat -e cycles,instructions,cache-references,cache-misses,L1-dcache-load-misses,context-switches \
  ./build/bin/test_threadpool
```

关注三大健康指标：

- **IPC (`instructions / cycles`)**：计算密集型负载应保持在 `> 1.5`；若远低于 `0.8`，大概率存在伪共享或过度原子自旋。
- **`L1-dcache-load-misses`**：若发生异常飙升，检查是否有热点共享原子计数器未做 `alignas(64)` 隔离。
- **`context-switches`**：在纯计算压测期间应极低（表明任务在无锁快路径流转，几乎未触发 `futex` 休眠与唤醒风暴）。

---

## 5. 阶段五通关检查清单

- [ ] 完整阅读第 16~20 周理论文档，掌握 `clone()`、`futex`、MESI/Store Buffer、6 种内存序与 Chase-Lev 证明。
- [ ] 使用 GCC 14+ 或 Clang 19+（`-std=c23 -Wall -Wextra -pedantic`）零警告编译 `labs/lab05_threadpool`。
- [ ] 通过 TSan（`-fsanitize=thread`）与 ASan+UBSan（`-fsanitize=address,undefined`）全部 11 项测试，零警告、零泄漏。
- [ ] 独立完成 [labs/lab05_threadpool/debug_exercise.md](../../labs/lab05_threadpool/debug_exercise.md) 中的 3 项排错压测实验与
  4 道思考题。

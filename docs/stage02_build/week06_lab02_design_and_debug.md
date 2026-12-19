# 阶段二（第六周）：`lab02_craft_utils` TDD 实战任务书与排错演练

> **这周不再只“看代码”！**
> 你要亲手把第 3~5 周学到的所有知识——指针步长、所有权、安全 `realloc`、溢出检查、`va_copy`、Modern C23 `typeof_unqual`
> 、符号封装、Modern CMake 和 ASan/UBSan——全部落地到 `labs/lab02_craft_utils/src/` 的 5 个真实模块中。

---

## 1. 你的工作流：从红变绿（TDD 节奏）

仓库已经为你准备好了：

- **公共头文件与 API 契约**（不要修改签名）：`labs/lab02_craft_utils/include/craft_utils/{err,str,vec,log,cli}.h`
- **你的留空实现文件（含 `TODO` 提示）**：`labs/lab02_craft_utils/src/{err,str,vec,log,cli}.c`
- **完整单元测试套件**：`labs/lab02_craft_utils/tests/test_utils.c`（支持按模块运行：`err`、`str`、`vec`、`log`、`cli`、`all`）
- **标准参考实现（通关一个模块再 `diff` 复盘，尽量别提前偷看！）**：`solutions/lab02_craft_utils/src/`

### 第一步：先建好 Debug 与 ASan 两套构建目录，亲眼看到初始测试全红

在仓库根目录执行：

```bash
# 常规 Debug 构建
cmake -B build -G Ninja -DCMAKE_BUILD_TYPE=Debug
cmake --build build --target test_craft_utils -j

# ASan + UBSan 体检构建
cmake -B build-asan -G Ninja -DCMAKE_BUILD_TYPE=Debug -DCRAFT_ENABLE_ASAN=ON
cmake --build build-asan --target test_craft_utils -j

# 运行 Milestone 1 测试：骨架编译零警告通过，但测试会精准失败在第一个 assert（预期现象！）
ctest --test-dir build -R lab02_m1_err --output-on-failure -V
```

接下来，按顺序逐个攻克 5 个 Milestone：**读头文件 -> 读任务契约 -> 写代码 -> 跑绿 Debug 测试 -> 跑绿 ASan 测试 -> 对照
`solutions/` 复盘**！

---

## 2. 整体架构与 API 设计先懂再写

```text
                       +-----------------------------+
                       |   test_craft_utils (CTest)  |
                       +--------------+--------------+
                                      │ PUBLIC include (include/craft_utils/*.h)
                                      ▼
+-----------------------------------------------------------------------------+
|                    静态库 Target: craft_utils (.a)                           |
|                                                                             |
|  +-------------+   +-------------+   +--------------+   +----------------+  |
|  |  str.h/.c   |   |  vec.h/.c   |   |   log.h/.c   |   |    cli.h/.c    |  |
|  |  Milestone2 |   |  Milestone3 |   |  Milestone4  |   |   Milestone5   |  |
|  +------+------+   +------+------+   +------+-------+   +--------+-------+  |
|         │                 │                 │                    │          |
|         └─────────────────┴────────┬────────┴────────────────────┘          |
|                                    ▼                                        |
|                         +---------------------+                             |
|                         |     err.h / err.c   |  <-- Milestone 1            |
|                         | enum CraftErr : u8  |                             |
|                         +---------------------+                             |
+-----------------------------------------------------------------------------+
```

**为什么要把 `craft_str_t` / `craft_vec_t` 设计成公开字段的值语义结构体（Value-Type Struct），而不是不透明句柄？**

- 轻量容器高频使用，公开结构体允许调用方直接在栈上 `craft_str_t s = {};` 零成本创建（省去句柄本身的一次 `malloc`）。
- 到了阶段四/五/七的重量级管理器（内存池、线程池、Reactor），我们会切换为 **不透明句柄**（`.h` 里只写
  `typedef struct craft_pool craft_pool_t;`），把结构体字段彻底藏进 `.c` 保护 ABI。

---

## 3. 五大 Milestone 详细规格与实现要点

### Milestone 1：统一错误码（`src/err.c`，预计 10 分钟）

- **阅读头文件**：[include/craft_utils/err.h](../../labs/lab02_craft_utils/include/craft_utils/err.h)
- **要实现的函数**：`const char *craft_err_str(enum CraftErr err)`
- **行为契约**：
    - 按 `err.c` 内注释中的映射返回对应的静态字符串字面量（零堆分配，存放在 `.rodata`）。
    - 务必写 `default:` 分支返回 `"unknown error"`，以防调用方把越界整数强转成 `enum CraftErr`（如 `(enum CraftErr)255`）。
- **验收命令**：
  ```bash
  cmake --build build --target test_craft_utils -j && ctest --test-dir build -R lab02_m1_err --output-on-failure -V
  ```

---

### Milestone 2：动态拥有型字符串（`src/str.c`，预计 1~2 小时）

- **阅读头文件**：[include/craft_utils/str.h](../../labs/lab02_craft_utils/include/craft_utils/str.h)
- **你必须守死的三条核心不变式**：
    1. 若 `s->data == nullptr`，必有 `s->len == 0 && s->cap == 0`（允许直接 `craft_str_t s = {};` 后无需 `init` 就能直接
       `append`）。
    2. 若 `s->data != nullptr`，必有 `s->len < s->cap` 且 `s->data[s->len] == '\0'`（随时 `O(1)` 转为合法 C 字符串）。
    3. 扩容采用 **2 倍几何增长**（初始最小容量 `CRAFT_STR_MIN_CAP = 32`），让连续追加的均摊复杂度保持 $O(1)$。
- **最容易踩坑的 5 个边界条件**：
    1. **防整数溢出统一使用 C23 `<stdckdint.h>`**：
         - `craft_str_reserve(s, min_len)` 计算 `required = min_len + 1`（含 `'\0'`）时，用
           `if (ckd_add(&required, min_len, (size_t)1)) return CRAFT_ERR_OVERFLOW;`；
         - 倍增循环 `while (new_cap < required)` 里，乘 2 时用
           `size_t doubled = 0; if (ckd_mul(&doubled, new_cap, (size_t)2)) { new_cap = required; break; } new_cap = doubled;`；
         - `craft_str_append_n` 计算新长度时同样用 `ckd_add(&new_len, s->len, n)` 防溢出。
    2. **安全 `realloc`**：必须用临时变量接收 `realloc(s->data, new_cap)`，失败返回 `CRAFT_ERR_NOMEM` 且不破坏原 `s->data`
       ；如果是首次分配（原 `s->data == nullptr`），别忘写 `grown[0] = '\0'`！
    3. **`craft_str_append_fmt` 必须用 `va_start(args)` + `va_copy` 两段探测**：
         - 第 1 次用 `args_copy` 调 `vsnprintf(nullptr, 0, fmt, args_copy)` 算出所需字节数 `needed`，立刻
           `va_end(args_copy)`；
         - 校验 `needed < 0`（返回 `CRAFT_ERR_IO`）、`needed == 0`（返回 `CRAFT_OK`）、用 `ckd_add` 检查长度溢出并
           `craft_str_reserve(s, new_len)`；
         - 第 2 次用原始 `args` 调 `vsnprintf(s->data + s->len, add_len + 1, fmt, args)`，最后 `va_end(args)`。**注意：每一个提前
           `return` 分支前都不能漏掉 `va_end(args)`！**
    4. **`craft_str_slice_eq` 越界检查**：用
       `size_t end = 0; if (ckd_add(&end, offset, len) || end > s->len) return false;` 一步防溢出又防越界。
    5. **`clear` vs `free`**：`craft_str_clear` 只把 `len` 归零并写 `data[0] = '\0'`， **保留已申请的 `cap`** 以便复用；
       `craft_str_free` 释放堆内存并将 `*s = (craft_str_t){};` 清零实现幂等。
- **验收命令（常规 + ASan 双通）**：
  ```bash
  cmake --build build --target test_craft_utils -j && ctest --test-dir build -R lab02_m2_str --output-on-failure -V
  cmake --build build-asan --target test_craft_utils -j && ctest --test-dir build-asan -R lab02_m2_str --output-on-failure -V
  ```

---

### Milestone 3：类型安全泛型动态数组（`src/vec.c`，预计 1~2 小时）

- **阅读头文件**：[include/craft_utils/vec.h](../../labs/lab02_craft_utils/include/craft_utils/vec.h)（顺便结合第 3
  周下篇再回味一遍 `CRAFT_VEC_PUSH` / `CRAFT_VEC_FOREACH` 宏！）
- **核心设计要点**：
    1. `v->data` 类型是 `uint8_t *`，第 `index` 个元素的首字节地址是 `v->data + (index * v->elem_size)`。用 `memcpy` 读写
       `v->elem_size` 字节，绝不对 `void *` 做算术。
    2. `craft_vec_reserve` 用 `<stdckdint.h>` 守住两重溢出防线：
         - 容量倍增时用 `ckd_mul(&doubled, new_cap, (size_t)2)` 防溢出；
         - 计算字节总数时用 `if (ckd_mul(&total_bytes, new_cap, v->elem_size)) return CRAFT_ERR_OVERFLOW;`。
    3. **`*_sized` 包装函数的作用**：检查传入的 `elem_size == v->elem_size`，宽度不一致就拒绝操作（返回
       `CRAFT_ERR_INVALID_ARG` 或 `nullptr`）。这正是测试里往 `int` 数组里塞 `double` 会被精准拦截的原因！
    4. **`craft_vec_pop` 与 `CRAFT_VEC_POP` 均支持 `out_elem == nullptr`**（表示只弹出丢弃元素，不拷出；宏内部通过
       `_Generic` 兼容 `typeof(nullptr)` 与 `void *`）；空容器 `pop` 返回 `CRAFT_ERR_OUT_OF_RANGE`。
    5. **`craft_vec_data_sized`**：当 `v == nullptr || v->elem_size != elem_size || v->len == 0` 时返回 `nullptr`，确保
       `CRAFT_VEC_FOREACH` 遍历空数组时零迭代且不触碰空指针算术。
- **验收命令**：
  ```bash
  cmake --build build --target test_craft_utils -j && ctest --test-dir build -R lab02_m3_vec --output-on-failure -V
  cmake --build build-asan --target test_craft_utils -j && ctest --test-dir build-asan -R lab02_m3_vec --output-on-failure -V
  ```

---

### Milestone 4：结构化彩色日志器（`src/log.c`，预计 1 小时）

- **阅读头文件**：[include/craft_utils/log.h](../../labs/lab02_craft_utils/include/craft_utils/log.h)（留意宏里的 C23
  `__VA_OPT__(,)`——它在无额外可变参数时自动吞掉多余逗号！）
- **核心设计要点**：
    1. **模块私有状态封装**：用 `static` 全局结构体保存 `min_level`（默认 `CRAFT_LOG_LEVEL_INFO`）、`color_mode`（`AUTO` /
       `OFF` / `ON`）、`stream`（默认 `nullptr`，输出时回落为 `stderr`）。记住： **不要暴露任何非 `static` 辅助函数**，稍后用
       `nm` 检查！
    2. **毫秒级 ISO-8601 时间戳**：
         - `clock_gettime(CLOCK_REALTIME, &ts)` 获取秒与纳秒；
         - 用 **线程安全的 `localtime_r(&ts.tv_sec, &tm_now)`**（绝不使用返回静态缓冲区的非线程安全 `localtime`！）配合
           `strftime(..., "%Y-%m-%dT%H:%M:%S", &tm_now)`，再加上毫秒 `ts.tv_nsec / 1'000'000L`。
    3. **自动彩色检测与 ANSI 颜色码**：
         - `AUTO` 模式下通过 `isatty(fileno(out)) == 1` 判断输出是否连到终端（重定向到文件或 `fmemopen` 内存流时自动关闭颜色转义符）。
         - 颜色映射：`TRACE`=`\033[90m`，`DEBUG`=`\033[36m`，`INFO`=`\033[32m`，`WARN`=`\033[33m`，`ERROR`=`\033[31m`，
           `FATAL`=
           `\033[1;31m`，重置常量使用 `static constexpr char ANSI_RESET[] = "\033[0m";`。
    4. **精确输出格式（单测会断言匹配）**：
         - 截取文件名 basename：使用 `strrchr(file, '/')`，取 `slash ? slash + 1 : file`（注：WG14 N3020 const-preserving
           `strrchr` 需 **glibc 2.43+**；在 Ubuntu 24.04 glibc 2.39 下返回 `char *`，接收变量请显式标注
           `const char *slash`）。
         - 彩色：`%s.%03d %s[%-5s]%s %s:%d: `（注意 `[%-5s]` 左对齐占 5 格，所以 `INFO` 输出为 `[INFO ]`，`WARN` 输出为
           `[WARN ]`）；
         - 无色：`%s.%03d [%-5s] %s:%d: `；
         - 参考实现使用 `static pthread_mutex_t g_log_mutex` 保护全局日志配置与写入临界区（同时配合 `flockfile(out)` /
           `funlockfile(out)` 包裹整行输出与 `fflush(out)`），确保多线程并发打日志不会产生配置竞态或半行交错！
- **验收命令**：
  ```bash
  cmake --build build --target test_craft_utils -j && ctest --test-dir build -R lab02_m4_log --output-on-failure -V
  cmake --build build-asan --target test_craft_utils -j && ctest --test-dir build-asan -R lab02_m4_log --output-on-failure -V
  ```

---

### Milestone 5：零堆分配 CLI 参数解析器（`src/cli.c`，预计 1~2 小时）

- **阅读头文件**：[include/craft_utils/cli.h](../../labs/lab02_craft_utils/include/craft_utils/cli.h)
- **核心设计要点**：
    1. **零堆分配（Borrowed 视图）**：所有 `opt->value`、`result->positionals[k]`、`result->error_arg` 全部直接指向 `argv`
       里的现有字符串（或子串偏移），不调一次 `malloc`！
    2. **预校验后再重置提交**：先校验 `argc`/`argv`/`opts` 合法性，完成预校验后才将
       `opts[i].present = false; opts[i].value = nullptr;` 及 `*result = (craft_cli_result_t){};` 重置并写入最终解析结果（详见第
       4 条两遍原子提交）。
    3. **从 `i = 1` 遍历 `argv[i]`，按 4 条规则处理状态机**：
         - **已进入 `end_of_opts` 模式**：无条件作为位置参数压入 `result->positionals`（超过 `CRAFT_CLI_MAX_POSITIONALS`
           返回
           `CRAFT_ERR_OVERFLOW` 并记录 `result->error_arg = arg`）。
         - **遇到 `"--"`**：设置 `end_of_opts = true` 并跳过，后续参数全算位置参数。
         - **长选项**（`arg[0] == '-' && arg[1] == '-' && arg[2] != '\0'`）：
             - 使用 `strchr(arg + 2, '=')` 切分选项名长度 `name_len`（注：const-preserving `strchr` 属 **glibc 2.43+**
               标准库特性，Ubuntu 24.04 glibc 2.39 返回 `char *`，请以 `const char *eq` 接收）；
             - 找不到选项 -> `error_arg = arg`，返回 `CRAFT_ERR_NOT_FOUND`（如 `"--=val"` 因 `name_len == 0` 返回
               `CRAFT_ERR_NOT_FOUND`）；
             - 若是 `CRAFT_CLI_FLAG`：带了 `=` 返回 `CRAFT_ERR_SYNTAX`，否则置 `present = true`；
             - 若是 `CRAFT_CLI_VALUE`：带 `=` 取 `eq + 1`，否则消费下一个参数 `argv[++i]`（若已到末尾 `i + 1 >= argc` 返回
               `CRAFT_ERR_SYNTAX`）。
         - **短选项**（`arg[0] == '-' && arg[1] != '\0' && arg[1] != '-'`）：
             - 按 `arg[1]` 查找短选项，找不到返回 `CRAFT_ERR_NOT_FOUND`；
             - `FLAG` 后紧跟多余字符（`arg[2] != '\0'`）返回 `CRAFT_ERR_SYNTAX`；
             - `VALUE` 支持 `-k=v`（`arg + 3`）、`-kv`（`arg + 2`）以及 `-k v`（`argv[++i]`，缺值返回 `CRAFT_ERR_SYNTAX`）。
         - **其他参数（含裸 `"-"`）**：作为位置参数保存。
    4. **两遍原子提交（Two-Pass Atomic Commit）与边界契约**：参考实现 `solutions/lab02_craft_utils/src/cli.c` 采用
       `parse_pass(..., commit=false)` 预校验 + `parse_pass(..., commit=true)` 提交，保证任意解析错误都不会污染 `opts` 与
       `result->positionals`（仅更新 `result->error_arg`）；同时严格校验 `argc < 0`、`argv == nullptr`、`argv[i] == nullptr`
       ，并对重复选项采用 last-write-wins 覆盖语义。
    5. **3 个辅助函数**：实现 `craft_cli_find`、`craft_cli_has_flag`、`craft_cli_get_value`，注意把内部辅助函数（如
       `find_long_opt`、`find_short_opt`、`push_positional`）全部标记为 `static`！
- **验收命令**：
  ```bash
  cmake --build build --target test_craft_utils -j && ctest --test-dir build -R lab02_m5_cli --output-on-failure -V
  ```

---

## 4. 全量终极验收、符号体检与对照复盘

5 个 Milestone 全部跑绿后，执行这套完整的工程交付检查：

```bash
# 1. 常规 Debug 全量测试
cmake --build build --target test_craft_utils -j
ctest --test-dir build -R lab02_ --output-on-failure -V

# 2. ASan + LSan + UBSan 全量内存与未定义行为体检（必须 0 错误、0 泄漏！）
cmake --build build-asan --target test_craft_utils -j
ASAN_OPTIONS=detect_leaks=1:abort_on_error=1 \
UBSAN_OPTIONS=print_stacktrace=1:halt_on_error=1 \
ctest --test-dir build-asan -R lab02_ --output-on-failure -V

# 3. ELF 符号封装体检（确认内部 helper 都是小写 t，没有意外泄漏成大写 T！）
nm -g build/lib/libcraft_utils.a

# 4. 静态代码分析体检
clang-tidy-19 -p build labs/lab02_craft_utils/src/*.c

# 5. 与官方参考实现做一次逐文件 Code Review 复盘！
diff -u labs/lab02_craft_utils/src/str.c solutions/lab02_craft_utils/src/str.c | less
```

---

## 5. 收官实战：三合一排错演练

全部测试通过并复盘完源码后，立即前往 [labs/lab02_craft_utils/debug_exercise.md](../../labs/lab02_craft_utils/debug_exercise.md)
，亲手完成最后 3 项基于 `craft_utils` 的真实排错任务（静态库链接顺序、ASan/LSan 抓越界与泄漏、UBSan 抓有符号溢出），并独立回答文末的
5 道自测题。

完成这一步，你就不再是“只看过几篇 C 文章”的人，而是真正用 Modern C23 + ELF 工具链 + Modern CMake + Sanitizers
亲手从零交付过一个系统级基础库的 Linux 开发者！

---

**上一节**：[第 05 周：Modern CMake 与 Sanitizers 实战猎虫](week05_modern_cmake_and_sanitizers.md) ·
**下一阶段**：[阶段三：Linux 核心系统编程](../stage03_sysprog/README.md)

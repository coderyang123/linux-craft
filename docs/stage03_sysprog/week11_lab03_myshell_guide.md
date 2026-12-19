# 阶段三（第十一周）：Modern C23 交互式 Mini-Shell（`lab03_myshell`）架构全景与调试实战指南

> **模块目标**：将第 7~10 周的 VFS 文件 I/O、进程生命周期、可靠信号、作业控制与 N 级管道技术全部融会贯通，完整走读
> `labs/lab03_myshell/` 的模块化架构、内存所有权边界、核心竞态防护逻辑，并掌握针对多进程 Shell 的 GDB / `strace` /
> Sanitizer
> 调试方法论。

---

## 1. `lab03_myshell` 整体架构与数据流全景

`lab03_myshell` 采用高内聚、低耦合的四层流水线架构，将词法/语法解析、作业状态机、内建命令与内核进程调度清晰解耦，并打包为可独立单元测试的静态库
`myshell_core`：

```
  标准输入 (TTY 交互 / 管道批处理)
                 │  getline() (动态缓冲读取、按 SHELL_MAX_LINE=4096 限长与 EINTR 恢复)
                 ▼
+-----------------------------------------------------------------------+
|  1. 词法与语法解析层  (include/parser.h, src/parser.c)                  |
|     - 词法状态机：单引号 '...' / 双引号 "..." / 反斜杠转义 / # 注释       |
|     - 语法解析器：多级管道 '|'、重定向 '<' '>' '>>'、后台标志 '&'        |
|     - 输出强类型 AST: pipeline_t -> command_t[] (严格错误回滚零泄漏)    |
+-----------------------------------------------------------------------+
                 │  pipeline_t
                 ▼
+-----------------------------------------------------------------------+
|  2. 执行调度层  (include/exec.h, src/exec.c)                           |
|     ├── 单条非后台内建命令 ──► execute_single_builtin()                 |
|     │     (fcntl F_DUPFD_CLOEXEC 暂存/恢复 stdin/stdout，父进程直接执行) |
|     │                                                                 |
|     └── 外部命令 / 多级管道 / 后台作业 ──► N 级 pipe2(O_CLOEXEC) 链     |
|           - fork() 前 fflush(stdout/stderr) 防缓冲复制                  |
|           - 父子双调 setpgid() 彻底消除进程组竞态                        |
|           - 子进程 reset_child_signals() + dup2() + execvp() / _exit() |
|           - 父进程立即 close(pipe_fds[1]) 杜绝管道 EOF 死锁              |
+-----------------------------------------------------------------------+
          │                                       │
          ▼ (内建命令分发)                         ▼ (作业与子进程生命周期)
+---------------------------------+     +--------------------------------+
| 3. 内建命令层 (src/builtins.c)   |     | 4. 作业控制层 (src/jobs.c)      |
|  cd / pwd / export / unset /    |     |  - job_table_t 固定槽位管理     |
|  jobs / fg / bg / help / exit   |     |  - 记录整条管道全部 pids[]      |
+---------------------------------+     |  - waitpid(-1, WNOHANG|        |
                                        |    WUNTRACED|WCONTINUED) 回收  |
                                        +--------------------------------+
                                                        ▲
                                                        │ (volatile sig_atomic_t)
                                        +--------------------------------+
                                        | 5. REPL 与信号主控 (src/main.c) |
                                        |  - sigaction(SIGCHLD/SIGINT...) |
                                        |  - tcsetpgrp() 终端前景控制     |
                                        +--------------------------------+
```

---

## 2. 目录结构与模块职责映射

```text
labs/lab03_myshell/
├── CMakeLists.txt           # 构建 myshell_core、myshell 与 CTest 单元测试目标
├── debug_exercise.md        # 3 个高危系统排错演练（管道挂起、僵尸泄漏、SIGPIPE）
├── include/
│   ├── shell.h              # 全局 static constexpr 常量、static_assert 与 enum ShellStatus : uint8_t
│   ├── parser.h             # enum RedirectMode : uint8_t、command_t、pipeline_t 与解析 API
│   ├── jobs.h               # enum JobState : uint8_t、job_t、job_table_t 与非阻塞收割 API
│   └── exec.h               # shell_context_t、内建分发与流水线执行 API
├── src/
│   ├── parser.c             # 单遍扫描词法器 + 动态字符串缓冲 + 零泄漏语法解析器
│   ├── jobs.c               # 作业表 CRUD + 多进程管道作业状态追踪 + reap_zombies()
│   ├── builtins.c           # 9 个标准 Shell 内建命令实现（支持 fg/bg 进程组恢复）
│   ├── exec.c               # 单内建安全重定向、N 级 pipe2 链、前台等待与终端交接
│   └── main.c               # 交互/非交互双模式 REPL、sigaction 信号配置与僵尸回收入口
└── tests/
    ├── test_parser.c            # 覆盖普通命令、引号转义、多级管道、重定向、后台、语法错误与上限的单元测试
    └── test_shell_integration.c # 端到端集成测试（管道、重定向、内建与 fd 恢复、退出码、SIGPIPE、后台回收与 NUL 边界）
```

---

## 3. 核心工程设计与边界细节深度走读

### 3.1 解析器内存所有权模型（`src/parser.c`）

- **单一所有权契约**：`pipeline_parse()` 在返回 `SHELL_OK` 时将整棵 `pipeline_t`（包括 `commands[]`、每个命令的 `argv[]`
  、每个参数字符串、`input_file`、`output_file` 和 `raw_line`）的所有权移交给调用方；调用方仅需调用一次
  `pipeline_free(&pipeline)` 即可递归释放全部堆内存并将结构体清零（`{}`）。
- **错误路径零泄漏**：解析器在遇到任何语法错误（未闭合引号、管道空阶段、缺少重定向目标、超过 `SHELL_MAX_ARGS`/
  `SHELL_MAX_COMMANDS`）或内存分配失败时，立即释放当前正在构造的临时 `strbuf_t`、`command_t` 和部分完成的 `pipeline_t`
  ，保证失败返回时 `out_pipeline->commands == nullptr` 且零内存泄漏。
- **引号拼接与空参数**：类似 `pre"mid"'post'` 会正确拼接为单个参数 `premidpost`；`echo "" ''` 会正确保留两个空字符串参数而非静默丢弃。

### 3.2 单内建命令重定向的 fd 保存与还原（`src/exec.c`）

内建命令 `cd`、`export`、`unset`、`exit` 必须在 **父 Shell 进程自身**中运行才能修改 Shell 的工作目录、环境变量或退出状态。如果用户执行
`pwd > /tmp/dir.txt` 或 `help > /tmp/help.txt`：

1. `execute_single_builtin()` 使用 `fcntl(..., F_DUPFD_CLOEXEC, 3)` 将原来的标准输入/输出（`STDIN_FILENO`/`STDOUT_FILENO`
   ）备份到带 `FD_CLOEXEC` 标志的高位描述符；
2. 冲刷缓冲后应用重定向并执行内建命令，再次 `fflush(stdout)` 确保输出写入目标文件；
3. 用 `dup2(saved_stdout, STDOUT_FILENO)` 还原终端输出并关闭备份 fd。

而当内建命令处于 **多级管道**（如 `help | grep export`）或 **后台**（如 `jobs &`）中时，`execute_pipeline()`
会像外部命令一样在子进程中运行它并通过 `_exit(ctx->last_exit_code)` 结束，不污染父进程状态。

### 3.3 多进程管道作业的精准生命周期追踪（`src/jobs.c`）

后台运行一条 2 级管道 `sleep 2 | sleep 6 &` 时，同一个 `pgid` 下有两个独立子进程。如果只按 `pgid` 判定作业结束，第一个进程
`sleep 2` 退出时就会把整个作业误标为 `JOB_DONE`！

- `job_t` 内嵌 `pid_t pids[SHELL_MAX_COMMANDS]`、`proc_count` 与 `alive_count`。
- `reap_zombies()` 循环调用 `waitpid(-1, &status, WNOHANG | WUNTRACED | WCONTINUED)`，精确将已退出的 PID 槽位清零并递减
  `alive_count`，只有当 `alive_count == 0` 时才将作业流转为 `JOB_DONE` 并汇报退出状态。

### 3.4 信号与终端前景控制交接（`src/main.c` + `src/exec.c`）

- **交互式 Shell 启动**：通过 `sigaction()` 安装 `SIGCHLD` 处理器（`SA_RESTART`，内部仅置位
  `volatile sig_atomic_t g_sigchld_pending = 1`），并忽略 `SIGINT`、`SIGQUIT`、`SIGTSTP`、`SIGTTIN`、`SIGTTOU`
  。随后建立独立进程组并接管前台控制权。
- **子进程隔离与 `SIGTTIN` 同步屏障**：`execute_pipeline()` 在 `fork()` 前创建一对带 `O_CLOEXEC` 的同步屏障管道
  `sync_fds`，确保父进程先完成 `setpgid()` 与前台 `tcsetpgrp()` 交接并关闭写端释放屏障后，子进程才调用 `execvp()`
  ，彻底消除前台作业启动瞬间的 `SIGTTIN` 竞态。每个子进程同时调用 `setpgid()` 与 `reset_child_signals()` 将信号恢复为
  `SIG_DFL`，确保 `Ctrl+C`、`Ctrl+Z` 与 `SIGPIPE` 在子命令中按标准 POSIX 行为工作。
- **前台等待与 `last_pid` 退出码**：`wait_for_foreground_job()` 在前台等待期间通过 `last_pid`（流水线最后一个阶段的子进程
  PID）精确记录整条管道的退出状态；暂停时将作业连同 `last_pid` 登记入作业表，无论正常结束还是被暂停，最终必然调用
  `tcsetpgrp(ctx->tty_fd, ctx->shell_pgid)` 将终端控制权归还给 Shell。

---

## 4. 编译、测试与交互式验证

### 4.1 统一编译与运行 CTest 单元测试

顶层 `CMakeLists.txt` 已默认包含 `labs/lab03_myshell`（输出产物位于 `build/bin/myshell`、`build/bin/test_myshell_parser` 与
`build/bin/test_shell_integration`）。在 Ubuntu 24.04（GCC 14+ 即 `gcc-14`，或 Clang 19+ + CMake 3.25+）环境中执行：

```bash
# 仓库根目录统一配置与编译 lab03_myshell
cmake -B build -G Ninja -DCMAKE_BUILD_TYPE=Debug -DCMAKE_C_COMPILER=gcc-14
cmake --build build --target myshell test_myshell_parser test_shell_integration -j

# 运行解析器单元测试与端到端集成测试（覆盖管道、重定向、内建、退出码、SIGPIPE、后台回收）
ctest --test-dir build -R "lab03_myshell_" --output-on-failure
```

> 若希望独立构建，也可执行
>
> `cmake -S labs/lab03_myshell -B build-lab03 -DCMAKE_BUILD_TYPE=Debug -DCMAKE_C_COMPILER=gcc-14 && cmake --build build-lab03 -j`
> （此时产物位于 `./build-lab03/myshell`）。

### 4.2 启用 AddressSanitizer + UndefinedBehaviorSanitizer 严格体检

```bash
cmake -B build-asan -G Ninja -DCMAKE_BUILD_TYPE=Debug -DCMAKE_C_COMPILER=gcc-14 -DCRAFT_ENABLE_ASAN=ON
cmake --build build-asan --target myshell test_myshell_parser test_shell_integration -j
ctest --test-dir build-asan -R "lab03_myshell_" --output-on-failure
```

### 4.3 端到端功能回归清单

启动 `./build/bin/myshell` 逐项验证：

1. **内建与环境**：`pwd` -> `cd /tmp` -> `pwd` -> `cd -` -> `export CRAFT_ENV=c23` -> `env | grep CRAFT_ENV` ->
   `unset CRAFT_ENV`
2. **多级管道与重定向**：`printf "b\na\nc\n" | sort | nl > /tmp/sorted.txt` -> `cat < /tmp/sorted.txt` ->
   `echo "done" >> /tmp/sorted.txt`
3. **后台作业与控制**：`sleep 20 &` -> `jobs` -> `fg %1` -> 按 `Ctrl+Z` 挂起 -> `jobs` -> `bg %1` -> 等待完成或 `exit 0`
4. **批处理非交互模式**：
   ```bash
   printf 'echo "batch ok" | tr a-z A-Z\nexit 0\n' | ./build/bin/myshell
   ```

---

## 5. 多进程系统程序调试方法论（`strace` + GDB）

1. **用 `strace` 透视全链路系统调用**：
   ```bash
   strace -f -e trace=process,pipe2,dup2,openat,close,rt_sigaction,wait4 ./build/bin/myshell
   ```
    - `-f` 自动跟踪所有 `fork()` 出来的子进程；
    - 可以逐行核对每个子进程中 `pipe2` 创建的 fd 是否全部被精确 `dup2` 与 `close`，一眼发现任何 fd 泄漏！
2. **用 GDB 调试 `fork()` 后的父子分支**：
   ```gdb
   (gdb) set follow-fork-mode child    # 跟踪子进程（排查 dup2/execvp 失败）
   (gdb) set detach-on-fork off        # 同时挂起父子进程，用 info inferiors / inferior N 切换！
   (gdb) handle SIGCHLD nostop noprint pass
   (gdb) break execute_pipeline
   ```
3. **用 `/proc/<PID>/fd` 与 `ps` 体检运行时健康度**：
   在运行数十条管道与后台任务后，检查 `ls -l /proc/$(pgrep -n myshell)/fd`——健康运行的 `myshell` 应始终仅保留 `0`、`1`、`2`
   三个标准文件描述符，绝无多余残留管道或文件 fd！

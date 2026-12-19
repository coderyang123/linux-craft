# 阶段三：Linux 核心系统编程（第 7~11 周）

> **阶段定位**：正式跨越“调用库函数”与“直接驾驭 Linux 内核”的分水岭。本阶段以 **纯现代 C23（ISO/IEC 9899:2024）** 深入剖析
> Linux 文件 I/O、进程生命周期、可靠信号、作业控制与管道重定向四大内核子系统，并走读、排错与拓展交互式 Mini-Shell
> **`lab03_myshell`**。
>
> **练习模式**：不同于阶段二（TDD 留空骨架），**阶段三至阶段九**采用 **完整参考实现 walkthrough + 故障排错实验（
> `debug_exercise.md`）+ 进阶拓展挑战** 模式。

---

## 学习路线图（Weeks 7 ~ 11）

|  周次   | 核心主题                             | 理论手册                                                                   | 关键内核概念与系统调用                                                                                                                                                         |
|:-------:|:-------------------------------------|:---------------------------------------------------------------------------|:-------------------------------------------------------------------------------------------------------------------------------------------------------------------------------|
| **W07** | VFS 虚拟文件系统与底层 POSIX I/O     | [week07_vfs_and_file_io.md](week07_vfs_and_file_io.md)                     | VFS 三级表（`fdtable`/`struct file`/`struct inode`）、`openat`/`read`/`write`/`lseek`/`fstat`、短读写与 `EINTR`、`O_CLOEXEC`、`fcntl`、原子文件替换、`opendir`/`readdir`       |
| **W08** | 进程生命周期、COW 与现代派生         | [week08_process_lifecycle.md](week08_process_lifecycle.md)                 | `task_struct`、PID/PPID/PGID/SID、`fork()` 写时复制（COW）、`execve()`/`execvp()`、`waitpid()` 状态解码、僵尸/孤儿与 Subreaper、`posix_spawn()`                                |
| **W09** | 信号机制、异步信号安全与作业控制     | [week09_signals_and_job_control.md](week09_signals_and_job_control.md)     | 待决位图/阻塞掩码、标准信号与实时信号、`sigaction()`、`sigprocmask()`、Async-Signal-Safety、`volatile sig_atomic_t` / Self-Pipe / `signalfd()`、`setpgid`/`setsid`/`tcsetpgrp` |
| **W10** | 匿名管道、重定向与多级流水线         | [week10_pipes_redirection_and_tty.md](week10_pipes_redirection_and_tty.md) | `pipe2(fds, O_CLOEXEC)` 内核环形缓冲区、`PIPE_BUF`、EOF 与 `SIGPIPE`/`EPIPE`、`dup2()` 重定向（`<`/`>`/`>>`/`2>&1`）、N 级管道拓扑与 TTY 双模式                                |
| **W11** | 阶段实战：`lab03_myshell` 架构与调试 | [week11_lab03_myshell_guide.md](week11_lab03_myshell_guide.md)             | 词法/语法 AST 解析、单内建重定向、多进程作业表、`strace` + GDB 多进程调试与 ASan/UBSan 体检                                                                                    |

---

## 核心实验与排错实战

- **工程代码目录**：[`labs/lab03_myshell/`](../../labs/lab03_myshell/)
- **实战排错演练**：[`labs/lab03_myshell/debug_exercise.md`](../../labs/lab03_myshell/debug_exercise.md)
    1. 管道写端未关闭导致的永久挂起（Pipe EOF Deadlock）
    2. 僵尸进程堆积与 `Z` 状态内核观测（Zombie Leak）
    3. `SIGPIPE` 异常崩溃与异步信号安全（Async-Signal-Safety）

---

## 阶段验收标准

1. **构建零警告**：在 `-std=c23 -Wall -Wextra -pedantic` 下（GCC 14+，即 `gcc-14`，或 Clang 19+；Ubuntu 24.04 默认 `gcc` 13.3
   缺少完整 C23 支持）编译 `myshell_core`、`myshell`、`test_myshell_parser` 与 `test_shell_integration` 零警告通过。
2. **测试全绿**：`ctest` 执行 `lab03_myshell_parser_test` 与 `lab03_myshell_integration_test` 全部断言通过，且在
   AddressSanitizer / LeakSanitizer 下零内存泄漏。
3. **运行时零资源泄漏**：连续执行多级管道、重定向与后台作业后，`/proc/<myshell_pid>/fd` 无残留文件描述符，系统无 `Z`
   状态僵尸进程残留。
4. **排错闭环**：能独立使用 `strace -f`、`/proc/<PID>/fd` 与 `ps` 复现并诊断 `debug_exercise.md` 中的全部 3 类生产故障。

---

**上一阶段**：[阶段二：C 底层心智、Modern C23、ELF 二进制与构建系统](../stage02_build/README.md) ·
**下一阶段**：[阶段四：Linux 内存管理深度剖析与高性能 Slab 内存池实战](../stage04_memory/README.md)

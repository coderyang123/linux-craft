# 阶段三（第十周）：匿名管道、文件描述符重定向与多级流水线

> **模块目标**：深入剖析 Linux 匿名管道的内核环形缓冲区机制、`PIPE_BUF` 原子写保证、EOF 与 `SIGPIPE`/`EPIPE` 状态机，彻底掌握
> `dup2()` 重写进程文件描述符表的底层原理（`<`、`>`、`>>`、`2>&1`），并能徒手构建零死锁、零 fd 泄漏的 N 级命令流水线（
> `cmd1 | cmd2 | cmd3`）。

---

## 1. 匿名管道（`pipe2`）的内核环形缓冲区机制

Linux 匿名管道并不是磁盘上的文件，而是内核在 `pipefs` 虚拟文件系统中开辟的一块 **单向内存环形缓冲区**（默认由 16 个 4 KB
物理页组成，总容量 **64 KB**，可通过 `fcntl(fd, F_SETPIPE_SZ, size)` 调整）：

```
  写入进程 (Producer)                                                      读取进程 (Consumer)
+---------------------+       +---------------------------------------+   +---------------------+
| fd_w (pipe_fds[1])  |       |      内核 struct pipe_inode_info       |   | fd_r (pipe_fds[0])  |
|  write(fd_w, ...)   |------>|  [ Page 0 ][ Page 1 ] ... [ Page 15 ] |-->|  read(fd_r, ...)    |
+---------------------+       |     ▲ 写指针 (head)      读指针 (tail) ▲|   +---------------------+
                              |  默认容量: 65'536 字节 (16 * 4'096 B)  |
                              |  readers = 1 (当前打开读端引用计数)     |
                              |  writers = 1 (当前打开写端引用计数)     |
                              +---------------------------------------+
```

### 1.1 创建管道的标准现代方式：`pipe2(fds, O_CLOEXEC)`

始终使用 Linux 原生 `pipe2(fds, O_CLOEXEC)` 原子创建带 close-on-exec 属性的管道两端：

- `fds[0]`：管道 **读端**（Read End）；
- `fds[1]`：管道 **写端**（Write End）。
- **原子写入保证（`PIPE_BUF`）**：POSIX 保证当单次 `write()` 字节数 **不超过 `PIPE_BUF`（Linux 上为 `4'096` 字节）**
  时，多个并发写入者的数据不会互相交错撕裂；超过 `PIPE_BUF` 的写入可能被内核拆分成多个片段并与其他写入者交织。

### 1.2 EOF 与 `SIGPIPE` / `EPIPE` 四象限状态机

管道两端引用计数（`readers` 与 `writers`）决定了读写行为的完整语义：

| 场景                               | 内核引用计数                      | 阻塞 `read(fds[0])` 行为                   | 阻塞 `write(fds[1])` 行为                                                                                      |
|:-----------------------------------|:----------------------------------|:-------------------------------------------|:---------------------------------------------------------------------------------------------------------------|
| **正常流转（缓冲区有数据/空位）**  | `readers > 0`, `writers > 0`      | 立即读取可用数据并返回字节数               | 立即写入数据并返回字节数                                                                                       |
| **缓冲区已空，写端仍存活**         | `readers > 0`, `writers > 0`      | **挂起阻塞**，等待生产者写入或全部写端关闭 | 正常写入                                                                                                       |
| **缓冲区已满，读端仍存活**         | `readers > 0`, `writers > 0`      | 正常消费，唤醒阻塞的写者                   | **挂起阻塞**（背压流控），直到读端腾出空间                                                                     |
| **所有写端均已关闭（数据读空后）** | `readers > 0`, **`writers == 0`** | **返回 `0`（EOF）**，消费者正常结束循环    | —                                                                                                              |
| **所有读端均已关闭（断管）**       | **`readers == 0`**, `writers > 0` | —                                          | 内核立即向写者发送 **`SIGPIPE`**（默认直接杀死进程）；若忽略 `SIGPIPE`，`write()` 返回 `-1` 且 `errno = EPIPE` |

> **致命死锁警告（必须刻入肌肉记忆）**：
> 只要系统中还存在 **任何一个未关闭的写端描述符**（哪怕它只是被忘记关闭的父 Shell 进程自己拿着！），内核中的 `writers`
> 就不会归零，下游消费者在读完最后一条数据后将 **永远阻塞在 `read()` 中，收不到 EOF**！
> 反之，如果父进程或上游进程忘记关闭未使用的读端，下游崩溃后上游也永远不会触发 `SIGPIPE`，会在写满 64 KB 缓冲区后永久死锁！

---

## 2. `dup2()` 文件描述符表重定向底层原理解析

`int dup2(int oldfd, int newfd)` 的本质是 **原子性地让当前进程的第一级文件描述符表中 `newfd` 槽位指向 `oldfd` 所指向的同一个第二级
`struct file`**（当 `oldfd != newfd` 时，若 `newfd` 原本已打开，内核会先静默关闭原 `newfd`，且新 `newfd` 的 `FD_CLOEXEC`
标志自动清零；若 `oldfd == newfd`，`dup2` 什么也不做，也不会清除 `FD_CLOEXEC`）。

### 2.1 `<`、`>`、`>>` 重定向内核过程

以 `grep "err" < app.log >> result.txt` 为例，子进程在调用 `execvp()` 之前执行：

1. `fd_in = open("app.log", O_RDONLY | O_CLOEXEC)`（假设分得 `fd 3`）；
2. `dup2(3, STDIN_FILENO)` -> `fd 0` 指向 `app.log` 的 `struct file`；`close(3)`；
3. `fd_out = open("result.txt", O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0644)`（假设分得 `fd 3`）；
4. `dup2(3, STDOUT_FILENO)` -> `fd 1` 指向 `result.txt` 的 `struct file`；`close(3)`；
5. `execvp("grep", ...)`：新程序 `grep` 照常读 `fd 0`、写 `fd 1`，对底层文件替换完全无感知！

### 2.2 经典面试与排错题：`cmd > out.txt 2>&1` vs `cmd 2>&1 > out.txt`

Shell 从左到右依次执行重定向，两条命令的 fd 表状态截然不同：

```
【写法一】cmd > out.txt 2>&1 (正确：stdout 与 stderr 同时写入 out.txt 且共享偏移量!)
  初始状态:            执行 "> out.txt" 后:            执行 "2>&1" (dup2(1, 2)) 后:
  fd 0 -> [TTY]        fd 0 -> [TTY]                  fd 0 -> [TTY]
  fd 1 -> [TTY]        fd 1 -> [struct file: out.txt] fd 1 -> [struct file: out.txt] ◄──┐
  fd 2 -> [TTY]        fd 2 -> [TTY]                  fd 2 ─────────────────────────────┘

【写法二】cmd 2>&1 > out.txt (常见错误：stderr 仍输出到终端，仅 stdout 进了文件!)
  初始状态:            执行 "2>&1" (dup2(1, 2)) 后:    执行 "> out.txt" 后:
  fd 0 -> [TTY]        fd 0 -> [TTY]                  fd 0 -> [TTY]
  fd 1 -> [TTY]        fd 1 -> [TTY]                  fd 1 -> [struct file: out.txt]
  fd 2 -> [TTY]        fd 2 -> [TTY] (指向旧fd1即TTY)  fd 2 -> [TTY] (不受后续修改 fd1 影响!)
```

---

## 3. N 级命令流水线（`cmd1 | cmd2 | cmd3`）FD 拓扑构建

一条包含 $N$ 个阶段的命令流水线需要 **$N - 1$ 条匿名管道** 和 **$N$ 个并发运行的子进程**。以 3 级流水线
`cat app.log | grep ERROR | wc -l` 为例，最终完成连接并关闭所有多余描述符后的内核态拓扑如下：

```
+-------------------+          +-------------------+          +-------------------+
| 子进程 1: cat      |          | 子进程 2: grep     |          | 子进程 3: wc -l    |
|  fd 0: [TTY/file] |          |  fd 0: Pipe1[R] ◄─┼──┐       |  fd 0: Pipe2[R] ◄─┼──┐
|  fd 1: Pipe1[W] ──┼─►[Pipe1]─┼───────────────────┼──┘       |  fd 1: [TTY/file] |  │
|  fd 2: [TTY]      |   (64KB) |  fd 1: Pipe2[W] ──┼─►[Pipe2]─┼───────────────────┼──┘
+-------------------+          |  fd 2: [TTY]      |   (64KB) |  fd 2: [TTY]      |
                               +-------------------+          +-------------------+
      ▲                                  ▲                                  ▲
      └──────────── 归属同一进程组 PGID = PID(cat)，由父 Shell 统一 waitpid(-pgid) ──────────┘

父进程 myshell 在循环结束后：Pipe1[R]、Pipe1[W]、Pipe2[R]、Pipe2[W] 全部已关闭！
```

### 3.1 零泄漏迭代构建算法（滑动 `prev_read_fd` 技巧）

不需要预先分配一个包含 $2(N-1)$ 个 fd 的二维数组并在每个子进程里双重循环关闭！采用 **滑动 `prev_read_fd` 状态机**
，在任意时刻父进程手中最多只持有上一条管道的读端与当前管道的一对 fd：

```c
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <sys/wait.h>
#include <unistd.h>

static void cleanup_children(const pid_t pids[], size_t forked_count) {
    for (size_t j = 0; j < forked_count; ++j) {
        (void)kill(pids[j], SIGTERM);
    }
    for (size_t j = 0; j < forked_count; ++j) {
        (void)waitpid(pids[j], nullptr, 0);
    }
}

[[nodiscard]] bool run_pipeline_skeleton(char *const *const cmds[],
                                         size_t count) {
    int prev_read_fd = -1;
    pid_t pids[32] = {};
    size_t forked_count = 0;

    for (size_t i = 0; i < count; ++i) {
        int pipe_fds[2] = {-1, -1};
        bool has_next = (i + 1 < count);
        if (has_next && pipe2(pipe_fds, O_CLOEXEC) < 0) {
            if (prev_read_fd >= 0) {
                close(prev_read_fd);
            }
            cleanup_children(pids, forked_count);
            return false;
        }

        auto pid = fork();
        if (pid < 0) {
            if (prev_read_fd >= 0) {
                close(prev_read_fd);
            }
            if (has_next) {
                close(pipe_fds[0]);
                close(pipe_fds[1]);
            }
            cleanup_children(pids, forked_count);
            return false;
        }
        if (pid == 0) {
            if (prev_read_fd >= 0) {
                if (prev_read_fd != STDIN_FILENO) {
                    (void)dup2(prev_read_fd, STDIN_FILENO);
                    close(prev_read_fd);
                }
            }
            if (has_next) {
                close(pipe_fds[0]); // 子进程绝不持有当前管道读端
                if (pipe_fds[1] != STDOUT_FILENO) {
                    (void)dup2(pipe_fds[1], STDOUT_FILENO);
                    close(pipe_fds[1]);
                }
            }
            execvp(cmds[i][0], cmds[i]);
            _exit(127);
        }

        pids[forked_count++] = pid;
        if (prev_read_fd >= 0) {
            close(prev_read_fd); // 上一条管道读端已交接给子进程 i，父进程立刻释放
        }
        if (has_next) {
            close(pipe_fds[1]); // 关键！父进程立刻关闭写端，否则下游永远收不到 EOF
            prev_read_fd = pipe_fds[0];
        } else {
            prev_read_fd = -1;
        }
    }

    for (size_t i = 0; i < forked_count; ++i) {
        (void)waitpid(pids[i], nullptr, 0);
    }
    return true;
}
```

> **细节审视**：为什么 `dup2(fd, STDIN_FILENO)` 之后还要检查 `fd != STDIN_FILENO`？
> 如果调用前恰好标准输入已被关闭，新打开的 `fd` 可能本身就是 `0`！此时 `dup2(0, 0)` 不会做任何事（既不会清除 `FD_CLOEXEC`
> ，随后的 `close(fd)` 还会直接把 `STDIN_FILENO` 关掉！）。在 `labs/lab03_myshell/src/exec.c` 的 `redirect_fd()`
> 中，我们专门对此边界情况做了防御性处理。

---

## 4. 终端（TTY / PTY）与交互/批处理双模式适配

现代 Linux 终端（WSL2 Terminal、SSH、tmux、VS Code 集成终端）底层由内核的 **伪终端对（PTY Master / Slave，位于 `/dev/pts/N`）**
与 **行规程（Line Discipline, `n_tty`）** 驱动：

- **规范模式（Canonical Mode）**：内核行规程替进程缓存整行输入、处理退格键，按回车后一次性交付给 `read()`/`getline()`；同时将
  `Ctrl+C`、`Ctrl+Z`、`Ctrl+D` 分别翻译为 `SIGINT`、`SIGTSTP` 和 EOF。
- **交互模式判定（`isatty(STDIN_FILENO)`）**：
    - 当 `isatty(STDIN_FILENO) == 1` 时，程序连接在真实或伪终端上：需要打印命令提示符、设置独立进程组并调用 `tcsetpgrp()`
      管理前台控制权。
    - 当 `isatty(STDIN_FILENO) == 0` 时（例如 `echo "ls | wc -l" | ./myshell` 或 `./myshell < script.sh`）：标准输入是管道或普通文件，此时
      **绝不能打印交互提示符，也不能调用 `tcsetpgrp()`**，以保证完美的批处理与自动化测试兼容性！

---

## 5. Java/Web 开发者心智转换对照：管道与流式拼接

| 维度               | Java / Web 视角                                                                | Linux Native C23 底层视角                                                                               |
|:-------------------|:-------------------------------------------------------------------------------|:--------------------------------------------------------------------------------------------------------|
| **进程间数据流**   | `PipedInputStream`（仅限单 JVM 线程内）或 `ProcessBuilder.startPipeline()`     | 内核 `pipe2(fds, O_CLOEXEC)` 64 KB 环形缓冲区，零磁盘落地、内核态自动背压流控                           |
| **流重定向**       | `System.setOut(new PrintStream(file))`（仅改变 JVM 静态引用，不影响底层 fd 1） | `dup2(fd, STDOUT_FILENO)` 直接重写进程第一级 fd 表项，对 `execvp` 后的任何语言程序全透明                |
| **优雅结束判断**   | `BufferedReader.readLine() == null`                                            | 内核 `pipe_inode_info->writers` 引用计数归零触发 `read() == 0`（EOF）；任何残留写端 fd 都会导致永久卡死 |
| **消费者提前退出** | 写入断开的 Stream 抛出 `IOException: Broken pipe`                              | 内核先投递致命 `SIGPIPE` 信号，忽略后才向 `write()` 返回 `-1`（`errno = EPIPE`）                        |

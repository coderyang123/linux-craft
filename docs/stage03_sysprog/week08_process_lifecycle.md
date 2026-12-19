# 阶段三（第八周）：Linux 进程生命周期、写时复制与现代进程派生

> **模块目标**：深入内核进程控制块（`task_struct`）与进程标识拓扑（PID/PPID/PGID/SID），透彻剖析 `fork()` 写时复制（COW）页表机制、
> `execve()` 地址空间替换与 `O_CLOEXEC` 语义、`waitpid()` 状态解码、僵尸/孤儿与 Subreaper 回收机制，以及大内存服务首选的现代
> `posix_spawn()` 接口。

---

## 1. 内核进程控制块（`task_struct`）与进程拓扑

在 Linux 内核看来，进程是 **资源分配的基本单位**，每个进程由内核堆上的一个 `struct task_struct` 描述：

- **身份标识**：`pid`（进程 ID）、`tgid`（线程组 ID，单线程进程 `pid == tgid`）、`real_parent`（父进程指针，对应 `PPID`）、`cred`
  （UID/EUID/GID/Capabilities）。
- **虚拟内存空间**：`struct mm_struct *mm`（页全局目录 PGD、代码段/数据段/堆/栈/mmap 映射区间 `vm_area_struct`）。
- **打开文件集合**：`struct files_struct *files`（指向进程私有的文件描述符表）。
- **信号子系统**：`struct sighand_struct *sighand`（各信号处理器配置）、`sigpending`（待决信号集合）、`blocked`（阻塞掩码）。
- **运行状态**：`TASK_RUNNING`（就绪/运行 `R`）、`TASK_INTERRUPTIBLE`（可中断睡眠 `S`）、`TASK_UNINTERRUPTIBLE`（不可中断睡眠
  `D`）、`TASK_STOPPED`（停止 `T`）、`EXIT_ZOMBIE`（僵尸 `Z`）。

### 1.1 会话（Session）、进程组（Process Group）与进程树

Shell 作业控制与终端信号分发完全依赖于 **SID -> PGID -> PID** 三层拓扑结构：

```
+-----------------------------------------------------------------------+
|  Session (SID = 1000, 控制终端: /dev/pts/0)                            |
|                                                                       |
|  +-----------------------------+   +-------------------------------+  |
|  | Foreground PGID = 1050      |   | Background PGID = 1060        |  |
|  | (tcgetpgrp == 1050)         |   |                               |  |
|  |  +-----------+ +----------+ |   |  +------------+ +-----------+ |  |
|  |  | PID 1050  | | PID 1051 | |   |  | PID 1060   | | PID 1061  | |  |
|  |  | cat file  | | grep err | |   |  | sleep 60   | | tee a.log | |  |
|  |  +-----------+ +----------+ |   |  +------------+ +-----------+ |  |
|  |   ▲ 接收 Ctrl+C (SIGINT)     |   |   (免疫终端 Ctrl+C / Ctrl+Z)   |  |
|  +-----------------------------+   +-------------------------------+  |
|                                                                       |
|  +-----------------------------+                                      |
|  | Shell PGID = 1000           |                                      |
|  |  PID 1000: myshell (PPID=900)|                                     |
|  +-----------------------------+                                      |
+-----------------------------------------------------------------------+
```

- **PID（Process ID）**：进程唯一标识，通过 `getpid()` 获取。
- **PPID（Parent PID）**：父进程 ID，通过 `getppid()` 获取。
- **PGID（Process Group ID）**：同一条管道（如 `cat | grep | wc`）中的所有进程归属同一个进程组，组长进程满足 `PID == PGID`
  ，用于按组批量发送信号（`kill(-pgid, SIGTERM)`）。
- **SID（Session ID）**：登录会话或守护进程通过 `setsid()` 创建的会话，包含一个控制终端、至多一个前台进程组和任意多个后台进程组。

---

## 2. `fork()` 写时复制（Copy-On-Write, COW）底层原理

调用 `fork()` 创建子进程时，内核 **并不会立即拷贝父进程的物理内存数据**！即使父进程占用了 2 GB 内存，`fork()`
也能在微秒级完成，核心奥秘在于 **MMU 页表级写时复制（COW）**：

```
阶段 A: 刚执行完 fork() 瞬间（零物理内存拷贝）
  父进程页表 (CR3_P)                    物理内存帧 (RAM)                    子进程页表 (CR3_C)
+--------------------+              +----------------------+              +--------------------+
| VPN 0x0040 -> PFN 5|---(RO,COW)-->| 物理页 #5: 代码/数据  |<--(RO,COW)---| VPN 0x0040 -> PFN 5|
| VPN 0x7fff -> PFN 9|---(RO,COW)-->| 物理页 #9: 栈/堆数据  |<--(RO,COW)---| VPN 0x7fff -> PFN 9|
+--------------------+              +----------------------+              +--------------------+
  注意: 原本可写的页表项 (PTE) 被内核同时改为【只读 RO + COW 标记】

阶段 B: 子进程写入栈变量，触发硬件缺页异常 (Page Fault -> 内核 do_wp_page)
  父进程页表 (CR3_P)                    物理内存帧 (RAM)                    子进程页表 (CR3_C)
+--------------------+              +----------------------+              +--------------------+
| VPN 0x0040 -> PFN 5|---(RO,COW)-->| 物理页 #5 (依然共享!) |<--(RO,COW)---| VPN 0x0040 -> PFN 5|
| VPN 0x7fff -> PFN 9|---(RW)------>| 物理页 #9 (父进程原页) |              |                    |
+--------------------+              +----------------------+              |                    |
                                    +----------------------+              |                    |
                                    | 物理页 #14 (新分配拷贝)|<--(RW)-------| VPN 0x7fff -> PFN14|
                                    +----------------------+              +--------------------+
```

### 2.1 `fork()` 工程铁律：两个经典陷阱

1. **用户态 `stdio` 缓冲区重复输出**：`printf()` 在输出到非终端文件或管道时采用全缓冲（4 KB 留在用户态 `FILE *` 缓冲区）。若
   `fork()` 前不调用 `fflush(stdout); fflush(stderr);`，缓冲区内存会被子进程原样继承，导致同一行日志被父子进程
   **各打印一次**！
2. **子进程错误退出必须用 `_exit()` 而非 `exit()`**：若子进程 `execvp()` 失败，调用 `exit()` 会再次冲刷从父进程继承的
   `stdio` 缓冲区并触发父进程注册的 `atexit` 回调；而 `_exit()` 直接陷入内核终止进程，绝不污染父进程 I/O 状态。

---

## 3. `execve()` 地址空间替换与 `O_CLOEXEC` 的决定性作用

`fork()` 复制出子进程后，通常立即调用 `exec` 家族（底层唯一系统调用为 `execve(path, argv, envp)`，Shell 常用沿 `PATH` 查找的
`execvp(file, argv)`）：

1. **彻底替换虚拟地址空间**：销毁原有代码段、数据段、堆、栈，加载新 ELF 可执行文件与动态链接器（`ld-linux-x86-64.so.2`）。
2. **保留的核心内核上下文**：
    - PID、PPID、PGID、SID、当前工作目录（CWD）、环境变量（传入的 `envp`）；
    - **所有未标记 `FD_CLOEXEC` 的文件描述符**（这正是 Shell 重定向 `<`、`>` 与管道 `|` 能够透明传递 `STDIN_FILENO`/
      `STDOUT_FILENO` 给外部命令的根本原理！）；
    - 被设为 `SIG_IGN` 的信号保持忽略，而自定义信号处理函数全部重置为 `SIG_DFL`（因为旧用户态函数地址已随旧代码段消失）。
3. **为什么 `O_CLOEXEC` 至关重要**：
    - 对于标准流 `0`/`1`/`2`，我们通过 `dup2(fd, STDOUT_FILENO)` 明确希望新程序继承（注意仅当 **`oldfd != newfd`** 时，
      `dup2` 才会清除目标描述符上的 `FD_CLOEXEC` 标志；若 `oldfd == newfd`，`dup2` 是无操作，不会清除 `FD_CLOEXEC`）。
    - 对于 Shell 内部管道的另一端、配置锁文件、服务端监听 Socket，必须全程带有 `O_CLOEXEC`，这样一旦子进程成功 `execvp()`
      ，内核会自动原子关闭所有非目标 fd，彻底杜绝 **管道写端泄漏导致死锁** 以及 **敏感文件句柄越权暴露**。

---

## 4. `waitpid()` 精确回收、僵尸进程与 Subreaper

### 4.1 僵尸进程（Zombie）与孤儿进程（Orphan）

- **僵尸进程（`Z` 状态）**：子进程先于父进程退出，父进程尚未调用 `waitpid()`。内核保留其极小 `task_struct` 以存放退出码；僵尸进程无法被
  `kill -9` 杀死，必须由父进程回收。
- **孤儿进程**：父进程先于子进程退出，子进程被内核自动过继给最近的 **Subreaper** 进程或 **PID 1**（`systemd` / 容器 init
  进程），由后者在子进程退出时自动收尸。
- **Linux `PR_SET_CHILD_SUBREAPER`**：现代进程管理器（如 `systemd --user`、`supervisord`、Docker `containerd-shim`）调用
  `prctl(PR_SET_CHILD_SUBREAPER, 1)` 将自己声明为子树领养者，确保孙进程即使变成孤儿也依然归属当前守护树管理，不逃逸到宿主机
  PID 1。

### 4.2 `waitpid()` 非阻塞与状态解码 C23 范式

```c
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include <errno.h>
#include <stdio.h>
#include <sys/wait.h>
#include <unistd.h>

void wait_and_inspect(pid_t target_pid) {
    int status = 0;
    for (;;) {
        // target_pid > 0: 等待特定子进程
        // target_pid == -1: 等待任意子进程
        // target_pid < -1: 等待进程组 PGID == -target_pid 中的任意子进程
        auto wpid = waitpid(target_pid, &status, WUNTRACED);
        if (wpid < 0) {
            if (errno == EINTR) {
                continue;
            }
            perror("waitpid");
            return;
        }

        if (WIFEXITED(status)) {
            printf("child %ld exited normally with code %d\n", (long)wpid,
                   WEXITSTATUS(status));
            return;
        }
        if (WIFSIGNALED(status)) {
            printf("child %ld terminated by signal %d (core=%s)\n", (long)wpid,
                   WTERMSIG(status), WCOREDUMP(status) ? "yes" : "no");
            return;
        }
        if (WIFSTOPPED(status)) {
            printf("child %ld stopped by signal %d\n", (long)wpid,
                   WSTOPSIG(status));
            return;
        }
    }
}
```

> **核心常量约定**：POSIX Shell 约定当子进程被信号 `sig` 终止时，退出码映射为 `128 + sig`（例如 `SIGINT=2` 对应 `130`，
> `SIGKILL=9` 对应 `137`，`SIGPIPE=13` 对应 `141`）。

---

## 5. 现代高性能进程派生：`posix_spawn()`

尽管 `fork()` 使用 COW 避免了拷贝物理数据页，但它 **依然必须复制整个父进程的页表结构（Page Table）**！

- 如果你的进程是一个占用 **64 GB 内存的数据库或 JVM**（页表本身可达 128 MB），执行一次 `fork()` 会导致主线程停顿数十毫秒，甚至在关闭内存超卖（
  `vm.overcommit_memory=2`）的服务器上直接返回 `ENOMEM` 失败！
- 此外，在 **多线程进程**中调用 `fork()` 极度危险：子进程只克隆了调用 `fork()` 的那一条线程，其他线程在 `fork()` 瞬间持有的互斥锁（如
  `malloc` 堆锁）永远不会被释放，子进程只要调用任何非异步信号安全函数就会立刻死锁。

**现代解决方案**：使用 `<spawn.h>` 的 **`posix_spawn()` / `posix_spawnp()`**！在 glibc 2.39 + Linux 内核上，`posix_spawn()`
底层使用 `clone(CLONE_VM | CLONE_VFORK)` 直接共享父进程地址空间并在独立小栈上完成重定向和 `execve()`，
**零页表拷贝开销、对多线程完全安全**！

```c
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include <fcntl.h>
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

[[nodiscard]] int spawn_to_file(const char *output_path) {
    posix_spawn_file_actions_t actions = {};
    if (posix_spawn_file_actions_init(&actions) != 0) {
        return -1;
    }

    constexpr mode_t mode = 0644;
    // 在子进程 exec 前打开目标文件并绑定到 STDOUT_FILENO
    int rc = posix_spawn_file_actions_addopen(
        &actions, STDOUT_FILENO, output_path,
        O_WRONLY | O_CREAT | O_TRUNC, mode);
    if (rc != 0) {
        posix_spawn_file_actions_destroy(&actions);
        return -1;
    }

    char arg0[] = "uname";
    char arg1[] = "-a";
    char *argv[] = {arg0, arg1, nullptr};

    pid_t child_pid = 0;
    rc = posix_spawnp(&child_pid, "uname", &actions, nullptr, argv, environ);
    posix_spawn_file_actions_destroy(&actions);
    if (rc != 0) {
        fprintf(stderr, "posix_spawnp failed: %s\n", strerror(rc));
        return -1;
    }

    int status = 0;
    (void)waitpid(child_pid, &status, 0);
    return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
}
```

> **架构选型指南**：
> - 编写交互式 Shell（需精细控制管道链、终端 `tcsetpgrp`、内建命令子进程执行）时，直接使用 `fork()` + `setpgid()` +
>   `dup2()` + `execvp()` 控制力最强；
> - 在大型多线程服务端（如 RPC 框架、数据库守护进程）中派生外部辅助进程时， **优先使用 `posix_spawn()`**！

---

## 6. Java/Web 开发者心智转换对照：进程模型

| 维度           | Java / Node.js 视角                                                                              | Linux Native C23 底层视角                                                                            |
|:---------------|:-------------------------------------------------------------------------------------------------|:-----------------------------------------------------------------------------------------------------|
| **启动子进程** | `new ProcessBuilder("ls").start()`（JDK 在 Linux 底层已默认使用 `jspawnhelper` + `posix_spawn`） | 直接掌控 `fork()` + `execvp()` 或 `posix_spawn()`，精确管理页表开销、信号与 fd 继承                  |
| **等待结束**   | `process.waitFor()` 返回整型退出码                                                               | `waitpid(pid, &status, flags)` + `WIFEXITED`/`WIFSIGNALED`/`WIFSTOPPED` 区分正常退出、信号击杀与暂停 |
| **资源回收**   | 不调用 `waitFor()` 可能导致子进程句柄滞留                                                        | 不调用 `waitpid()` 会产生内核 `Z` 状态僵尸进程，耗尽 `pid_max`                                       |
| **进程组管理** | 难以直接按组终止子进程树（常遗留孤儿孙进程）                                                     | 通过 `setpgid()` 将整条流水线编组，单次 `kill(-pgid, SIGTERM)` 原子清理整个作业树                    |

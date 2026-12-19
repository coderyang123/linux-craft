# 阶段三实战排错演练：管道死锁、僵尸进程堆积与 SIGPIPE 信号安全

> **实验目标**：通过亲手构造并诊断 Linux 系统编程中最具杀伤力的 3 类生产级故障——
> **未关闭管道写端导致的永久挂起（Deadlock）**、**未回收子进程导致的僵尸进程堆积（Zombie Leak）**、以及 **SIGPIPE
> 异常崩溃与异步信号不安全（Async-Signal-Unsafe）死锁**，熟练运用 `strace`、`/proc/<PID>/fd`、`ps` 与 `gdb` 完成底层根因定位。

---

## 实验 1：管道写端未关闭导致永久挂起（Pipe EOF Deadlock）

### 1.1 故障根因剖析

在 Linux 内核中，匿名管道底层对应一个 `struct pipe_inode_info` 环形缓冲区，内核同时维护两个引用计数：`readers`（读端打开计数）与
`writers`（写端打开计数）。

- 只有当 **全系统所有指向该管道写端的文件描述符全部关闭**（`writers == 0`）且缓冲区数据读空时，读端的 `read()` 才会返回 `0`
  （EOF）。
- 经过 `fork()` 后，父子进程各自继承了 `pipe_fds[0]` 和 `pipe_fds[1]`。如果父进程（或消费端子进程）**忘记关闭未使用的写端
  `pipe_fds[1]`**，即使生产端子进程已经退出，内核中的 `writers` 计数仍然大于 `0`，消费端的 `read()` 将永远阻塞在内核
  `pipe_read` 等待队列中！

### 1.2 故障复现代码（Bug 版本）

将以下代码保存为 `/tmp/bug_pipe_hang.c` 并编译运行：

```c
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/wait.h>
#include <unistd.h>

int main() {
    int fds[2] = {-1, -1};
    if (pipe2(fds, O_CLOEXEC) < 0) {
        perror("pipe2");
        return EXIT_FAILURE;
    }

    auto pid = fork();
    if (pid == 0) {
        // 生产者子进程：写入一段数据后立即退出
        close(fds[0]);
        static constexpr char msg[] = "hello from child\n";
        if (write(fds[1], msg, sizeof(msg) - 1) < 0) {
            perror("write");
        }
        close(fds[1]);
        _exit(EXIT_SUCCESS);
    }

    // [故意植入的 BUG]：父进程准备读管道，却忘记调用 close(fds[1])！
    char buf[128] = {};
    for (;;) {
        auto n = read(fds[0], buf, sizeof(buf) - 1);
        if (n <= 0) {
            break;
        }
        buf[n] = '\0';
        printf("parent read: %s", buf);
        fflush(stdout);
    }

    close(fds[0]);
    waitpid(pid, nullptr, 0);
    return EXIT_SUCCESS;
}
```

### 1.3 排查演练步骤

1. 编译并运行复现卡死：
   ```bash
   gcc-14 -std=c23 -Wall -Wextra -pedantic -g /tmp/bug_pipe_hang.c -o /tmp/bug_pipe_hang
   /tmp/bug_pipe_hang
   ```
   **现象**：终端打印 `parent read: hello from child` 后便 **永久卡死**，不会退出！
2. 另开一个终端，使用 `ps` 和 `/proc/<PID>/fd` 透视内核现场：
   ```bash
   PID=$(pgrep -n bug_pipe_hang)
   ls -la /proc/$PID/fd
   ```
   **关键证据**：你会看到父进程的 fd `3` 和 fd `4` 同时指向 **同一个 `pipe:[inode_num]`**！虽然子进程早已退出，但父进程自己握着写端
   fd `4`，导致自己把自己锁死。
3. 用 `strace` 确认阻塞点：
   ```bash
   strace -p $PID
   ```
   输出将停在 `read(3, ...)` 永不返回。

### 1.4 修复验证

在父进程进入 `read()` 循环前补上 `close(fds[1]);`，重新编译运行。父进程读完数据后立即收到 `read() == 0`（EOF）并干净退出。回到
`labs/lab03_myshell/src/exec.c`，检查父进程在每次 `fork()` 后如何立刻调用 `close(pipe_fds[1])` 以防止多级管道挂起。

---

## 实验 2：僵尸进程堆积与 `Z` 状态内核观测（Zombie Leak）

### 2.1 故障根因剖析

子进程调用 `_exit()` 终止后，内核会立即释放它的用户态内存页、打开的文件描述符与信号处理表，但 **必须保留其内核
`task_struct` 槽位（仅记录 PID、退出码、资源使用统计 `rusage`）**，直到父进程调用 `wait()` / `waitpid()` 读取其退出状态。

- 处于“已死亡但未被父进程收尸”状态的进程即为 **僵尸进程（Zombie，状态码 `Z`）**。
- 僵尸进程虽然几乎不占内存，但会永久占据系统宝贵的 PID 号与内核进程表项，达到 `/proc/sys/kernel/pid_max` 或 `RLIMIT_NPROC`
  上限后整个系统将无法再 `fork()` 新进程！

### 2.2 故障复现代码（Bug 版本）

保存为 `/tmp/bug_zombie.c`：

```c
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

int main() {
    constexpr int child_count = 5;
    printf("Parent PID = %ld, spawning %d children without reaping...\n",
           (long)getpid(), child_count);

    for (int i = 0; i < child_count; ++i) {
        auto pid = fork();
        if (pid == 0) {
            _exit(i);
        }
    }

    // 父进程持续运行却既不调用 waitpid，也不安装 SIGCHLD 回收逻辑
    printf("Inspect zombies now with: ps -ef | grep defunct\n");
    constexpr unsigned int hold_seconds = 30;
    sleep(hold_seconds);
    return EXIT_SUCCESS;
}
```

### 2.3 排查演练步骤

1. 编译并后台启动：
   ```bash
   gcc-14 -std=c23 -Wall -Wextra -pedantic -g /tmp/bug_zombie.c -o /tmp/bug_zombie
   /tmp/bug_zombie &
   ```
2. 立即观测僵尸进程状态与 `/proc` 元数据：
   ```bash
   ps -eo pid,ppid,stat,comm | grep bug_zombie
   ```
   **关键证据**：你会看到 5 个状态为 `Z` 且命令名为 `[bug_zombie] <defunct>` 的僵尸子进程。
3. 读取其中一个僵尸子进程的 `/proc/<ZOMBIE_PID>/status`：
   ```bash
   grep -E '^(Name|State|PPid|VmSize)' /proc/<ZOMBIE_PID>/status
   ```
   注意： **`VmSize` 字段完全消失**（用户态虚拟内存已被内核彻底释放），但 `State: Z (zombie)` 与 `PPid` 仍保留在内核中。
4. 尝试用 `kill -9 <ZOMBIE_PID>` 清理僵尸进程： **现象**：僵尸进程 **纹丝不动**！因为它早已死亡，根本无法响应任何信号；唯一能清理它的方法是让父进程调用
   `waitpid()`，或者终止父进程（使其被 PID 1 / subreaper 领养并立即回收）。

### 2.4 可靠信号回收方案

在父进程中通过 `sigaction()` 注册 `SIGCHLD` 处理器，仅置位 `volatile sig_atomic_t` 标志（或在事件循环中直接调用），随后用
**`while (waitpid(-1, &status, WNOHANG) > 0)` 循环** 一次性收割所有同时退出的子进程（切忌只调用一次 `waitpid`
，因为标准信号不排队，多个子进程同时退出可能合并为单次 `SIGCHLD`！）。
对照阅读 `labs/lab03_myshell/src/jobs.c` 中的 `reap_zombies()` 与 `labs/lab03_myshell/src/main.c` 中的 `on_sigchld()`
实现。

---

## 实验 3：`SIGPIPE` 异常崩溃与异步信号安全（Async-Signal-Safety）

### 3.1 故障根因剖析

1. **`SIGPIPE` 静默杀手**：当进程向一个 **读端已全部关闭**的管道（或对端已关闭的 TCP Socket）调用 `write()` 时，内核不仅会让
   `write()` 返回 `-1`（`errno = EPIPE`），还会先向写入进程发送 `SIGPIPE` 信号。`SIGPIPE` 的默认动作是 **直接终止进程**
   ——这会导致服务端程序或 Shell 工具在下游提前退出（例如 `yes | head -n 5`）时意外崩溃。
2. **异步信号不安全死锁**：信号可能在主线程执行 `malloc()` 或 `printf()` 持有全局互斥锁（`arena lock` / `FILE *` 锁）的
   **任意一条机器指令之间**打断执行流。如果信号处理函数内部再次调用 `printf()` 或 `malloc()`，同一线程试图二次加锁同一把非递归互斥锁，将引发
   **100% 永久自死锁**！

### 3.2 故障复现代码（`/tmp/bug_sigpipe.c`）

> 以下代码重点复现 `SIGPIPE` 默认终止与 `SIG_IGN` 防护；异步信号安全设计可结合 `labs/lab03_myshell/src/main.c` 中的
> `on_sigchld()` 走读验证（见文末自测第 4 题）。

```c
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

int main(int argc, char *argv[]) {
    bool ignore_sigpipe = (argc > 1 && strcmp(argv[1], "--safe") == 0);
    if (ignore_sigpipe) {
        struct sigaction sa = {};
        sa.sa_handler = SIG_IGN;
        sigemptyset(&sa.sa_mask);
        (void)sigaction(SIGPIPE, &sa, nullptr);
    }

    int fds[2] = {-1, -1};
    if (pipe2(fds, O_CLOEXEC) < 0) {
        perror("pipe2");
        return EXIT_FAILURE;
    }

    // 关闭唯一读端，制造“断管”条件
    close(fds[0]);

    static constexpr char payload[] = "probe\n";
    auto written = write(fds[1], payload, sizeof(payload) - 1);
    if (written < 0) {
        printf("write() cleanly failed: errno=%d (%s)\n", errno,
               strerror(errno));
    }

    close(fds[1]);
    return EXIT_SUCCESS;
}
```

### 3.3 排查演练步骤

1. 编译并执行默认模式（未屏蔽 `SIGPIPE`）：
   ```bash
   gcc-14 -std=c23 -Wall -Wextra -pedantic -g /tmp/bug_sigpipe.c -o /tmp/bug_sigpipe
   /tmp/bug_sigpipe
   echo "Exit code: $?"
   ```
   **现象**：没有任何错误输出，程序直接被内核杀死，退出码为 **`141`**（`128 + 13`，其中 `13` 即 `SIGPIPE`）！
2. 启用 `--safe` 模式（通过 `sigaction` 忽略 `SIGPIPE`）：
   ```bash
   /tmp/bug_sigpipe --safe
   echo "Exit code: $?"
   ```
   **输出结果**：
   ```text
   write() cleanly failed: errno=32 (Broken pipe)
   Exit code: 0
   ```
   进程没有崩溃，而是优雅地捕获了 `EPIPE` 错误码。
3. 验证 `myshell` 管道中的 `SIGPIPE` 协作（先在仓库根目录执行
   `cmake -B build -G Ninja -DCMAKE_BUILD_TYPE=Debug -DCMAKE_C_COMPILER=gcc-14 && cmake --build build --target myshell -j`）：
   启动 `./build/bin/myshell`，运行：
   ```text
   myshell:/path$ yes | head -n 3
   ```
   观察：`head -n 3` 读完 3 行后立即关闭管道读端退出，上游 `yes` 收到内核恢复为 `SIG_DFL` 的 `SIGPIPE`
   并立刻终止，整个管道瞬间完成而不会无限卡死。

### 3.4 复现异步信号不安全死锁（`malloc`/`printf` 重入）

将以下代码保存为 `/tmp/bug_signal_deadlock.c`，亲眼复现在信号处理函数中调用 `malloc()`/`printf()` 触发的自死锁：

```c
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/time.h>
#include <unistd.h>

static void bad_handler(int) {
    /* [故意植入的 BUG]：malloc/free 与 printf 均非 Async-Signal-Safe！ */
    void *p = malloc(64);
    printf("in signal handler, p=%p\n", p);
    free(p);
}

int main() {
    struct sigaction sa = {};
    sa.sa_handler = bad_handler;
    sigemptyset(&sa.sa_mask);
    (void)sigaction(SIGALRM, &sa, nullptr);

    struct itimerval it = {
        .it_interval = {0, 200},
        .it_value = {0, 200},
    };
    (void)setitimer(ITIMER_REAL, &it, nullptr);

    for (unsigned long i = 0;; ++i) {
        void *q = malloc(128);
        if (q == nullptr) {
            _exit(1);
        }
        free(q);
        if ((i & 0xFFFFFUL) == 0) {
            static constexpr char dot = '.';
            (void)write(STDOUT_FILENO, &dot, 1);
        }
    }
}
```

编译并以 5 秒超时运行（卡死时可用 `gdb -batch -ex bt -p $(pgrep -n bug_signal_deadlock)` 亲眼看到主线程与 `bad_handler`
死锁在同一把 `malloc` / `_IO_flockfile` 锁上）：

```bash
gcc-14 -std=c23 -Wall -Wextra -pedantic -g /tmp/bug_signal_deadlock.c -o /tmp/bug_signal_deadlock
timeout 5 /tmp/bug_signal_deadlock; echo "Exit code: $?"  # 124 表示触发超时（已自死锁！）
```

### 3.5 清理临时文件

```bash
rm -f /tmp/bug_pipe_hang.c /tmp/bug_pipe_hang \
      /tmp/bug_zombie.c /tmp/bug_zombie \
      /tmp/bug_sigpipe.c /tmp/bug_sigpipe \
      /tmp/bug_signal_deadlock.c /tmp/bug_signal_deadlock
```

---

## 课后深度思考与自测

1. 在 `labs/lab03_myshell/src/exec.c` 中，为什么我们在 `fork()` 之后 **同时在父进程和子进程中都调用了
   `setpgid(pid, pgid)`**？如果只在子进程或只在父进程调用，会出现什么竞态条件？
2. 为什么交互式 Shell 必须通过 `sigaction()` 忽略 `SIGTTOU` 信号？如果不忽略它，当前台子进程退出后 Shell 调用
   `tcsetpgrp()` 试图夺回终端控制权时会发生什么？
3. 在 `labs/lab03_myshell/src/exec.c` 中，为什么 `cd`、`export`、`exit` 这类内建命令（Builtins）不能像 `ls` 一样通过
   `fork()` + `execvp()` 在子进程中执行？而在 `help | grep cd` 这种多级管道场景中，为什么又必须在子进程中执行？
4. 查阅 `man 7 signal-safety`，列出至少 5 个**异步信号安全（Async-Signal-Safe）**的系统调用，并解释为何
   `labs/lab03_myshell/src/main.c` 中的 `on_sigchld()` 仅修改 `volatile sig_atomic_t g_sigchld_pending` 而不直接调用
   `reap_zombies()` 或 `printf()`。

<details>
<summary>参考提示 / 答案</summary>

1. **父子双调 `setpgid`**：`fork()` 后父子调度顺序不确定。若仅在子进程调用，父进程可能抢先执行 `tcsetpgrp(tty, pgid)`
   失败；若仅在父进程调用，子进程可能抢先 `execvp()`，导致父进程 `setpgid` 返回 `EACCES`。（此外 `lab03_myshell` 还结合了
   `O_CLOEXEC` 同步屏障管道消除启动瞬间 `SIGTTIN` 竞态。）
2. **忽略 `SIGTTOU`**：前台作业接管终端后，Shell 暂时处于**后台进程组**。POSIX 规定后台进程组调用 `tcsetpgrp()` 会被内核发送
   `SIGTTOU` 并**暂停（Stop）**；因此交互式 Shell 必须忽略 `SIGTTOU`，才能在作业结束/暂停后安全夺回终端控制权。
3. **内建命令执行位置**：`cd`/`export`/`exit` 修改的是 **Shell 进程自身**的 CWD、环境变量和退出状态，若放子进程执行，子进程退出后父
   Shell 状态完全不受影响；而在 `help | grep cd` 管道中，各阶段需要并行连接匿名管道并在独立 FD 环境中运行，因此像外部命令一样在子进程中执行并用
   `_exit()` 结束。
4. **Async-Signal-Safety**：常见异步信号安全调用有 `write`、`_exit`、`waitpid`、`kill`、`close`、`sigprocmask`、`read` 等。
   `printf`/`malloc` 内部持有非递归锁，`reap_zombies()` 会更新全局作业表并可能打印消息，在信号处理器中直接调用会导致自死锁或数据结构撕裂；因此仅置位
   `volatile sig_atomic_t` 标志位，交由主循环同步收割。

</details>

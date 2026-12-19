# 阶段三（第九周）：Linux 信号机制、异步信号安全与作业控制

> **模块目标**：深入掌握 Linux 内核信号投递的完整状态机（待决位图、阻塞掩码、用户态跳板返回），精通现代可靠信号处理
> `sigaction()` 与 `sigprocmask()`，彻底避开异步信号不安全死锁，熟练运用 `volatile sig_atomic_t`、自管道（Self-Pipe）与 Linux
> 原生 `signalfd()`，并掌握交互式 Shell 的会话/进程组/终端前景控制机制。

---

## 1. Linux 内核信号投递生命周期

信号（Signal）是 Linux 内核向用户态进程发送的 **软件异步中断**。每个进程的 `task_struct` 内部都维护着三张核心信号状态表：

```
  信号产生源 (键盘 Ctrl+C / kill() / 硬件异常 SIGSEGV / 子进程退出 SIGCHLD)
                         │
                         ▼
+-------------------------------------------------------------------------+
|                    内核态 task_struct 信号状态机                          |
|                                                                         |
|  1. 待决位图 (pending bitmask):   [ 0 1 0 0 ... 1 ... ]  <-- 置位对应 bit |
|                                       │                                 |
|  2. 阻塞掩码 (blocked mask):      [ 0 0 0 0 ... 1 ... ]  (sigprocmask)   |
|     若该位为 1 -> 信号保持 Pending 暂不递送，直至解除阻塞!                  |
|                                       │ (该位为 0: 允许递送)              |
|  3. 处理器动作表 (sighand->action):                                       |
|     - SIG_DFL : 执行默认动作 (终止 / Core Dump / 忽略 / 暂停)              |
|     - SIG_IGN : 直接丢弃 (SIGKILL 与 SIGSTOP 无法被捕获或忽略!)            |
|     - Handler : 准备切换回用户态执行用户注册函数                           |
+-------------------------------------------------------------------------+
                         │
                         ▼ (内核从系统调用或中断返回 Ring 3 前夕)
+-------------------------------------------------------------------------+
|  用户态栈帧压入 ucontext + 跳板代码 -> 执行 handler(signo)                |
|  handler 返回 -> 触发 rt_sigreturn 系统调用 -> 恢复主流程被中断的寄存器     |
+-------------------------------------------------------------------------+
```

### 1.1 标准信号（`1..31`）与实时信号（`SIGRTMIN..SIGRTMAX`）

| 特性             | 标准信号（`1 ~ 31`）                                                                                          | 实时信号（`34 ~ 64`, `SIGRTMIN..SIGRTMAX`）                                     |
|:-----------------|:--------------------------------------------------------------------------------------------------------------|:--------------------------------------------------------------------------------|
| **内核存储结构** | 64 位待决位图 `sigset_t` 覆盖全部 1~31 标准信号与 34~64 实时信号；标准信号仅置位 bit                          | 同样置位 `sigset_t` 对应 bit，并额外挂入 `struct sigqueue` 链表队列保存每次发送 |
| **排队合并行为** | **不排队！** 同一信号在阻塞或处理期间多次到达，会**合并为 1 次**                                              | **严格排队！** 发送 N 次就投递 N 次（受 `RLIMIT_SIGPENDING` 上限约束）          |
| **附加数据**     | 无                                                                                                            | 支持通过 `sigqueue()` 携带 `union sigval`（整数或指针负载）                     |
| **典型工程警示** | 10 个子进程同时退出可能只触发 **1 次 `SIGCHLD`** -> 必须用 `while (waitpid(-1, ..., WNOHANG) > 0)` 循环收割！ | 适用于高精度 POSIX 定时器与异步 I/O 完成通知                                    |

---

## 2. 可靠信号处理：`sigaction()` 与 `sigprocmask()`

在 Linux 系统编程中， **所有信号处理必须统一通过 `sigaction()` 注册**，并配合 `sigprocmask()` 精确控制临界区的信号阻塞掩码。

### 2.1 `sigaction()` 核心标志详解

- `sa.sa_mask`：在信号处理函数 **执行期间**自动阻塞的额外信号集（当前被触发的信号自身默认已被阻塞，避免同信号重入）。
- `SA_RESTART`：若信号打断了慢速系统调用（如 `read`、`write`、`waitpid`、`accept`），处理函数返回后由内核 **自动重启**
  该系统调用，而不是返回 `-1`（`errno = EINTR`）。
- `SA_NOCLDSTOP`：专用于 `SIGCHLD`，仅在子进程 **终止**时触发 `SIGCHLD`，子进程被 `SIGSTOP`/`SIGTSTP` 暂停或 `SIGCONT`
  恢复时不发信号（注：支持作业控制的交互式 Shell 需要感知作业暂停状态，因此往往不设置 `SA_NOCLDSTOP`，或结合
  `waitpid(..., WUNTRACED)` 处理）。
- `SA_SIGINFO`：启用三参数签名 `void handler(int sig, siginfo_t *info, void *ucontext)`，可获取发送者 PID（`info->si_pid`
  ）、UID 与错误地址（`info->si_addr`）。

### 2.2 现代 C23 `sigaction()` + `sigprocmask()` 临界区保护范例

```c
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>

static volatile sig_atomic_t g_child_exited = 0;

// C23 支持在函数定义中省略未使用的形参名，零警告
static void on_sigchld(int) {
    g_child_exited = 1;
}

[[nodiscard]] bool install_sigchld_handler() {
    struct sigaction sa = {};
    sa.sa_handler = on_sigchld;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = SA_RESTART;
    return sigaction(SIGCHLD, &sa, nullptr) == 0;
}

// 经典竞态防护：在修改共享作业表前临时阻塞 SIGCHLD，操作完成后恢复旧掩码
void update_shared_table_safely() {
    sigset_t block_set = {};
    sigset_t old_set = {};
    sigemptyset(&block_set);
    sigaddset(&block_set, SIGCHLD);

    if (sigprocmask(SIG_BLOCK, &block_set, &old_set) == 0) {
        // --- 临界区开始：此时 SIGCHLD 即使到达也会在内核待决位图中排队 ---
        // ... 安全增删作业表项 ...
        // --- 临界区结束 ---
        (void)sigprocmask(SIG_SETMASK, &old_set, nullptr);
    }
}
```

---

## 3. 异步信号安全（Async-Signal-Safety）铁律与现代替代模式

### 3.1 为什么信号处理函数里绝对禁止调用 `printf()` 与 `malloc()`？

信号可能在 CPU 执行任意两条机器指令的缝隙中强行抢占当前线程：

```
主线程正常执行流                              异步信号抢占打断
  malloc(128)
    ├── lock(glibc_heap_arena_mutex)   [已持锁!]
    ├── 正在调整空闲链表指针 (半一致状态)
    │        │
    │        └── ───────► 收到 SIGINT / SIGCHLD，跳转进入用户 handler()
    │                        └── handler() 内部调用 printf() 或 malloc()
    │                              └── lock(glibc_heap_arena_mutex)
    │                                    └── 【同一线程二次请求非递归锁 -> 永久死锁!!】
    └── (永远无法返回执行 unlock)
```

只有 POSIX `man 7 signal-safety` 明确列出的函数（如 `write`、`_exit`、`kill`、`waitpid`、`sigprocmask`、`close`
）才允许在信号处理函数中调用！同时，如果在信号处理函数中调用了会修改 `errno` 的系统调用（如 `write`/`waitpid`），必须在入口保存
`int saved_errno = errno;` 并在退出前恢复 `errno = saved_errno;`！

### 3.2 三大工业级安全信号消费架构

| 模式                                     | 实现机制                                                                                                                   | 适用场景                                                     |
|:-----------------------------------------|:---------------------------------------------------------------------------------------------------------------------------|:-------------------------------------------------------------|
| **1. `volatile sig_atomic_t` 标志位**    | Handler 仅执行 `g_flag = 1;`；主循环检查并清零标志后在安全上下文处理                                                       | 交互式 Shell（如 `lab03_myshell`）、优雅退出控制             |
| **2. 自管道技巧（Self-Pipe Trick）**     | 提前用 `pipe2(fds, O_NONBLOCK \| O_CLOEXEC)` 建管道；Handler 向写端 `write()` 1 字节；主事件循环用 `poll`/`epoll` 监听读端 | 跨平台 UNIX 事件驱动网络服务器                               |
| **3. Linux 原生 `signalfd()`（推荐！）** | 用 `sigprocmask(SIG_BLOCK)` 屏蔽信号，创建 `signalfd`，把信号变成一个**普通可读文件描述符**                                | 现代 Linux 高并发 `epoll` Reactor 架构（彻底消灭异步回调！） |

#### 现代 C23 `signalfd()` 同步消费范例：

```c
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/signalfd.h>
#include <unistd.h>

int main() {
    sigset_t mask = {};
    sigemptyset(&mask);
    sigaddset(&mask, SIGINT);
    sigaddset(&mask, SIGTERM);

    // 第一步：必须先阻塞目标信号，防止其走默认动作杀死进程
    if (sigprocmask(SIG_BLOCK, &mask, nullptr) < 0) {
        perror("sigprocmask");
        return EXIT_FAILURE;
    }

    // 第二步：将阻塞信号集合绑定到一个可读文件描述符
    int sfd = signalfd(-1, &mask, SFD_CLOEXEC);
    if (sfd < 0) {
        perror("signalfd");
        return EXIT_FAILURE;
    }

    printf("PID=%ld waiting synchronously for SIGINT/SIGTERM...\n",
           (long)getpid());

    struct signalfd_siginfo info = {};
    auto n = read(sfd, &info, sizeof(info));
    if (n == (ssize_t)sizeof(info)) {
        // 这里处于完全正常的同步上下文，可以放心调用 printf / malloc / 锁！
        printf("Received signal %u from PID %u cleanly!\n", info.ssi_signo,
               info.ssi_pid);
    }

    close(sfd);
    return EXIT_SUCCESS;
}
```

---

## 4. 交互式 Shell 作业控制核心机制

交互式 Shell 之所以能让用户用 `Ctrl+C` 只杀掉前台命令（不杀 Shell 自身）、用 `Ctrl+Z` 挂起前台流水线并用 `fg`/`bg`
恢复，依靠的是以下 4 个内核机制的精密协作：

1. **进程组隔离（`setpgid` 与父子双调去竞态）**：
    - Shell 为每条新流水线创建一个独立进程组，组长即第一个子进程（`pgid = first_child_pid`）。
    - **关键竞态防护**：`fork()` 后操作系统调度顺序不确定！如果只在子进程调 `setpgid`，父进程可能先调用
      `tcsetpgrp(tty, pgid)` 而失败；如果只在父进程调 `setpgid`，子进程可能先执行了 `execvp()` 导致父进程 `setpgid` 返回
      `EACCES`。
    - **POSIX 标准解**： **父进程与子进程各自调用一次 `setpgid(pid, pgid)`**，谁先执行谁生效，后执行者安全忽略 `EACCES`/
      `ESRCH`！
2. **终端前台控制权移交（`tcsetpgrp`）**：
    - 内核终端驱动只向 **当前前台进程组**发送键盘信号：`Ctrl+C` -> `SIGINT`、`Ctrl+Z` -> `SIGTSTP`、`Ctrl+\` -> `SIGQUIT`。
    - 启动前台作业时，Shell 调用 `tcsetpgrp(STDIN_FILENO, job_pgid)` 移交控制权；作业退出或暂停后，Shell 调用
      `tcsetpgrp(STDIN_FILENO, shell_pgid)` 夺回控制权。
3. **后台进程读写终端保护（`SIGTTIN` / `SIGTTOU`）**：
    - 当后台进程组试图读取终端时，内核向其发送 `SIGTTIN` 并暂停它；试图修改终端属性或调用 `tcsetpgrp()` 时，内核向其发送
      `SIGTTOU`。
    - 因此， **交互式 Shell 必须自身忽略 `SIGINT`、`SIGQUIT`、`SIGTSTP`、`SIGTTIN`、`SIGTTOU`**，并在 `fork()`
      后的每个子进程中将它们全部重置为 `SIG_DFL`！
4. **恢复挂起作业（`SIGCONT`）**：
    - `fg %1`：先 `tcsetpgrp(tty, job->pgid)` 交出前台，再 `kill(-job->pgid, SIGCONT)` 唤醒整个进程组，随后
      `waitpid(-job->pgid, &status, WUNTRACED)` 阻塞等待。
    - `bg %1`：保持 Shell 在前台，直接 `kill(-job->pgid, SIGCONT)` 让作业在后台继续运行。

---

## 5. Java/Web 开发者心智转换对照：信号与生命周期钩子

| 维度               | Java / Spring Boot 视角                                                                                        | Linux Native C23 底层视角                                                                               |
|:-------------------|:---------------------------------------------------------------------------------------------------------------|:--------------------------------------------------------------------------------------------------------|
| **优雅停机钩子**   | `Runtime.getRuntime().addShutdownHook()` / Spring `@PreDestroy`（JVM 内部线程捕获 `SIGTERM` 后回调 Java 线程） | 直接使用 `sigaction()` 置位 `volatile sig_atomic_t`，或用 `signalfd()` 接入事件循环同步收尾             |
| **线程安全限制**   | ShutdownHook 运行在普通 Java 线程中，可任意打日志与分配对象                                                    | 传统信号处理函数打断当前线程任意指令，必须严格遵守 **Async-Signal-Safety**，严禁 `printf`/`malloc`/加锁 |
| **中断前台任务**   | IDE 停止按钮或 `Future.cancel(true)`                                                                           | 终端驱动向当前前台进程组广播 `SIGINT` / `SIGTSTP`，由 Shell 通过 `tcsetpgrp()` + `setpgid()` 精确隔离   |
| **批量控制子任务** | 维护任务列表逐一取消                                                                                           | 单个 `kill(-pgid, SIGTERM)` / `kill(-pgid, SIGCONT)` 原子作用于整条管道进程组                           |

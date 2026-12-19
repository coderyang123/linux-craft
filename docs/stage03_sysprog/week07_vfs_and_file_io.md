# 阶段三（第七周）：虚拟文件系统（VFS）与底层 POSIX 文件 I/O 深度剖析

> **模块目标**：透彻理解 Linux VFS 三级内核对象映射模型，彻底掌握无缓冲 POSIX 系统调用（`openat`/`read`/`write`/`lseek`/
> `fstat`）、短读写与 `EINTR` 重试范式、`O_CLOEXEC` 与 `fcntl` 控制、崩溃一致性的原子文件替换协议，以及目录遍历的现代 C23
> 工程实现。

---

## 1. Linux VFS 三级内核表架构全景

Linux 实现“一切皆文件”的基石是内核中的 **虚拟文件系统（Virtual File System, VFS）**。无论底层是 ext4 磁盘文件、`/proc`
伪文件、匿名管道还是 TCP Socket，用户态程序看到的永远只是一个非负整数—— **文件描述符（File Descriptor, fd）**。

在内核内部，一次文件打开操作贯穿 **三张核心数据结构表**：

```
  进程 A (PID 1001)                                  系统全局打开文件描述表                 内核 Inode 缓存表
+-------------------------+                        (Open File Description Table)         (Inode Table / Page Cache)
| files_struct -> fdtable |
|  fd 0 -> [tty]          |
|  fd 1 -> [tty]          |
|  fd 3 ----------------------+                    +----------------------------+        +--------------------------+
|  fd 4 ----------------------+------------------->| struct file #1             |        | struct inode (ino=88421) |
|  (dup2 共享同一项!)      |                       |  f_pos   = 1024 (偏移量)    |------->|  i_mode  = 0100644       |
+-------------------------+                        |  f_flags = O_RDWR|O_APPEND |   +--->|  i_size  = 65536         |
                                                   |  f_count = 3 (引用计数)     |   |    |  i_nlink = 1             |
  进程 B (PID 1002, fork自A)                        |  f_op    = &ext4_file_ops  |   |    |  i_mapping -> Page Cache |
+-------------------------+                        +----------------------------+   |    |  数据块指针 -> SSD 扇区   |
| files_struct -> fdtable |                                      ▲                  |    +--------------------------+
|  fd 3 ----------------------+----------------------------------+                  |
|  (fork 继承同一 struct file) |                                                     |
|  fd 5 ----------------------+                    +----------------------------+   |
+-------------------------+   +------------------->| struct file #2             |   |
                                                   |  f_pos   = 0 (独立偏移量!)  |---+
                                                   |  f_flags = O_RDONLY        |
                                                   |  f_count = 1               |
                                                   +----------------------------+
                                                   (进程 B 独立再次 open 同文件)
```

### 1.1 三级表项的职责与语义边界

| 层级                         | 内核结构                          | 作用域             | 核心属性                                                                              | 关键工程推论                                                                                                                                        |
|:-----------------------------|:----------------------------------|:-------------------|:--------------------------------------------------------------------------------------|:----------------------------------------------------------------------------------------------------------------------------------------------------|
| **第一级：进程文件描述符表** | `struct files_struct` / `fdtable` | **每进程私有**     | `fd` 编号、`FD_CLOEXEC` 标志、指向 `struct file` 的指针                               | `FD_CLOEXEC` 是 **fd 私有属性**；`dup2` 新建的 fd 不会继承原 fd 的 `FD_CLOEXEC`                                                                     |
| **第二级：系统打开文件描述** | `struct file`                     | **全系统共享**     | 当前读写偏移 `f_pos`、文件状态标志（`O_APPEND`、`O_NONBLOCK`）、引用计数 `f_count`    | 通过 `dup2()` 或 `fork()` 产生的多个 fd 指向**同一个 `struct file`**，它们**共享同一个读写偏移量 `f_pos`**！只有 `f_count` 归零时内核才真正释放资源 |
| **第三级：索引节点表**       | `struct inode`                    | **全文件系统唯一** | 权限 `i_mode`、大小 `i_size`、时间戳、硬链接数 `i_nlink`、Page Cache 映射 `i_mapping` | 两个进程分别独立调用 `open()` 打开同一文件时，各自拥有独立的 `struct file`（独立偏移量），但共享同一个 `struct inode` 与内核页缓存                  |

> **关键洞察**：理解这三级映射，你才能瞬间明白为什么：
> 1. `cmd > out.txt 2>&1` 必须把 `2>&1` 写在 `> out.txt` 之后（让 fd 2 指向 fd 1 刚刚打开的 `struct file`，从而共享偏移量而不互相覆盖）。
> 2. 删除一个仍被进程打开的日志文件（`rm app.log`）后磁盘空间没有立即释放：目录项（dentry）解绑使 `i_nlink` 归零，但只要还有进程持有
>    `struct file` 引用（`f_count > 0`），内核就会保留 `struct inode` 及其数据块，直到最后一个 fd 被 `close()`！

---

## 2. 无缓冲 POSIX I/O 核心系统调用

与 `<stdio.h>`（`fopen`/`fread`/`fwrite`）的用户态缓冲不同，POSIX 文件 I/O 系统调用直接与内核 VFS 交互：

| 系统调用          | 原型与关键参数                                                    | 底层行为说明                                                                                                                               |
|:------------------|:------------------------------------------------------------------|:-------------------------------------------------------------------------------------------------------------------------------------------|
| `openat` / `open` | `int openat(int dirfd, const char *path, int flags, mode_t mode)` | 相对 `dirfd`（或 `AT_FDCWD`）解析路径，避免多目录切换竞态与 TOCTOU 路径攻击；创建文件时需传 `O_CREAT` 与权限 `mode`（受 `umask` 掩码过滤） |
| `read`            | `ssize_t read(int fd, void *buf, size_t count)`                   | 从内核 Page Cache 或设备读取最多 `count` 字节；返回 `0` 表示 EOF，返回 `-1` 需检查 `errno`                                                 |
| `write`           | `ssize_t write(int fd, const void *buf, size_t count)`            | 将数据拷贝至内核 Page Cache（并非立刻落盘！）；返回实际写入字节数（可能小于 `count`）                                                      |
| `lseek`           | `off_t lseek(int fd, off_t offset, int whence)`                   | 修改 `struct file->f_pos`（`SEEK_SET` / `SEEK_CUR` / `SEEK_END`）；管道与 Socket 不支持寻址（返回 `ESPIPE`）                               |
| `fstat` / `stat`  | `int fstat(int fd, struct stat *st)`                              | 读取 `struct inode` 元数据（文件类型、大小、权限、硬链接数、mtime）；优先使用 `fstat(fd, ...)` 绑定已打开的 fd 防止路径被替换              |
| `close`           | `int close(int fd)`                                               | 解除进程 fd 表槽位并递减 `struct file->f_count`；写文件后应检查 `close()` 返回值以捕获延迟写回错误（如 NFS / 磁盘满 `ENOSPC`）             |

### 2.1 短读写（Short Read / Short Write）与 `EINTR` 防御循环

在系统级编程中， **绝对不能假设 `write(fd, buf, 4096)` 一次就写完 4096 字节，也不能假设 `read()` 一次就读满缓冲区！**
以下场景必然触发短读写或信号中断：

- 管道、终端、Socket 缓冲区仅有部分可用空间或数据；
- 阻塞读写期间进程捕获到信号（未设置 `SA_RESTART` 时系统调用返回 `-1` 且 `errno == EINTR`）；
- 单次大块读写触及内核单次传输上限（Linux 下单次 `read`/`write` 最多传输 `0x7ffff000` 字节）。

下面是用 **现代 C23** 编写的工业级完整读写封装（严格遵守指针类型安全，以 `const uint8_t *` / `uint8_t *` 推进字节偏移）：

```c
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include <errno.h>
#include <stddef.h>
#include <stdint.h>
#include <unistd.h>

[[nodiscard]] ssize_t write_all(int fd, const uint8_t *data, size_t len) {
    size_t total = 0;
    while (total < len) {
        auto n = write(fd, data + total, len - total);
        if (n < 0) {
            if (errno == EINTR) {
                continue; // 信号中断：安全重试
            }
            return -1;
        }
        total += (size_t)n;
    }
    return (ssize_t)total;
}

[[nodiscard]] ssize_t read_exact(int fd, uint8_t *buf, size_t len) {
    size_t total = 0;
    while (total < len) {
        auto n = read(fd, buf + total, len - total);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            return -1;
        }
        if (n == 0) {
            break; // 提前遇到 EOF，返回实际已读字节数
        }
        total += (size_t)n;
    }
    return (ssize_t)total;
}
```

---

## 3. `O_CLOEXEC` 与 `fcntl` 描述符精细控制

### 3.1 为什么每个 `open()` 都应该携带 `O_CLOEXEC`？

当进程执行 `fork()` 后紧接着调用 `execve()` 启动外部程序时，默认情况下所有已打开的文件描述符都会
**直接泄漏到子进程的新程序中**（包括数据库连接、配置文件、内部管道写端！）。

- 如果先 `open()` 再单独调用 `fcntl(fd, F_SETFD, FD_CLOEXEC)`，在多线程程序中两条系统调用之间存在 **TOCTOU（Time-Of-Check
  to Time-Of-Use）窗口**：若另一线程恰在此时 `fork()` + `exec()`，未设置 `FD_CLOEXEC` 的 fd 就会泄漏。
- 现代 Linux 工程规范要求： **在创建 fd 的同一时刻原子性地开启 close-on-exec**——使用 `open(..., O_CLOEXEC)`、
  `pipe2(fds, O_CLOEXEC)`、`fcntl(fd, F_DUPFD_CLOEXEC, min_fd)`、`accept4(..., SOCK_CLOEXEC)`。

### 3.2 `fcntl()` 的两类核心控制标志

切勿混淆 `F_GETFD`/`F_SETFD` 与 `F_GETFL`/`F_SETFL`——它们分别修改 **第一级表** 和 **第二级表**！

```c
// 1. 修改第一级表 (进程私有 fd 标志): FD_CLOEXEC
int fd_flags = fcntl(fd, F_GETFD);
if (fd_flags >= 0) {
    (void)fcntl(fd, F_SETFD, fd_flags | FD_CLOEXEC);
}

// 2. 修改第二级表 (struct file 共享状态标志): 开启 O_NONBLOCK
int fl_flags = fcntl(fd, F_GETFL);
if (fl_flags >= 0) {
    (void)fcntl(fd, F_SETFL, fl_flags | O_NONBLOCK);
}
```

> **陷阱警示**：由于 `O_NONBLOCK` 存放在第二级 `struct file` 中，如果你对标准输入 `STDIN_FILENO` 设置了 `O_NONBLOCK`
> 且它是继承自父终端的共享 `struct file`，父 Shell 的 stdin 也会突然变成非阻塞模式！

---

## 4. 崩溃一致性：原子文件替换（Atomic File Replacement）

直接用 `open("config.json", O_WRONLY | O_TRUNC)` 覆盖重要配置文件是 **严重的生产反模式**：若写入一半时进程崩溃或主机断电，原文件已经被截断为
0 字节，配置彻底损坏！

工业级做法（数据库、包管理器、配置中心通用协议）分为 **5 步**：

```
[1] 在目标同目录下 openat(dirfd, ".config.tmp.<pid>", O_WRONLY|O_CREAT|O_EXCL|O_CLOEXEC)
        │
        ▼
[2] write_all() 写完完整新内容
        │
        ▼
[3] fsync(tmp_fd) —— 强制把新文件的脏页与 inode 元数据刷入物理磁盘
        │
        ▼
[4] close(tmp_fd) && renameat(dirfd, tmp_name, dirfd, "config.json")
        │           (POSIX 保证同一挂载点内 rename 是完全原子的目录项切换!)
        ▼
[5] fsync(dirfd)  —— 强制把父目录的新目录项持久化到磁盘，防掉电回滚
```

下面是一段完整的 C23 原子落盘实现：

```c
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include <errno.h>
#include <fcntl.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

[[nodiscard]] static bool write_all_bytes(int fd, const uint8_t *buf, size_t len) {
    size_t written = 0;
    while (written < len) {
        auto n = write(fd, buf + written, len - written);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            return false;
        }
        written += (size_t)n;
    }
    return true;
}

[[nodiscard]] bool atomic_write_file(const char *dir_path,
                                     const char *target_name,
                                     const uint8_t *payload,
                                     size_t payload_len) {
    int dir_fd = open(dir_path, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (dir_fd < 0) {
        return false;
    }

    // 教学示例使用 getpid() 生成临时文件名；多线程/并发写同一目录时应改用 mkstemp() 保证唯一性
    char tmp_name[128] = {};
    (void)snprintf(tmp_name, sizeof(tmp_name), ".%s.tmp.%ld", target_name,
                   (long)getpid());

    constexpr mode_t file_mode = 0644;
    int fd = openat(dir_fd, tmp_name,
                    O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, file_mode);
    if (fd < 0) {
        close(dir_fd);
        return false;
    }

    bool ok = write_all_bytes(fd, payload, payload_len) && (fsync(fd) == 0);
    if (close(fd) < 0) {
        ok = false;
    }

    if (!ok) {
        (void)unlinkat(dir_fd, tmp_name, 0);
        close(dir_fd);
        return false;
    }

    if (renameat(dir_fd, tmp_name, dir_fd, target_name) < 0) {
        (void)unlinkat(dir_fd, tmp_name, 0);
        close(dir_fd);
        return false;
    }

    // 刷盘父目录元数据，确保 rename 目录项掉电不丢失
    bool dir_synced = (fsync(dir_fd) == 0);
    close(dir_fd);
    return dir_synced;
}
```

---

## 5. 目录扫描与元数据安全解析

遍历目录使用 `<dirent.h>` 的 `opendir()` / `readdir()` / `closedir()`（底层调用 Linux `getdents64` 批量系统调用以减少上下文切换）：

```c
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>

[[nodiscard]] bool list_directory_entries(const char *path) {
    auto dir = opendir(path);
    if (dir == nullptr) {
        fprintf(stderr, "opendir(%s): %s\n", path, strerror(errno));
        return false;
    }

    int dir_fd = dirfd(dir);
    for (;;) {
        errno = 0; // 必须在每次 readdir 前清零，以区分 EOF 与真实错误
        auto entry = readdir(dir);
        if (entry == nullptr) {
            if (errno != 0) {
                fprintf(stderr, "readdir(%s): %s\n", path, strerror(errno));
                closedir(dir);
                return false;
            }
            break; // 正常到达目录末尾
        }

        if (strcmp(entry->d_name, ".") == 0 ||
            strcmp(entry->d_name, "..") == 0) {
            continue;
        }

        struct stat st = {};
        if (fstatat(dir_fd, entry->d_name, &st, AT_SYMLINK_NOFOLLOW) == 0) {
            printf("%-24s  size=%lld bytes  mode=%04o\n", entry->d_name,
                   (long long)st.st_size, (unsigned int)(st.st_mode & 07777));
        }
    }

    closedir(dir);
    return true;
}
```

> **工程细节**：不要盲目依赖 `entry->d_type` 判断文件类型——部分文件系统（如 XFS 早期配置或部分网络文件系统）会返回
> `DT_UNKNOWN`。结合 `dirfd(dir)` 与 `fstatat(..., AT_SYMLINK_NOFOLLOW)` 既避免字符串拼接路径，又能保证 100%
> 跨文件系统准确且免疫符号链接竞态攻击。

---

## 6. Java/Web 开发者心智转换对照：文件 I/O 与持久化

| 维度             | Java / Spring Boot 视角                                                    | Linux Native C23 底层视角                                                                                                                                    |
|:-----------------|:---------------------------------------------------------------------------|:-------------------------------------------------------------------------------------------------------------------------------------------------------------|
| **文件句柄**     | `FileInputStream` / `FileChannel` 对象，由 GC 或 `try-with-resources` 回收 | 非负整型 `fd` 索引进程 `fdtable` -> `struct file` -> `struct inode`；必须显式 `close()` 防 fd 泄漏                                                           |
| **短读写与中断** | `InputStream.read()` 同样可能短读，但高层 `readNBytes()` 已隐藏循环与重启  | 必须显式编写 `while` 循环累加已读写字节数，并针对 `errno == EINTR` 重试                                                                                      |
| **强制刷盘**     | `FileChannel.force(true)`                                                  | `fsync(fd)` 刷数据与全部元数据；`fdatasync(fd)` 刷数据及检索数据必需的元数据（如文件大小、块指针），跳过非关键元数据（如 `mtime`/`atime`），常用于高性能 WAL |
| **原子替换配置** | `Files.move(tmp, target, ATOMIC_MOVE, REPLACE_EXISTING)`                   | 同目录 `openat(O_EXCL)` -> `write_all` -> `fsync` -> `renameat` -> `fsync(dirfd)`                                                                            |
| **FD 泄漏隔离**  | `ProcessBuilder` 内部由 JVM 自动标记子进程关闭非标准 fd                    | 必须在 `open`/`pipe2`/`fcntl` 阶段主动加 `O_CLOEXEC`，杜绝描述符泄漏到 `execve` 子进程                                                                       |

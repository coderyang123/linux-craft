# 阶段一（第二周）：I/O 重定向、文本处理三剑客与 Modern C23 开发环境

> **模块目标**：从 Linux 内核文件描述符表（FD Table）与管道环形缓冲区出发，透彻理解标准 I/O 重定向与管道机制；精通 `grep`/
> `sed`/`awk` 日志与系统指标分析；完成 Ubuntu 24.04 Modern C23 工具链搭建与 `tmux`/`ssh`/`git` 终端工程工作流。

---

## 1. 标准 I/O 与文件描述符（FD）内核机制

在 Linux 中，每个进程启动时，内核都会为其维护一张 **文件描述符表（`struct files_struct` 中的 `fd_array`）**
。文件描述符本质上只是一个非负整数数组下标，默认前 3 个槽位被约定为标准流：

- **`0` (`STDIN_FILENO`)**：标准输入（`stdin`），默认指向当前终端键盘。
- **`1` (`STDOUT_FILENO`)**：标准输出（`stdout`），默认指向当前终端屏幕。
- **`2` (`STDERR_FILENO`)**：标准错误（`stderr`），默认也指向当前终端屏幕，但与 `stdout` 独立，且默认无行缓冲（立即输出）。

```text
进程 PCB (task_struct)
  └── files_struct (每进程独立 FD 表)        内核打开文件表 (struct file)       底层对象 (inode / 设备)
      +------+-------------------+          +---------------------------+      +----------------------+
      | fd 0 | 指针 (stdin)      | -------> | struct file (O_RDONLY)    | ---> | /dev/pts/0 (终端键盘)  |
      +------+-------------------+          +---------------------------+      +----------------------+
      | fd 1 | 指针 (stdout)     | -------> | struct file (O_WRONLY)    | ---> | /dev/pts/0 (终端屏幕)  |
      +------+-------------------+          +---------------------------+      +----------------------+
      | fd 2 | 指针 (stderr)     | ---+---> | struct file (O_WRONLY)    | ---> | /dev/pts/0 (终端屏幕)  |
      +------+-------------------+    |     +---------------------------+      +----------------------+
      | fd 3 | (按需 open 分配)  |    |
      +------+-------------------+    └── 重定向 `> app.log 2>&1` 后，fd 1 和 fd 2 指向同一个 struct file！
```

### 1.1 重定向操作符全景与底层 `dup2` 语义

Shell 在 `fork()` 子进程后、`execve()` 执行目标程序 **之前**，通过 `open()` + `dup2()` 修改子进程的 FD 表完成重定向。

| 语法                  | 含义                      | 内核动作拆解                                                       |
|:----------------------|:--------------------------|:-------------------------------------------------------------------|
| `cmd > file`          | 覆盖写入 `stdout`         | `open("file", O_WRONLY\|O_CREAT\|O_TRUNC, 0666)` -> `dup2(fd, 1)`  |
| `cmd >> file`         | 追加写入 `stdout`         | `open("file", O_WRONLY\|O_CREAT\|O_APPEND, 0666)` -> `dup2(fd, 1)` |
| `cmd < file`          | 从文件读取 `stdin`        | `open("file", O_RDONLY)` -> `dup2(fd, 0)`                          |
| `cmd 2> err.log`      | 仅重定向 `stderr`         | `open("err.log", ...)` -> `dup2(fd, 2)`                            |
| `cmd > all.log 2>&1`  | 合并 `stdout` 与 `stderr` | 先改 `fd 1` 指向 `all.log`，再 `dup2(1, 2)` 让 `fd 2` 复制 `fd 1`  |
| `cmd &> all.log`      | Bash 简写合并输出         | 等价于 `cmd > all.log 2>&1`                                        |
| `cmd >/dev/null 2>&1` | 静默丢弃全部输出          | 写入内核字符黑洞设备 `/dev/null`（写入恒成功且直接丢弃）           |

#### 经典生产陷阱：为什么重定向顺序至关重要？

Shell **严格按从左到右的顺序**解析重定向并执行 `dup2()`：

```text
场景 A (正确): cmd > app.log 2>&1
  初始状态: fd1 -> tty,     fd2 -> tty
  步骤 1 (> app.log):       fd1 -> app.log, fd2 -> tty
  步骤 2 (2>&1):            fd1 -> app.log, fd2 -> app.log   ✓ 两者均写入 app.log

场景 B (错误): cmd 2>&1 > app.log
  初始状态: fd1 -> tty,     fd2 -> tty
  步骤 1 (2>&1):            fd1 -> tty,     fd2 -> tty       (此时 fd1 仍指向 tty!)
  步骤 2 (> app.log):       fd1 -> app.log, fd2 -> tty       ✗ 错误流仍输出到终端!
```

### 1.2 Here-Document (`<<`) 与 Here-String (`<<<`)

在自动化脚本生成配置文件或传递多行文本给 `stdin` 时，务必区分 **带引号**与 **不带引号**的定界符：

```bash
# 不带引号 <<EOF：展开变量 $VAR 与命令替换 $(...)
cat <<EOF > /tmp/service.conf
host=${HOSTNAME}
generated_at=$(date +%F)
EOF

# 带单引号 <<'EOF'：纯字面量，禁用一切变量展开与转义（生成含 $ 符号的脚本/awk/nginx 配置必备！）
cat <<'EOF' > /tmp/nginx_snippet.conf
location /api/ {
    proxy_set_header X-Real-IP $remote_addr;
}
EOF

# Here-String <<<：将单行字符串作为 stdin 喂给命令（避免多余的子进程 echo | ...）
read -r major minor <<< "23 2024"
```

---

## 2. 匿名管道（Pipe）与内核环形缓冲区原理

管道 `cmd1 | cmd2` 是 Unix 哲学“小工具组合”的灵魂。它 **绝不会创建临时磁盘文件**，而是由内核在内存伪文件系统 `pipefs`
中开辟一块 **固定容量的环形缓冲区（Ring Buffer）**。

```text
                          Linux 内核空间 (pipefs)
                  +----------------------------------------+
                  |  内核管道环形缓冲区 (默认 64 KiB)        |
                  |  16 × 4 KiB 内存页 (PIPE_DEF_BUFFERS)   |
                  |  [ 读指针 read_pos ---> 写指针 write_pos ] |
                  +----------------------------------------+
                       ▲                              │
         write(fd=1)   │                              │   read(fd=0)
       (满时写进程阻塞)  │                              │ (空时读进程阻塞)
+----------------------+------+                +------+----------------------+
|  进程 1: grep "ERR" app.log |                |  进程 2: awk '{...}'        |
|  fd 1 -> pipe 写端           |                |  fd 0 -> pipe 读端           |
+-----------------------------+                +-----------------------------+
```

### 管道的 4 条核心内核行为（面试与排错高频点）

1. **并发执行而非串行**：Shell 同时 `fork` 出 `cmd1` 和 `cmd2`，两者并行运行在 CPU 上，数据以流式方式边产生边消费，无需等待
   `cmd1` 结束。
2. **天然背压（Backpressure）**：
    - 当缓冲区写满（Linux x86-64 默认 64 KiB）时，`cmd1` 的 `write()` 系统调用自动挂起睡眠，直到 `cmd2` 消费腾出空间。
    - 当缓冲区为空时，`cmd2` 的 `read()` 自动阻塞等待新数据。
3. **优雅结束（EOF）**：只有当 **所有**持有写端的进程都关闭了写端 FD，读端在读完剩余缓冲数据后才会收到 `read() == 0`（EOF）。
4. **管道破裂（`SIGPIPE`）**：若读端提前退出（例如 `cat huge.log | head -n 5` 中 `head` 读满 5 行就退出），内核会向继续写入的
   `cmd1` 发送 **`SIGPIPE` 信号**，默认立即终止 `cmd1`，避免无意义的 CPU 浪费。（在 `set -o pipefail` 下，`SIGPIPE` 会返回退出码
   `141 = 128 + 13`，写脚本时需注意！）

---

## 3. 文本处理“三剑客”生产级实战

在 Linux 服务器排查线上故障、分析数 GB 日志或解析 `/proc` 指标时，合理组合 `grep`、`sed`、`awk` 能以接近原生 C 的速度完成流式处理。

### 3.1 `grep`：高速正则过滤引擎

```bash
# 1. 扩展正则 (-E)：同时匹配 ERROR 或 FATAL，显示行号 (-n) 并带上下文前后 2 行 (-C 2)
grep -En -C 2 'ERROR|FATAL' /var/log/syslog

# 2. PCRE 零宽断言 (-P) + 仅输出匹配片段 (-o)：精准提取耗时字段值（不含前缀 latency=）
grep -oP '(?<=latency=)[0-9.]+(?=ms)' access.log

# 3. 递归搜索源码 (-rn)，排除构建目录与版本库
grep -rn --exclude-dir={.git,build} 'craft_str_append' labs/

# 4. 反向过滤 (-v) 去除空行和注释行，快速查看配置文件有效内容
grep -Ev '^\s*(#|$)' /etc/ssh/sshd_config
```

### 3.2 `sed`：流式编辑与原地替换

`sed` 逐行读入 **模式空间（Pattern Space）**，应用编辑脚本后输出，内存占用恒为 $O(1)$（单行级别），可轻松处理 10 GB 文件。

```bash
# 1. 只打印第 100 到 120 行 (-n 抑制默认输出，p 打印匹配行)
sed -n '100,120p' app.log

# 2. 按时间窗口截取日志（两个正则构成行范围）
sed -n '/2026-11-25 14:00/,/2026-11-25 14:15/p' app.log

# 3. 替换定界符技巧：路径含 '/' 时改用 '|' 或 '#' 避免反斜杠地狱
sed 's|/var/www/html|/srv/craft-kv|g' nginx.conf

# 4. 原地修改并保留备份 (-i.bak)
sed -i.bak 's/^#Port 22/Port 2222/' /tmp/sshd_config.test
```

### 3.3 `awk`：列式处理与实时聚合引擎

`awk` 本质是一门面向记录与字段的图灵完备语言。其执行模型由三段组成：

```text
BEGIN { 仅执行一次：初始化分隔符 FS、变量 }
/条件/ { 逐行执行：访问 $0(整行)、$1..$NF(各列)、NR(行号) }
END   { 全部行读完后执行一次：汇总均值、直方图、Top 统计 }
```

#### 实战案例 A：统计 Nginx/HTTP 日志各状态码分布与平均耗时

假设日志格式为：`2026-11-25T10:01:02Z GET /api/kv 200 12.4ms`

```bash
awk '
{
    status = $4
    # 剥离末尾 "ms" 转为数值
    lat = $5 + 0
    count[status]++
    total_lat += lat
    if (lat > max_lat) { max_lat = lat; slow_url = $3 }
}
END {
    printf "=== HTTP 日志聚合分析 (总请求: %d) ===\n", NR
    for (s in count) {
        printf "HTTP %s : %6d 次 (%.1f%%)\n", s, count[s], count[s] * 100.0 / NR
    }
    if (NR > 0) {
        printf "平均耗时: %.2f ms | 最慢接口: %s (%.2f ms)\n", total_lat / NR, slow_url, max_lat
    }
}
' access.log
```

#### 实战案例 B：直接解析 `/proc/meminfo` 计算真实内存使用率

```bash
awk '
/^MemTotal:/     { total = $2 }
/^MemAvailable:/ { avail = $2 }
END {
    used = total - avail
    printf "Used: %.1f MiB / %.1f MiB (%.1f%%)\n", used / 1024, total / 1024, used * 100.0 / total
}
' /proc/meminfo
```

#### 实战案例 C：三剑客联合管道找出 5xx 报错 Top 5 接口

```bash
grep -E ' 50[0-9] ' access.log \
  | awk '{print $3}' \
  | sort \
  | uniq -c \
  | sort -rn \
  | head -n 5
```

---

## 4. Ubuntu 24.04 Modern C23 工具链搭建与验证

本课程全程基于 **Ubuntu 24.04 LTS (WSL2 或原生 Linux)** 与 **纯 ISO C23 (`-std=c23`)** 标准。

### 4.1 一键安装完整系统开发工具链

```bash
sudo apt update && sudo apt install -y \
    build-essential \
    gcc-14 clang-19 clang-tidy-19 \
    cmake ninja-build pkg-config \
    gdb valgrind binutils strace ltrace \
    tmux git curl
```

> **为什么同时安装 `gcc-14` 与 `clang-19` / `clang-tidy-19`？**
> - Ubuntu 24.04 默认的 `gcc` 是 GCC 13.3，仅支持 `-std=c2x` 且缺少 `<stdckdint.h>` 等 C23 特性；必须显式使用 **`gcc-14`**
>   （或 Clang 19+）才能完整支持 `-std=c23`（含 `nullptr`、`constexpr`、`auto`、`typeof`、`enum : uint8_t`、`{}`、数字分隔符 `'`
>   与 `<stdckdint.h>`）。
> - **关于 const-preserving `strchr` / `strrchr` / `strstr` / `memchr`（WG14 N3020）**：该特性属于 **C 标准库（glibc
>   2.43+）** 改动，而非 `gcc-14` 编译器自身特性！在 Ubuntu 24.04 自带的 **glibc 2.39** 上，`strchr(const_ptr, '=')` 仍返回
>   `char *`；需在 glibc 2.43+ 环境中才能得到 `const char *` 并在修改结果时触发编译错误。
> - 后续第 5 周将使用 `clang-tidy-19` 进行 C23 静态代码分析，同时 `clang-19` 可用于双编译器交叉验证。Ubuntu 24.04 官方
>   `noble-updates/universe` 源已直接提供 `clang-19` 与 `clang-tidy-19`（如需代码格式化或 LSP 索引，也可按需加装
>   `clang-format-19`、`clangd-19`）；**切勿**误装无版本号的默认元包 `clang` / `clang-tidy`（它们指向 `18.x`，尚未支持 C23
>   `constexpr`，直接解析本仓库头文件会报错）。

### 4.2 将 GCC 14 设为默认编译器（可选推荐）

```bash
sudo update-alternatives --install /usr/bin/gcc gcc /usr/bin/gcc-14 100
gcc --version
```

或者在 CMake 配置时显式指定 C 编译器，不修改全局默认（本仓库为纯 C23 工程，无需指定 C++ 编译器）：

```bash
cmake -B build -G Ninja -DCMAKE_C_COMPILER=gcc-14
# 或使用已安装的 Clang 19 交叉验证
cmake -B build-clang -G Ninja -DCMAKE_C_COMPILER=clang-19
```

### 4.3 Modern C23 最小冒烟测试

```bash
cat <<'EOF' > /tmp/c23_smoke.c
#include <stdint.h>
#include <stdio.h>

enum Status : uint8_t {
    STATUS_OK = 0,
    STATUS_ERR = 1,
};

[[nodiscard]] static enum Status check_val(int v) {
    constexpr int THRESHOLD = 1'000;
    return v >= THRESHOLD ? STATUS_OK : STATUS_ERR;
}

int main() {
    auto ptr = nullptr;
    int buf[4] = {};
    static_assert(sizeof(enum Status) == 1);
    [[maybe_unused]] auto st = check_val(buf[0]);
    printf("Modern C23 OK! ptr=%p, buf[0]=%d\n", (const void *)ptr, buf[0]);
    return 0;
}
EOF

gcc-14 -std=c23 -Wall -Wextra -Werror -pedantic /tmp/c23_smoke.c -o /tmp/c23_smoke && /tmp/c23_smoke
rm -f /tmp/c23_smoke.c /tmp/c23_smoke
```

### 4.4 运行自动化环境自检脚本

```bash
chmod +x labs/lab01_sys_inspect/env_bootstrap_check.sh
./labs/lab01_sys_inspect/env_bootstrap_check.sh
```

> **WSL2 关键性能提示**：务必将代码仓库存放在 Linux 原生 ext4 文件系统（如 `/home/<user>/...`），**切勿**放在 `/mnt/c/...`。跨
> 9P 协议挂载盘编译大型 C/C++ 项目，I/O 延迟会暴增 10 倍以上且容易引发文件权限位异常。

---

## 5. Linux 终端工程效率工作流

### 5.1 `tmux` 终端复用器架构与高频指令

远程 SSH 断线时，终端会向前台进程发送 `SIGHUP` 导致编译或实验中断。`tmux` 通过 **C/S 后台守护架构** 让会话脱离当前 SSH
连接持续存活：

```text
tmux Server (后台常驻守护进程)
  └── Session: linux-craft
       ├── Window 0 [code]   : Pane 0 (编辑/阅读) | Pane 1 (cmake & ctest)
       └── Window 1 [debug]  : Pane 0 (gdb 调试)  | Pane 1 (htop / strace 监控)
```

| 操作                     | 命令 / 快捷键（默认前缀 `Ctrl-b`） |
|:-------------------------|:-----------------------------------|
| 新建命名会话             | `tmux new -s craft`                |
| 脱离当前会话（后台保持） | `Ctrl-b` 然后按 `d`                |
| 列出并重新挂载会话       | `tmux ls` / `tmux attach -t craft` |
| 左右分屏 / 上下分屏      | `Ctrl-b %` / `Ctrl-b "`            |
| 窗格间切换               | `Ctrl-b` + 方向键                  |
| 新建窗口 / 切换窗口      | `Ctrl-b c` / `Ctrl-b 0..9`         |
| 滚动查看历史输出         | `Ctrl-b [`（`q` 退出复制模式）     |

### 5.2 `ssh` 免密认证与主机别名配置

```bash
# 1. 生成高安全性 Ed25519 密钥对
ssh-keygen -t ed25519 -C "dev@linux-craft"

# 2. 推送公钥到目标 Linux 服务器
ssh-copy-id -i ~/.ssh/id_ed25519.pub user@192.168.1.50

# 3. 在 ~/.ssh/config 中配置别名与保活（权限必须为 600）
cat <<'EOF' >> ~/.ssh/config
Host lab-box
    HostName 192.168.1.50
    User carl
    IdentityFile ~/.ssh/id_ed25519
    ServerAliveInterval 60
EOF
chmod 600 ~/.ssh/config
```

### 5.3 `git` Conventional Commits 工程提交规范

本仓库建议统一采用 **Conventional Commits**，让每次阶段实验演进清晰可追溯：

```text
<type>(<scope>): <简明祈使句摘要>

常用 type:
  feat     新增功能或实验模块   例: feat(lab02): implement dynamic string and generic vec in C23
  fix      修复 Bug 或内存隐患  例: fix(lab02): avoid realloc(ptr, 0) UB on empty vector shrink
  docs     理论文档与排错指南   例: docs(stage01): add week02 io redirection and toolchain guide
  test     补充单元测试或压测   例: test(lab02): add cli parser edge-case assertions
  refactor 重构且不改变外部行为  例: refactor(lab02): unify error reporting with CraftErr enum
  chore    构建脚本与工具链维护  例: chore(cmake): enable compile_commands.json export
```

---

## 6. Java/Web 开发者心智转换对照：流、管道与工程环境

| 维度                | Java / Web 开发视角                                   | Linux Native 底层视角                                                                                   |
|:--------------------|:------------------------------------------------------|:--------------------------------------------------------------------------------------------------------|
| **标准输出与错误**  | `System.out` / `System.err` 或 Logback Appender 抽象  | 进程 FD 表的 1 号 / 2 号槽位，重定向本质是子进程 `execve` 前调用 `dup2()` 修改指针                      |
| **数据流水线**      | Java `Stream.filter().map()` 在单进程堆内存中串联对象 | `cmd1 \| cmd2` 是多进程并发 + 内核 64 KiB `pipefs` 环形缓冲区 + 自动背压与 `SIGPIPE`                    |
| **日志/文本分析**   | 写脚本或导入 ELK/Kibana 后查询                        | 零部署直接用 `grep`/`sed`/`awk` 以 $O(1)$ 内存流式扫描 GB 级日志                                        |
| **构建与 IDE 依赖** | Maven/Gradle + IntelliJ 一体化托管 SDK 与依赖         | 工具链解耦：编译器（GCC/Clang）+ 构建生成器（CMake/Ninja）+ 调试器（GDB/Sanitizer）+ 终端复用（`tmux`） |

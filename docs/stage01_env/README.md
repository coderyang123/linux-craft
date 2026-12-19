# 阶段一：Linux 命令行、系统底层认知与开发环境基建（第 1~2 周）

> **阶段定位**：打通 Linux 用户态与内核态的底层心智模型，掌握防御性 Shell 工程化脚本、I/O 管道机制、文本分析三剑客，并完成面向
> **Modern C23 (ISO/IEC 9899:2024)** 的高标准 Linux 开发环境搭建。

---

## 本阶段学习导航

### 核心理论文档

|    周次     | 主题                                     | 核心知识点                                                                                                                                 | 文档链接                                                                     |
|:-----------:|:-----------------------------------------|:-------------------------------------------------------------------------------------------------------------------------------------------|:-----------------------------------------------------------------------------|
| **Week 01** | Linux 体系结构、FHS 与内核虚拟文件系统   | Ring 0/3 特权级切换、系统调用代价、FHS 规范、`/proc` & `/sys` 伪文件系统、权限位运算与 `umask`、`set -euo pipefail`                        | [week01_linux_architecture_and_fhs.md](week01_linux_architecture_and_fhs.md) |
| **Week 02** | I/O 重定向、文本三剑客与 Modern C23 环境 | FD 0/1/2 与 `dup2` 重定向顺序、匿名管道内核环形缓冲区、`grep`/`sed`/`awk` 日志指标提取、Ubuntu 24.04 C23 工具链、`tmux`/`ssh`/`git` 工作流 | [week02_shell_text_and_dev_env.md](week02_shell_text_and_dev_env.md)         |

---

### 阶段实验与排错实战 (`labs/lab01_sys_inspect/`)

| 文件                 | 用途说明                                                                                                                                      | 链接                                                                          |
|:---------------------|:----------------------------------------------------------------------------------------------------------------------------------------------|:------------------------------------------------------------------------------|
| **系统巡检脚本**     | 解析 `/proc/cpuinfo`、`/proc/meminfo`、`/proc/loadavg`、磁盘 Inode 与 Top 5 进程，输出结构化 Markdown 报告（支持 `-o <path>` 指定输出路径）   | [sys_inspect.sh](../../labs/lab01_sys_inspect/sys_inspect.sh)                 |
| **C23 环境自检脚本** | 一键检测 WSL2/原生 Linux 内核、GCC/Clang 纯净 C23 编译能力、CMake (>= 3.25)、Ninja/Make、GDB/`clang-tidy-19`/Valgrind，并给出缺失工具安装指引 | [env_bootstrap_check.sh](../../labs/lab01_sys_inspect/env_bootstrap_check.sh) |
| **实战排错手册**     | 亲手复现未定义变量灾难与管道假成功故障，验证防御性编程开关                                                                                    | [debug_exercise.md](../../labs/lab01_sys_inspect/debug_exercise.md)           |

---

## 快速上手指令

```bash
# 1. 运行系统巡检脚本并查看报告（可用 -o /tmp/report.md 指定路径）
chmod +x labs/lab01_sys_inspect/sys_inspect.sh
./labs/lab01_sys_inspect/sys_inspect.sh -o /tmp/sys_report.md

# 2. 运行 Modern C23 开发环境与工具链自检
chmod +x labs/lab01_sys_inspect/env_bootstrap_check.sh
./labs/lab01_sys_inspect/env_bootstrap_check.sh
```

---

## 阶段一通关验收标准

- [ ] 能不查资料画出 Linux 用户态（Ring 3）经 `syscall` 进入内核态（Ring 0）与 VFS/procfs 的交互路径。
- [ ] 能清晰解释 `MemAvailable` 与 `MemFree` 的本质差异，以及 `cmd > out.log 2>&1` 和 `cmd 2>&1 > out.log` 的底层区别。
- [ ] 能用一条 `awk`/`grep`/`sed` 管道从服务端访问日志中统计各状态码分布与慢请求 Top N。
- [ ] 本地 Ubuntu 24.04（或 WSL2）运行 `env_bootstrap_check.sh` 全部核心项 **PASS**，具备
  `-std=c23 -Wall -Wextra -pedantic` 编译与 GDB 调试能力。
- [ ] 熟悉 `tmux` 多窗格开发与 Conventional Commits 规范提交。

---

**返回总览**：[Linux-Craft 课程主页](../../README.md) ·
**下一阶段**：[阶段二：C 底层心智、Modern C23、ELF 二进制与构建系统](../stage02_build/README.md)

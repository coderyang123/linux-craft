# 阶段一实战排错演练：Bash 防御性编程与典型生产故障排查

> **实验目标**：通过亲手制造 2 种典型的高危系统脚本故障（未初始化变量灾难、管道假成功）并完成 `sys_inspect.sh` 巡检脚本验证，掌握
> `set -euo pipefail` 与防御性脚本编写原则。

---

## 实验 1：未定义变量导致静默越界与灾难

### 场景模拟

假设一段用于定期清理构建缓存的脚本：

```bash
#!/bin/bash
TARGET_CACHE_DIR=$TEMP_PATH/build_cache
rm -rf $TARGET_CACHE_DIR/*
```

如果环境变量 `TEMP_PATH` 没有被设置（未定义），`$TEMP_PATH/build_cache` 会被替换成 **`/build_cache`**
（不会变成空字符串，但同样指向了根目录下的非预期路径！）。而如果脚本直接写成 `rm -rf $TEMP_PATH/*` 或
`rm -rf $TARGET_CACHE_DIR/` 且变量为空，展开结果就会变成 `rm -rf /*` 或 `rm -rf /`，造成灾难性误删！

### 演练步骤

1. 在命令行中测试未开启 `-u` 的行为：
   ```bash
   bash -c 'echo "Target: [$UNDEFINED_VAR]"; echo "继续执行危险操作..."'
   ```
   **现象**：Bash 仅仅将 `$UNDEFINED_VAR` 替换为空字符串，并继续执行下一行，完全无警告。
2. 开启 `-u`（nounset）的防御表现：
   ```bash
   bash -c 'set -u; echo "Target: [$UNDEFINED_VAR]"; echo "不应执行到此"'
   ```
   **输出结果**：
   ```text
   bash: line 1: UNDEFINED_VAR: unbound variable
   ```
   脚本在引用变量瞬间直接崩溃阻断，保护了系统！

---

## 实验 2：管道隐蔽错误吞噬（Pipefail 缺失）

### 场景模拟

在备份或数据处理流水线中：

```bash
cat /proc/non_existent_file | grep "key" | wc -l
```

这里 `cat` 试图读取一个根本不存在的文件，必然失败（退出码 1）。但是通过管道传递给 `grep` 和 `wc -l` 后：

```bash
cat /proc/non_existent_file | grep "key" | wc -l
echo "Exit Code: $?"
```

**现象**：打印出的退出码是 `0`！因为默认情况下，Bash 管道只保留 **最后一个命令（`wc -l`）的退出码**，前面的严重失败被完全掩盖！

### 演练步骤

使用 `set -o pipefail` 建立防御：

```bash
bash -c 'set -o pipefail; cat /proc/non_existent_file 2>/dev/null | grep "key" | wc -l; echo "Exit Code: $?"'
```

**输出结果**：退出码为 `1`。只要流水线中有任何环节失败，整体立即判定为失败。

---

## 实验 3：定位并修复未加引号路径与缺失 `set -euo pipefail` 故障 + `sys_inspect.sh` 验证

### 故障复现（含空格路径 + 吞错）

编写一个有缺陷的模拟巡检脚本 `/tmp/buggy_inspect.sh`（故意漏掉 `set -euo pipefail` 且未给变量加双引号）：

```bash
mkdir -p "/tmp/my report dir"
cat <<'EOF' > /tmp/buggy_inspect.sh
#!/usr/bin/env bash
OUT_DIR=$1
echo "ok" > $OUT_DIR/report.md   # BUG 1: 未加引号，遇到空格会被拆成多个参数！
cat /proc/does_not_exist | grep Mem > /dev/null  # BUG 2: 缺少 set -o pipefail，失败被静默吞掉！
echo "脚本虚假成功退出!"
EOF
chmod +x /tmp/buggy_inspect.sh
/tmp/buggy_inspect.sh "/tmp/my report dir"
echo "Exit Code: $?"
```

**修复与验证**：

1. 加上 `set -euo pipefail` 与变量双引号 `OUT_DIR="$1"`、`echo "ok" > "${OUT_DIR}/report.md"`，再次运行即可在参数缺失或管道失败时立即报错退出。
2. 对照阅读并使用 `labs/lab01_sys_inspect/sys_inspect.sh`（已内置 `set -euo pipefail`、`trap cleanup EXIT` 以及
   `-o <path>` 输出选项）：

```bash
chmod +x labs/lab01_sys_inspect/sys_inspect.sh
./labs/lab01_sys_inspect/sys_inspect.sh -o /tmp/sys_report.md
cat /tmp/sys_report.md
```

### 清理实验产物

```bash
rm -rf /tmp/buggy_inspect.sh "/tmp/my report dir" /tmp/sys_report.md labs/lab01_sys_inspect/report_*.md
```

### 课后思考与自测

1. 为什么读取可用内存时，应该看 `MemAvailable` 而非 `MemFree`？两者在包含 Page Cache 时的物理意义有何不同？
2. 如果你在 `/proc/loadavg` 中看到 15 分钟负载是 8.5，而你的 CPU 是 4 核，说明系统处于什么状态？

<details>
<summary>参考提示 / 答案</summary>

1. `MemFree` 只统计完全空闲的物理页；而 Linux 会主动用空闲内存充当 Page Cache / Buffers / 可回收 Slab 缓存加速文件
   I/O，这些内存在应用需要时可被内核立即回收。`MemAvailable` 是内核估算的不触发 Swap 即可立即可用的真实物理内存（含
   `MemFree` 与大部分可回收缓存），因此监控真实可用余量必须看 `MemAvailable`。
2. Linux 平均负载（Load Average）统计的是单位时间内处于 **`R`（可运行/排队等待 CPU）** 与 **`D`（不可中断睡眠，通常是等待磁盘/块
   I/O）** 状态的平均任务数。4 核 CPU 的 15 分钟负载持续为 8.5（约为核数的 2.1 倍），说明系统长期处于**过载饱和**状态，需进一步排查
   `vmstat`/`iostat`/`pidstat` 判断瓶颈是 CPU 争抢还是 I/O 等待。

</details>

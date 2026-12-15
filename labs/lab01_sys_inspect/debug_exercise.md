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

如果环境变量 `TEMP_PATH` 没有被设置（未定义），变量替换结果将是：
`TARGET_CACHE_DIR=/build_cache` 或直接为空！如果写成 `rm -rf $TARGET_CACHE_DIR/` 且变量为空，直接执行的就是 `rm -rf /`
，瞬间清空根目录！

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

## 实验 3：`sys_inspect.sh` 脚本验证与排错

### 验证任务清单

1. 授予执行权限：
   ```bash
   chmod +x labs/lab01_sys_inspect/sys_inspect.sh
   ```
2. 执行脚本并观测输出：
   ```bash
   ./labs/lab01_sys_inspect/sys_inspect.sh
   ```
3. 检查生成的 Markdown 报告文件内容：
   ```bash
   cat labs/lab01_sys_inspect/report_*.md
   ```

### 课后思考与自测

1. 为什么读取可用内存时，应该看 `MemAvailable` 而非 `MemFree`？两者在包含 Page Cache 时的物理意义有何不同？
2. 如果你在 `/proc/loadavg` 中看到 15 分钟负载是 8.5，而你的 CPU 是 4 核，说明系统处于什么状态？

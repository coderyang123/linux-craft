# 阶段二（第五周）：Modern CMake 工程化构建与 Sanitizers 实战猎虫

> **本节核心问题**：
> 1. 上周只有 2 个 `.c` 文件，手敲 `gcc` 还能忍；如果项目有 50 个 `.c`、10 个子模块、还要切换 Debug/Release/ASan/UBSan
>    并接入单元测试，怎么管理？
> 2. C 语言不带运行时数组越界检查和 GC，写错一个字节可能几小时后才在无关位置崩溃——怎么在开发阶段就用编译器和 Sanitizers 把
>    99% 的内存 Bug 抓现行？

本节配套的两个实验场全部位于 [exercises/w05_cmake_sanitizers/](../../labs/lab02_craft_utils/exercises/w05_cmake_sanitizers/)。

---

## 1. 为什么需要 CMake + Ninja？先搞清二者的分工

很多人刚接触 CMake 会困惑：“CMake 和 Make / Ninja 有啥区别？为什么编译要敲两条命令（`cmake -B ...` 和
`cmake --build ...`）？”

- **痛点**：手工敲 `gcc a.c b.c c.c ...` 每次改动 1 个文件就得全量重编；即使手写 `Makefile`，只要改动了一个被 20 个 `.c`
  包含的 `.h` 头文件，手写依赖极易漏编导致 ABI 错乱，而且跨编译器（GCC/Clang）、切构建模式（Debug/Release/ASan）维护成本极高。
- **正确分工**：
    - **CMake 是“元构建系统（构建脚本生成器）”**：它不亲自调用 `gcc`，而是读你的 `CMakeLists.txt`，自动扫描编译器、推导 `.h`
      头文件依赖图，在构建目录里生成底层构建文件（如 `build.ninja` 或 `Makefile`）和 `compile_commands.json`。
    - **Ninja 是“高速并行构建执行器”**：读 `build.ninja`，精准判断哪些 `.c`/`.h` 被改过，只增量重编受影响的 `.o` 并并行跑满
      CPU 核心。

```text
CMakeLists.txt (你写的声明式工程蓝图)
       │
       ▼  第 1 步 配置 (Configure): cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Debug
build/build.ninja  +  build/compile_commands.json
       │
       ▼  第 2 步 构建 (Build):     cmake --build build -j
build/lib/*.a  +  build/bin/*
       │
       ▼  第 3 步 测试 (Test):      ctest --test-dir build --output-on-failure -V
```

> **重要工程习惯：Out-of-Source 构建**
> 永远把构建产物放到独立的 `-B build` / `-B build-asan` / `-B build-release` 目录中，绝不在源码目录原地生成 `.o`
> 和缓存文件。想彻底重来，直接 `rm -rf build` 即可，源码树永远一尘不染。

---

## 2. Target 思维与 `PUBLIC` / `PRIVATE`：亲手破坏一次就永久记住

Modern CMake（>= 3.25）的核心是 **Target 思维**：把每个库和可执行文件当作独立的 Target（对象），把头文件路径、编译选项和依赖库全部作为属性绑定到具体
Target 上，避免全局配置互相污染。

### 动手实验 1：亲手体验 `PUBLIC` vs `PRIVATE` 的真实报错

先构建并运行我们准备好的极简双 Target
工程 [exercises/w05_cmake_sanitizers/CMakeLists.txt](../../labs/lab02_craft_utils/exercises/w05_cmake_sanitizers/CMakeLists.txt)
（一个静态库 `greet` + 一个调用它的可执行程序 `greet_app`）：

```bash
cmake -S labs/lab02_craft_utils/exercises/w05_cmake_sanitizers \
      -B /tmp/w05_cmake -G Ninja -DCMAKE_BUILD_TYPE=Debug
cmake --build /tmp/w05_cmake
ctest --test-dir /tmp/w05_cmake --output-on-failure -V
```

打开 [CMakeLists.txt](../../labs/lab02_craft_utils/exercises/w05_cmake_sanitizers/CMakeLists.txt)，盯住这两段：

```cmake
add_library(greet STATIC src/greet.c)

target_include_directories(greet
    PUBLIC
        ${CMAKE_CURRENT_SOURCE_DIR}/include
)

target_compile_options(greet
    PRIVATE
        -Wall -Wextra -Wpedantic
)

add_executable(greet_app src/app.c)
target_link_libraries(greet_app PRIVATE greet)
```

- **`PUBLIC`**：`greet` 自己编译需要 `include/`，**所有链接 `greet` 的调用方（`greet_app`）也会自动继承 `-I.../include`**
  ！注意我们根本没给 `greet_app` 写过 `target_include_directories`，但 `app.c` 直接就能 `#include "greet.h"`！
- **`PRIVATE`**：只作用于当前 Target 自己，不向外污染（比如 `greet` 的内部编译告警或 `src/` 私有头文件，不强加给外部消费者）。
- **`INTERFACE`**：自己不需要编译（比如纯头文件库），只传递给链接它的消费者。

**现在亲手破坏它**：把 `target_include_directories(greet PUBLIC ...)` 里的 `PUBLIC` 临时改成 `PRIVATE`，再执行
`cmake --build /tmp/w05_cmake`！你会立刻看到：

```text
src/app.c:1:10: fatal error: greet.h: No such file or directory
```

因为 `greet` 自己的 `greet.c` 编译通过了，但 `include/` 不再向 `greet_app` 传播！看懂之后把 `PRIVATE` 改回 `PUBLIC`
再编一次通过。

### 看懂本仓库的 `CMakeLists.txt` 架构

现在打开仓库根目录 [CMakeLists.txt](../../CMakeLists.txt)
和 [labs/lab02_craft_utils/CMakeLists.txt](../../labs/lab02_craft_utils/CMakeLists.txt)，你会发现每一行都能对号入座：

- `set(CMAKE_C_STANDARD 23)` + `CMAKE_C_STANDARD_REQUIRED ON` + `CMAKE_C_EXTENSIONS OFF`：锁定纯 ISO C23（对应 `-std=c23`
  ，而非 GNU 方言 `-std=gnu23`）。
- `set(CMAKE_EXPORT_COMPILE_COMMANDS ON)`：自动生成 `build/compile_commands.json`，里面记录了每个 `.c` 的完整编译命令，供
  CLion、`clangd` 和 `clang-tidy-19` 精准做代码跳转和静态分析。
- `option(CRAFT_ENABLE_ASAN ...)`：通过 `-DCRAFT_ENABLE_ASAN=ON` 一键给所有 Target 注入
  `-fsanitize=address,undefined -fno-omit-frame-pointer`（注意：编译器和链接器两处都要加 `-fsanitize=...`！）。
- `add_test(NAME lab02_m1_err COMMAND test_craft_utils err)`：把单测注册给 CTest，之后就可以用
  `ctest --test-dir build -R lab02_m1_err -V` 精准筛选运行单个 Milestone。

---

## 3. 三道质量防线：亲手用 `bug_zoo.c` 读懂每一行 Sanitizer 报告

现代 C 工程绝不靠“肉眼盯代码找内存 Bug”，而是建立三道自动防线：

### 3.1 第一道防线：严格编译警告（零成本拦截）

| 编译选项        | 实际帮你拦截什么 Bug                                                                                            |
|:----------------|:----------------------------------------------------------------------------------------------------------------|
| `-Wall -Wextra` | 忽略 `[[nodiscard]]`、未初始化变量、有符号/无符号混比、漏 `switch` 分支、明显的同函数 UAF（`-Wuse-after-free`） |
| `-Wpedantic`    | 禁止 `void *` 指针算术等非标准 GNU 扩展，确保 GCC 与 Clang 行为一致                                             |
| `-Werror`       | 在 CI 或严格自测时把所有警告当成编译错误，守住零警告基线                                                        |
| `-Wshadow`      | 捕获内层变量意外遮蔽外层同名变量                                                                                |
| `-Wformat=2`    | 严格检查 `printf`/`snprintf` 占位符和参数类型不匹配（比如用 `%d` 打印 `size_t`）                                |

### 3.2 第二道防线：Sanitizers 运行时猎虫（动手运行 `bug_zoo.c`！）

普通编译运行 C 程序时，越界写 1 个字节或读取已 `free` 的内存 **往往不会当场崩溃**，它会悄悄破坏堆元数据，直到 10
分钟后在完全无关的地方炸掉。

**AddressSanitizer (ASan) + LeakSanitizer (LSan) + UndefinedBehaviorSanitizer (UBSan)** 由编译器直接往机器码里插桩：

- **ASan 核心原理**：在虚拟地址空间划分 **1:8 影子内存（Shadow Memory）**——每 **8 字节**应用内存对应 **1 字节**
  影子状态码，同时在每次堆/栈分配两侧放置投毒 **红区（Redzone）**。每次内存读写前，插桩指令查一下
  `Shadow[(addr >> 3) + Offset]`：
    - `00`：这 8 字节全部合法可访问；
    - `01..07`：仅前 `k` 字节合法（例如 `malloc(4)` 的后 4 字节不可访问）；
    - `fa`：堆红区（Heap Redzone），一碰就报 `heap-buffer-overflow`；
    - `fd`：`free()` 后送入隔离区（Quarantine）的已释放堆块，一碰就报 `heap-use-after-free`！
- **为什么必须加 `-fno-omit-frame-pointer -g -O1`**：`-g` 保留文件名与行号，`-fno-omit-frame-pointer` 保留栈帧寄存器
  `%rbp`，让 Sanitizer 能极速打印出精准完整的调用栈。

> **立即动手：编译并逐个触发 4 类经典 Bug！**
> 源码位于 [bug_zoo.c](../../labs/lab02_craft_utils/exercises/w05_cmake_sanitizers/bug_zoo.c)（Ubuntu 24.04 默认 `gcc` 为
> 13.3，请显式使用 `gcc-14`）：
> ```bash
> gcc-14 -std=c23 -Wall -Wextra -pedantic -Werror -g -O1 \
>     -fsanitize=address,undefined -fno-omit-frame-pointer \
>     labs/lab02_craft_utils/exercises/w05_cmake_sanitizers/bug_zoo.c \
>     -o /tmp/w05_cmake/bug_zoo
>
> /tmp/w05_cmake/bug_zoo ok
> /tmp/w05_cmake/bug_zoo heap-overflow
> /tmp/w05_cmake/bug_zoo uaf
> /tmp/w05_cmake/bug_zoo leak
> UBSAN_OPTIONS=print_stacktrace=1:halt_on_error=1 /tmp/w05_cmake/bug_zoo signed-overflow
> ```

**学会像资深工程师一样逐行读懂这 4 份真实报告**：

#### 报告 1：堆缓冲区越界 (`heap-overflow`)

```text
ERROR: AddressSanitizer: heap-buffer-overflow on address 0x502000000020
WRITE of size 1 at 0x502000000020 thread T0
    #0 ... in trigger_heap_overflow .../bug_zoo.c:29         <-- 案发现场：第 29 行写入了 1 字节
    #1 ... in main .../bug_zoo.c:94                          <-- main 第 94 行调用 trigger_heap_overflow()
0x502000000020 is located 0 bytes after 16-byte region [0x502000000010,0x502000000020)
allocated by thread T0 here:
    #1 ... in trigger_heap_overflow .../bug_zoo.c:23         <-- 这块 16B 内存最初在第 23 行 malloc(N)
Shadow bytes around the buggy address:
=>0x502000000000: fa fa 00 00[fa]fa fa fa ...
                  ▲▲ ▲▲ ▲▲ ▲▲ ▲▲
                  │  │  │  │  └─ [fa] 括号标出犯罪字节！紧贴 16B 合法区右侧的堆红区！
                  │  │  └──┴──── 两个 00 = 2 * 8 = 16 字节合法区 [0x10, 0x20)
                  └──┴────────── 左侧堆红区
```

看那行 `=>0x502000000000: fa fa 00 00[fa]fa`——你第一次亲眼看到“1 影子字节 = 8 应用字节”的精准映射：`00 00` 是 16 字节，第
16 号下标 `buf[16]` 正好一脚踩在方括号里的 `[fa]` 上！

#### 报告 2：释放后使用 (`uaf`)

```text
ERROR: AddressSanitizer: heap-use-after-free on address 0x502000000010
READ of size 4 at 0x502000000010 thread T0
    #0 ... in trigger_uaf .../bug_zoo.c:51       <-- 谁在死后读取它（第 51 行）
    #1 ... in main .../bug_zoo.c:99              <-- main 第 99 行调用 trigger_uaf()
freed by thread T0 here:
    #1 ... in release_int .../bug_zoo.c:36       <-- 谁在之前 free(q) 释放了它（第 36 行）
    #2 ... in trigger_uaf .../bug_zoo.c:49       <-- trigger_uaf 第 49 行调用 release_int(p)
previously allocated by thread T0 here:
    #1 ... in trigger_uaf .../bug_zoo.c:41       <-- 它最初在第 41 行 malloc 申请的
=>0x502000000000: fa fa[fd]fa fa fa ...          <-- [fd] = Freed heap region!
```

ASan 一次性把**“出生 -> 死亡 -> 诈尸”三条完整调用栈**拍在你脸上！哪怕它们跨越了 5 个文件，30 秒就能定位根因。

#### 报告 3：内存泄漏 (`leak`)

```text
ERROR: LeakSanitizer: detected memory leaks
Direct leak of 64 byte(s) in 1 object(s) allocated from:
    #0 ... in malloc ...
    #1 ... in trigger_leak .../bug_zoo.c:56
    #2 ... in main .../bug_zoo.c:104
SUMMARY: AddressSanitizer: 64 byte(s) leaked in 1 allocation(s).
```

在 Linux x86-64 上，`-fsanitize=address` **自动开启 LSan**。程序退出前它扫描寄存器/栈/全局变量，把所有没人指向的孤儿堆块连同当初
`malloc` 的行号全部列出来。

#### 报告 4：有符号整数溢出 (`signed-overflow`)

```text
.../bug_zoo.c:68:14: runtime error: signed integer overflow: 2147483647 + 1 cannot be represented in type 'int'
    #0 ... in add_signed .../bug_zoo.c:68
    #1 ... in trigger_signed_overflow .../bug_zoo.c:75
    #2 ... in main .../bug_zoo.c:109
```

加上 `UBSAN_OPTIONS=print_stacktrace=1:halt_on_error=1`，UBSan 不仅报行号，还会打印堆栈并立刻以非零状态码退出（避免测试误判通过）。

> **重要提醒**：Sanitizers 仅用于 Debug/测试/压测排查，性能开销约 2x 且消耗更多虚拟内存；**ASan 与 TSan（线程竞态检测，第 5
> 阶段用）不能同时开启**。正式发布构建（`-DCMAKE_BUILD_TYPE=Release`）不带 Sanitizer，享受 100% 原生零开销性能。

### 3.3 第三道防线：静态分析 `clang-tidy-19`

有了 CMake 生成的 `build/compile_commands.json`，`clang-tidy-19` 会直接按真实编译参数构建
AST，扫描潜在逻辑陷阱与性能问题。仓库根目录已配好 [.clang-tidy](../../.clang-tidy) 规则文件：

```bash
# 先确保已配置过常规 build 目录（生成 build/compile_commands.json）
cmake -B build -G Ninja -DCMAKE_BUILD_TYPE=Debug

# 扫描 lab02 源码（或扫描 solutions/lab02_craft_utils/src/*.c 对比）
clang-tidy-19 -p build labs/lab02_craft_utils/src/*.c
```

> **说明**：输出末尾若出现 `Suppressed N warnings (N in non-user code)`，表示系统头文件 `/usr/include/...`
> 的无关噪音已被自动屏蔽，只要你的 `.c`/`.h` 没有告警即算通过。此外，仓库 `.clang-tidy` 已关闭不适用于 Linux glibc 的 Annex
> K
> 检查（`DeprecatedOrUnsafeBufferHandling`，glibc 明确不实现 `memcpy_s`）以及对 C 惯用签名误报过多的
> `easily-swappable-parameters`。

---

## 4. 本节通关检查点

1. 已亲手把 `w05_cmake_sanitizers/CMakeLists.txt` 里的 `PUBLIC` 改成 `PRIVATE` 触发一次头文件找不到错误，再改回 `PUBLIC`
   恢复通过。
2. 已亲手编译运行 `bug_zoo` 的全部 4 个故障模式，并能指着报告说明 `00`、`fa`、`fd` 各自代表什么含义。
3. 清理临时目录：
   ```bash
   rm -rf /tmp/w05_cmake
   ```

现在，你已经补齐了 C 内存模型、Modern C23、GCC/ELF/链接以及 CMake/Sanitizers 全部底层拼图—— **该真正动手写代码了**！

---

**上一节**：[第 04 周：GCC 四阶段编译链、ELF 解剖与动静态链接实战](week04_gcc_compilation_and_elf.md) · **下一节**：[第 06 周：
`lab02_craft_utils` TDD 实战任务书](week06_lab02_design_and_debug.md)

# 阶段二：C 底层心智、Modern C23、ELF 二进制与构建系统（第 3~6 周）

> **阶段定位**：先把“学过 C 语法但看不透内存和编译链接”的断层彻底补齐，再用 **Modern C23** 建立防错习惯，打通从 `.c` 源码到
> ELF 可执行文件、动态链接与 Modern CMake + Sanitizers 的完整工具链，最后 **亲手从零实现**一个通过 ASan/UBSan 零错误体检的模块化基础库
> `lab02_craft_utils`。
>
> **工具链提醒**：Ubuntu 24.04 默认的 `gcc` 是 GCC 13.3（仅支持 `-std=c2x`，缺少 `<stdckdint.h>`）；本阶段全部命令均需显式使用
> **`gcc-14`**（或 Clang 19+）。
>
> **练习模式**：本阶段是全仓库唯一的 **TDD 留空骨架阶段**（`labs/lab02_craft_utils/src/*.c` 初始测试为红，写绿后对照
> `solutions/lab02_craft_utils/` 复盘）。

---

## 一、开始前先看：如何学这一阶段（千万不要只看文章！）

系统编程看十遍概念图，不如亲手编一次代码、撞一次报错、用工具看一眼真实内存和二进制。本阶段已重构为 **“微实验观察 + TDD
亲手写代码”** 的动手闭环：

```text
[1] 带着具体问题读一节教程
         │
         ▼
[2] 编译运行 exercises/ 里对应的微实验，并按提示“故意改错”看真实报错/内存/汇编
         │
         ▼
[3] 回到教程，对照真实输出理解底层原理（不再凭空背概念）
         │
         ▼
[4] 在 labs/lab02_craft_utils/src/ 的 TODO 骨架中按 Milestone 写代码，把测试从红跑绿
         │
         ▼
[5] 开启 ASan + UBSan 体检通过后，再去 solutions/lab02_craft_utils/ 对照参考实现复盘
```

---

## 二、本阶段完整学习路线

| 顺序  | 模块                                                                   | 你要解决的核心问题                                                                                                                   | 配套动手材料                                                                        | 文档链接                                                                       |
|:-----:|:-----------------------------------------------------------------------|:-------------------------------------------------------------------------------------------------------------------------------------|:------------------------------------------------------------------------------------|:-------------------------------------------------------------------------------|
| **1** | **Week 03（上）**<br>C 语言底层心智补基<br>（建议作为独立预备周）      | 指针步长、小端序、二级指针 `T**`、数组退化、`const` 规则、内存四区、结构体对齐、`.h`/`.c` 翻译单元与 `static`、`va_list`             | `exercises/w03a_c_bootcamp/`<br>（3 个独立可运行实验）                              | [week03a_c_fundamentals_bootcamp.md](week03a_c_fundamentals_bootcamp.md)       |
| **2** | **Week 03（下）**<br>Modern C23 工程防错<br>（对应 `w03b_modern_c23`） | 为什么用 C23？如何用 `nullptr`/`static constexpr`/`[[nodiscard]]`/`ckd_add`/`typeof_unqual` 与所有权契约把运行时崩溃前置到编译期     | `exercises/w03b_modern_c23/`<br>（`c23_tour.c` 实战 + 踩雷验证）                    | [week03_modern_c23_core.md](week03_modern_c23_core.md)                         |
| **3** | **Week 04**<br>GCC 编译链与 ELF 解剖                                   | 一行 `gcc` 背后发生了什么？`.o` 怎么重定位？为什么 64KB `.bss` 占磁盘 0 字节？静态库顺序坑、`.so` + `RUNPATH`、以及 GDB 实拍 PLT/GOT | `exercises/w04_elf_lab/`<br>（双文件 `calc.c` + `main.c` 全程解剖）                 | [week04_gcc_compilation_and_elf.md](week04_gcc_compilation_and_elf.md)         |
| **4** | **Week 05**<br>Modern CMake 与 Sanitizers                              | CMake 与 Ninja 的分工、`PUBLIC` vs `PRIVATE` 实测、逐行读懂 ASan 越界/UAF、LSan 泄漏、UBSan 溢出报告与 `clang-tidy-19`               | `exercises/w05_cmake_sanitizers/`<br>（CMake 实验场 + `bug_zoo.c` 四合一靶场）      | [week05_modern_cmake_and_sanitizers.md](week05_modern_cmake_and_sanitizers.md) |
| **5** | **Week 06**<br>`lab02_craft_utils` TDD 实战                            | 按 5 个 Milestone 亲手实现 `err` / `str` / `vec` / `log` / `cli`，让测试逐个从红变绿，并通过 ASan+UBSan 与排错演练                   | `labs/lab02_craft_utils/`（留空骨架）<br>`solutions/lab02_craft_utils/`（参考实现） | [week06_lab02_design_and_debug.md](week06_lab02_design_and_debug.md)           |

> **文件与目录命名说明**：`week03a_c_fundamentals_bootcamp.md`（对应 `exercises/w03a_c_bootcamp/`）建议作为进入 C23 前的
> **独立预备周**学习；`week03_modern_c23_core.md`（即第 03 周·下）保留原文件名以保持外部链接稳定，其对应实验目录对称命名为
> `exercises/w03b_modern_c23/`。

---

## 三、仓库目录说明：练习区 vs 参考答案区

为了避免“打开代码发现答案已经全写好了、测试上来就全绿”，阶段二明确区分了 **你的工作区**和 **参考实现区**：

```text
labs/lab02_craft_utils/                 # 【你的实战工作区】
├── CMakeLists.txt                      # 注册了 5 个分阶段 CTest + 1 个全量 CTest
├── exercises/                          # 第 3~5 周所有独立可运行的微实验代码
│   ├── w03a_c_bootcamp/                # C 底层补基微实验（字节/指针/二级指针/内存分布/对齐）
│   ├── w03b_modern_c23/                # Modern C23 特性一站式实验
│   ├── w04_elf_lab/                    # GCC 四阶段 / ELF / 重定位 / .a / .so / PLT-GOT 实验
│   └── w05_cmake_sanitizers/           # Modern CMake 实验场 + Sanitizers bug_zoo 靶场
├── include/craft_utils/*.h             # 已定义好的公共头文件与函数契约
├── src/{err,str,vec,log,cli}.c         # 留空骨架（含 TODO 提示，可直接零警告编译，测试初始为红）
├── tests/test_utils.c                  # 完整单元测试（支持按模块运行：err/str/vec/log/cli/all）
└── debug_exercise.md                   # 链接顺序 / ASan / UBSan 三合一排错实战

solutions/lab02_craft_utils/            # 【标准参考实现】完成 Milestone 后用于 diff 复盘
```

---

## 四、常用构建与验证命令速查

### 1. 日常开发（默认构建你的 `labs/lab02_craft_utils` 练习代码）

```bash
# 首次配置常规 Debug 构建（建议始终在仓库根目录执行；也可用 cmake --preset starter-debug）
cmake -B build -G Ninja -DCMAKE_BUILD_TYPE=Debug -DCMAKE_C_COMPILER=gcc-14

# 编译 lab02 静态库与测试程序
cmake --build build --target test_craft_utils -j

# 按 Milestone 逐个跑测试（写完一个模块，跑绿一个！）
ctest --test-dir build -R lab02_m1_err --output-on-failure -V
ctest --test-dir build -R lab02_m2_str --output-on-failure -V
ctest --test-dir build -R lab02_m3_vec --output-on-failure -V
ctest --test-dir build -R lab02_m4_log --output-on-failure -V
ctest --test-dir build -R lab02_m5_cli --output-on-failure -V

# 全部 5 个模块写完后运行总测试
ctest --test-dir build -R lab02_craft_utils_test --output-on-failure -V
```

### 2. 开启 ASan + UBSan 严格内存体检（强烈建议每个 Milestone 都跑一遍）

```bash
cmake -B build-asan -G Ninja -DCMAKE_BUILD_TYPE=Debug -DCMAKE_C_COMPILER=gcc-14 -DCRAFT_ENABLE_ASAN=ON
cmake --build build-asan --target test_craft_utils -j
ctest --test-dir build-asan -R lab02_m2_str --output-on-failure -V
```

### 3. 构建并验证官方参考实现（复盘或排查环境问题时使用）

```bash
cmake -B build-sol -G Ninja -DCMAKE_BUILD_TYPE=Debug -DCMAKE_C_COMPILER=gcc-14 -DCRAFT_USE_SOLUTIONS=ON -DCRAFT_ENABLE_ASAN=ON
cmake --build build-sol --target test_craft_utils -j
ctest --test-dir build-sol -R lab02_ --output-on-failure -V
```

---

## 五、阶段二通关验收标准

- [ ] 亲手编译、运行并改错验证了 `exercises/` 下的全部微实验（能解释小端序、二级指针、数组退化、结构体 Padding、`.o` 重定位、
  `.bss` 占 0 字节磁盘、`.a` 顺序陷阱与 PLT/GOT）。
- [ ] 在 `labs/lab02_craft_utils/src/` 中独立完成了全部 5 个 Milestone，`lab02_craft_utils_test` 在常规 Debug 与 **ASan +
  LSan + UBSan** 模式下均 **0 警告、0 错误、0 泄漏** 通过。
- [ ] 通过 `clang-tidy-19 -p build labs/lab02_craft_utils/src/*.c` 静态分析检查，并与 `solutions/lab02_craft_utils/src/`
  完成一次逐文件 `diff` 复盘。
- [ ] 完整完成了 [debug_exercise.md](../../labs/lab02_craft_utils/debug_exercise.md) 中的 3 项故障复现与根因排查。

---

**上一阶段**：[阶段一：Linux 命令行、系统底层认知与开发环境基建](../stage01_env/README.md) ·
**下一阶段**：[阶段三：Linux 核心系统编程](../stage03_sysprog/README.md)
